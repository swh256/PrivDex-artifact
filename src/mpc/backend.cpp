#include "privdex/mpc/backend.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <mutex>
#include <random>
#include <stdexcept>
#include <utility>
#include <vector>

#include <mpi.h>
#include <openssl/rand.h>

// Parsec headers — confined to this translation unit.
#include "comm/Comm.h"
#include "compute/batch/arith/ArithBatchOperator.h"
#include "compute/batch/arith/ArithAddBatchOperator.h"
#include "compute/batch/arith/ArithMultiplyBatchOperator.h"
#include "compute/batch/arith/ArithMutexBatchOperator.h"
#include "compute/batch/arith/ArithToBoolBatchOperator.h"
#include "compute/batch/bool/BoolBatchOperator.h"
#include "compute/batch/bool/BoolAndBatchOperator.h"
#include "compute/batch/bool/BoolLessBatchOperator.h"
#include "compute/batch/bool/BoolMutexBatchOperator.h"
#include "compute/batch/bool/BoolToArithBatchOperator.h"
#include "conf/Conf.h"
#include "intermediate/BitwiseBmtBatchGenerator.h"
#include "utils/System.h"

namespace privdex
{
namespace mpc_backend
{

namespace
{
constexpr int kClientRank = 2;

struct TagReservation
{
    int task_tag = 0;
    int msg_tag_offset = 0;
};

constexpr int kShareTagStride = 1;

// Call counters for tests (see header).
std::atomic_int64_t g_bool_less_call_count = 0;
std::atomic_int64_t g_bool_and_call_count = 0;
std::atomic_int64_t g_bool_to_arith_call_count = 0;
std::atomic_int64_t g_arith_to_bool_call_count = 0;
std::atomic_int64_t g_arith_mux_call_count = 0;
std::atomic_int64_t g_bool_mux_call_count = 0;
std::atomic_int64_t g_secret_shuffle_call_count = 0;

// Per-process shuffle sequence number. Seeds the common PRG of
// ShuffleCorrMode::kDummy (benchmarks only; the experiments use kDealer); stays
// in sync because every rank calls secret_shuffle in lockstep.
std::atomic_uint64_t g_shuffle_seq = 0;

std::mutex g_tag_mu;
bool g_tag_initialized = false;
int g_current_task_tag = 0;
int g_current_msg_tag = 0;

uint64_t message_tag_limit()
{
    const uint32_t msg_bits = 32u - static_cast<uint32_t>(Conf::TASK_TAG_BITS);
    return (msg_bits >= 31u)
        ? static_cast<uint64_t>(std::numeric_limits<int>::max())
        : (uint64_t{1} << msg_bits);
}

TagReservation reserve_tags(int stride)
{
    const int safe_stride = std::max(1, stride);
    const uint64_t msg_limit = message_tag_limit();

    std::lock_guard<std::mutex> lock(g_tag_mu);
    if (!g_tag_initialized)
    {
        g_current_task_tag = System::nextTask();
        g_current_msg_tag = 0;
        g_tag_initialized = true;
    }

    if (static_cast<uint64_t>(g_current_msg_tag)
            + static_cast<uint64_t>(safe_stride)
        > msg_limit)
    {
        ++g_current_task_tag;
        g_current_msg_tag = 0;
    }

    TagReservation out{g_current_task_tag, g_current_msg_tag};
    g_current_msg_tag += safe_stride;
    return out;
}

uint64_t mask_for_width(int width)
{
    if (width <= 0 || width > 64)
    {
        throw std::logic_error("mpc_backend: bit width must be in [1, 64]");
    }
    if (width == 64) return ~uint64_t{0};
    return (uint64_t{1} << static_cast<uint32_t>(width)) - 1u;
}

// Masking randomness, drawn from RAND_bytes in bulk to amortise the per-call
// overhead. Invariant: a rank is a process of its own and never forks, so a
// buffer is never shared.
constexpr size_t kRandBufferWords = 8192;  // 64 KB per refill

uint64_t rand_u64()
{
    thread_local std::vector<uint64_t> buffer(kRandBufferWords);
    thread_local size_t pos = kRandBufferWords;

    if (pos == kRandBufferWords)
    {
        if (RAND_bytes(reinterpret_cast<unsigned char*>(buffer.data()),
                       static_cast<int>(kRandBufferWords * sizeof(uint64_t)))
            != 1)
        {
            throw std::runtime_error("mpc_backend: RAND_bytes failed");
        }
        pos = 0;
    }
    return buffer[pos++];
}

int fresh_bool_mutex_bmt_count(int64_t count, int width)
{
    (void)mask_for_width(width);
    if (count < 0)
    {
        throw std::logic_error("fresh_bool_mutex_bmt_count: count must be non-negative");
    }
    if (count == 0) return 0;

    const int64_t bits_per_mux = 2 * static_cast<int64_t>(width);
    if (count > std::numeric_limits<int64_t>::max() / bits_per_mux)
    {
        throw std::logic_error("fresh_bool_mutex_bmt_count: batch too large");
    }
    const int64_t total_bits = count * bits_per_mux;
    const int64_t words = (total_bits + 63) / 64;
    if (words > std::numeric_limits<int>::max())
    {
        throw std::logic_error("fresh_bool_mutex_bmt_count: batch too large");
    }
    return static_cast<int>(words);
}

// Wire-tag composition mirroring SecureOperator::buildTag:
//     (taskTag << (32 - TASK_TAG_BITS)) | (msgTag & ((1 << shift) - 1)).
// Raw Comm traffic that draws its (task, msg) block through reserve_tags()
// therefore occupies its own slot in the same tag namespace as batch
// operators and cannot collide with their messages.
int build_wire_tag(const TagReservation& tag, int msg_offset)
{
    const uint32_t shift = 32u - static_cast<uint32_t>(Conf::TASK_TAG_BITS);
    const uint32_t mask = (uint32_t{1} << shift) - 1u;
    return static_cast<int>(
        (static_cast<uint32_t>(tag.task_tag) << shift)
        | (static_cast<uint32_t>(tag.msg_tag_offset + msg_offset) & mask));
}

// Unbiased uniform draw in [0, bound) from a full-width uint64 source
// (rejection sampling, so the client's permutations carry no modulo bias).
template <typename NextU64>
uint64_t uniform_below(uint64_t bound, NextU64&& next)
{
    const uint64_t threshold = (0 - bound) % bound;
    while (true)
    {
        const uint64_t r = next();
        if (r >= threshold)
        {
            return r % bound;
        }
    }
}

// Fisher-Yates permutation of [0, n) driven by `next` (OpenSSL randomness on
// the client, or the servers' common PRG under ShuffleCorrMode::kDummy).
template <typename NextU64>
std::vector<int64_t> sample_permutation(int64_t n, NextU64&& next)
{
    std::vector<int64_t> pi(static_cast<size_t>(n));
    for (int64_t i = 0; i < n; ++i)
    {
        pi[static_cast<size_t>(i)] = i;
    }
    for (int64_t i = n - 1; i > 0; --i)
    {
        const auto j = static_cast<int64_t>(
            uniform_below(static_cast<uint64_t>(i) + 1, next));
        std::swap(pi[static_cast<size_t>(i)], pi[static_cast<size_t>(j)]);
    }
    return pi;
}

// In-place gather: v <- [ v[pi[0]], v[pi[1]], ... ]. The same convention is
// used when the client computes C = pi(A) - B, so both sides agree on what
// "apply pi" means.
void apply_permutation(const std::vector<int64_t>& pi, std::vector<int64_t>& v)
{
    std::vector<int64_t> out(v.size());
    for (size_t i = 0; i < v.size(); ++i)
    {
        out[i] = v[static_cast<size_t>(pi[i])];
    }
    v.swap(out);
}

// -----------------------------------------------------------------------
// Fixed-correlation conversions (BMT_METHOD == BMT_FIXED)
// -----------------------------------------------------------------------
// Under bmt_fixed a run is meant to time the online phase only: parsec makes
// one triple at start-up and uses it for every operation. Its boolean AND and
// mux and its arithmetic multiplication follow that, but its
// BoolToArithBatchOperator has no fixed mode: it runs IKNP oblivious transfer
// on every call, also inside the constructor of ArithMutexBatchOperator, which
// converts the selection bits. Without the functions below, a bmt_fixed run
// would time that transfer as online work.
//
// They keep the online step of a Beaver multiplication (open d = x - a and
// e = y - b, then combine) with its true message sizes and take the constant
// triple below. The result is exact for any consistent triple. Like bmt_fixed
// itself, this is for measurements of the online phase.
//
// Used by bool_to_arith, arith_multiply, arith_mux and arith_mux_bidir. Under
// bmt_jit these call the parsec operators, which generate fresh triples and
// transfers. Parsec's arithmetic operators accept only these two methods.

constexpr int64_t kFixedArithTripleA[2] = {2, 4};    // a = 6
constexpr int64_t kFixedArithTripleB[2] = {3, 4};    // b = 7
constexpr int64_t kFixedArithTripleC[2] = {20, 22};  // c = a * b = 42

bool fixed_correlations_enabled()
{
    return Conf::BMT_METHOD == Conf::BMT_FIXED;
}

// Batched Beaver multiplication over the 2^64 ring with the fixed triple.
// xs/ys are additive shares; returns additive shares of xs[i] * ys[i].
// One round: both parties exchange (d, e) packed into a single message.
std::vector<int64_t> fixed_beaver_multiply(const std::vector<int64_t>& xs,
                                           const std::vector<int64_t>& ys,
                                           const TagReservation& tag,
                                           int msg_offset)
{
    const size_t n = xs.size();
    const int rank = Comm::rank();
    const auto a = static_cast<uint64_t>(kFixedArithTripleA[rank]);
    const auto b = static_cast<uint64_t>(kFixedArithTripleB[rank]);
    const auto c = static_cast<uint64_t>(kFixedArithTripleC[rank]);

    std::vector<int64_t> de(2 * n);
    for (size_t i = 0; i < n; ++i)
    {
        de[i] = static_cast<int64_t>(static_cast<uint64_t>(xs[i]) - a);
        de[n + i] = static_cast<int64_t>(static_cast<uint64_t>(ys[i]) - b);
    }

    const int wire = build_wire_tag(tag, msg_offset);
    std::vector<int64_t> other(2 * n);
    if (rank == 0)
    {
        Comm::send(de, 64, 1, wire);
        Comm::receive(other, 64, 1, wire);
    }
    else
    {
        Comm::receive(other, 64, 0, wire);
        Comm::send(de, 64, 0, wire);
    }

    std::vector<int64_t> out(n);
    for (size_t i = 0; i < n; ++i)
    {
        const uint64_t d = static_cast<uint64_t>(de[i])
            + static_cast<uint64_t>(other[i]);
        const uint64_t e = static_cast<uint64_t>(de[n + i])
            + static_cast<uint64_t>(other[n + i]);
        uint64_t z = c + d * b + e * a;
        if (rank == 1)
        {
            z += d * e;
        }
        out[i] = static_cast<int64_t>(z);
    }
    return out;
}

// Fixed-mode B2A: v = sum_i 2^i * (x0_i XOR x1_i) with each bit XOR
// rewritten as x0_i + x1_i - 2 * x0_i * x1_i. The private bits enter the
// Beaver multiply as trivial additive shares ((bit, 0) and (0, bit)), so
// one batched fixed-triple multiplication over n * width slots does all
// cross terms in a single round.
std::vector<int64_t> fixed_bool_to_arith(const std::vector<int64_t>& xs,
                                         int width,
                                         const TagReservation& tag)
{
    const uint64_t mask = mask_for_width(width);
    const size_t n = xs.size();
    const auto w = static_cast<size_t>(width);
    const int rank = Comm::rank();

    std::vector<int64_t> lhs(n * w, 0);
    std::vector<int64_t> rhs(n * w, 0);
    for (size_t i = 0; i < n; ++i)
    {
        const auto share = static_cast<uint64_t>(xs[i]);
        for (size_t bit = 0; bit < w; ++bit)
        {
            const auto mine = static_cast<int64_t>((share >> bit) & 1u);
            if (rank == 0)
            {
                lhs[i * w + bit] = mine;
            }
            else
            {
                rhs[i * w + bit] = mine;
            }
        }
    }
    auto prod = fixed_beaver_multiply(lhs, rhs, tag, 0);

    std::vector<int64_t> out(n);
    for (size_t i = 0; i < n; ++i)
    {
        uint64_t acc = 0;
        const auto share = static_cast<uint64_t>(xs[i]);
        for (size_t bit = 0; bit < w; ++bit)
        {
            const uint64_t my_bit = (share >> bit) & 1u;
            const uint64_t term = my_bit
                - 2u * static_cast<uint64_t>(prod[i * w + bit]);
            acc += term << bit;
        }
        out[i] = static_cast<int64_t>(acc & mask);
    }
    return out;
}

// Fixed-mode arithmetic mux pair: ({sel ? a : b}, {sel ? b : a}).
// The selection bits arrive as 1-bit XOR shares (kBoolMaskWidth), so their
// arithmetic lift is s = x0 + x1 - 2 * x0 * x1 — one batched fixed-triple
// multiply over n slots. fixed_bool_to_arith is NOT reused here: its
// width-1 call would mask the output shares to the 1-bit ring and break
// the 2^64 arithmetic of the product below. A second fixed multiply forms
// prod = s * (a - b); both selections then follow locally as b + prod and
// a - prod, so the bidirectional variant costs the same two rounds.
std::pair<std::vector<int64_t>, std::vector<int64_t>>
fixed_arith_mux_pair(const std::vector<int64_t>& sel,
                     const std::vector<int64_t>& a,
                     const std::vector<int64_t>& b,
                     int width,
                     const TagReservation& tag)
{
    const size_t n = sel.size();
    const int rank = Comm::rank();

    std::vector<int64_t> lhs(n, 0);
    std::vector<int64_t> rhs(n, 0);
    for (size_t i = 0; i < n; ++i)
    {
        const auto bit = static_cast<int64_t>(static_cast<uint64_t>(sel[i]) & 1u);
        (rank == 0 ? lhs[i] : rhs[i]) = bit;
    }
    auto cross = fixed_beaver_multiply(lhs, rhs, tag, 0);

    std::vector<int64_t> s(n);
    std::vector<int64_t> diff(n);
    for (size_t i = 0; i < n; ++i)
    {
        const uint64_t my_bit = static_cast<uint64_t>(sel[i]) & 1u;
        s[i] = static_cast<int64_t>(
            my_bit - 2u * static_cast<uint64_t>(cross[i]));
        diff[i] = static_cast<int64_t>(
            static_cast<uint64_t>(a[i]) - static_cast<uint64_t>(b[i]));
    }
    auto prod = fixed_beaver_multiply(s, diff, tag, 1);

    const uint64_t mask = mask_for_width(width);
    std::vector<int64_t> picked(n);
    std::vector<int64_t> other(n);
    for (size_t i = 0; i < n; ++i)
    {
        const auto p = static_cast<uint64_t>(prod[i]);
        picked[i] = static_cast<int64_t>(
            (static_cast<uint64_t>(b[i]) + p) & mask);
        other[i] = static_cast<int64_t>(
            (static_cast<uint64_t>(a[i]) - p) & mask);
    }
    return {std::move(picked), std::move(other)};
}

// One permute-and-share pass (as in ORQ's `permute_and_share`): the
// sender holds (pi, C), the receiver holds (A, B) with the correlation
// invariant C = pi(A) - B (XOR or additive per column). Online:
//   receiver: delta = x_r - A  (one message), new share = B
//   sender:   new share = pi(x_s) + pi(delta) + C
// which re-shares pi(x) because pi(delta) + C = pi(x_r) - B. Column data
// is packed column-major into single messages to cut per-message latency.
void permute_and_share_half(std::vector<ShuffleColumn>& columns,
                            int64_t n,
                            ShuffleCorrMode mode,
                            int sender_rank,
                            const TagReservation& tag,
                            int msg_base,
                            uint64_t dummy_seed)
{
    const int receiver_rank = 1 - sender_rank;
    const size_t rows = static_cast<size_t>(n);
    const size_t ncols = columns.size();
    const size_t total = rows * ncols;

    const int tag_pi = build_wire_tag(tag, msg_base + 0);
    const int tag_c = build_wire_tag(tag, msg_base + 1);
    const int tag_ab = build_wire_tag(tag, msg_base + 2);
    const int tag_delta = build_wire_tag(tag, msg_base + 3);

    std::vector<int64_t> pi;      // sender's permutation half
    std::vector<int64_t> corr_a;  // receiver blind, packed column-major
    std::vector<int64_t> corr_b;  // receiver's fresh output share
    std::vector<int64_t> corr_c;  // sender's correction term

    auto compute_c = [&]()
    {
        corr_c.resize(total);
        for (size_t col = 0; col < ncols; ++col)
        {
            const uint64_t mask = mask_for_width(columns[col].width);
            const size_t base = col * rows;
            for (size_t i = 0; i < rows; ++i)
            {
                const auto pa = static_cast<uint64_t>(
                    corr_a[base + static_cast<size_t>(pi[i])]);
                const auto b = static_cast<uint64_t>(corr_b[base + i]);
                const uint64_t c =
                    columns[col].is_arith ? (pa - b) : (pa ^ b);
                corr_c[base + i] = static_cast<int64_t>(c & mask);
            }
        }
    };

    if (mode == ShuffleCorrMode::kDealer)
    {
        if (Comm::isClient())
        {
            auto next = [] { return rand_u64(); };
            pi = sample_permutation(n, next);
            corr_a.resize(total);
            corr_b.resize(total);
            for (size_t col = 0; col < ncols; ++col)
            {
                const uint64_t mask = mask_for_width(columns[col].width);
                const size_t base = col * rows;
                for (size_t i = 0; i < rows; ++i)
                {
                    corr_a[base + i] =
                        static_cast<int64_t>(rand_u64() & mask);
                    corr_b[base + i] =
                        static_cast<int64_t>(rand_u64() & mask);
                }
            }
            compute_c();

            Comm::send(pi, 64, sender_rank, tag_pi);
            Comm::send(corr_c, 64, sender_rank, tag_c);
            std::vector<int64_t> ab;
            ab.reserve(2 * total);
            ab.insert(ab.end(), corr_a.begin(), corr_a.end());
            ab.insert(ab.end(), corr_b.begin(), corr_b.end());
            Comm::send(ab, 64, receiver_rank, tag_ab);
            return;
        }
        if (Comm::rank() == sender_rank)
        {
            pi.resize(rows);
            Comm::receive(pi, 64, kClientRank, tag_pi);
            corr_c.resize(total);
            Comm::receive(corr_c, 64, kClientRank, tag_c);
        }
        else
        {
            std::vector<int64_t> ab(2 * total);
            Comm::receive(ab, 64, kClientRank, tag_ab);
            corr_a.assign(ab.begin(),
                          ab.begin() + static_cast<int64_t>(total));
            corr_b.assign(ab.begin() + static_cast<int64_t>(total),
                          ab.end());
        }
    }
    else // ShuffleCorrMode::kDummy
    {
        if (Comm::isClient())
        {
            return;
        }
        // Benchmarks only: both servers derive identical (pi, A, B) from the
        // shared public seed; the sender computes C locally. Zero correlation
        // traffic — ORQ's DMDummyGenerator convention. Draw order is fixed (pi, then
        // A/B per column) so the two servers stay bit-identical.
        std::mt19937_64 prg(dummy_seed
                            ^ (static_cast<uint64_t>(sender_rank) + 1)
                                  * 0x9e3779b97f4a7c15ULL);
        auto next = [&prg] { return prg(); };
        pi = sample_permutation(n, next);
        corr_a.resize(total);
        corr_b.resize(total);
        for (size_t col = 0; col < ncols; ++col)
        {
            const uint64_t mask = mask_for_width(columns[col].width);
            const size_t base = col * rows;
            for (size_t i = 0; i < rows; ++i)
            {
                corr_a[base + i] = static_cast<int64_t>(prg() & mask);
                corr_b[base + i] = static_cast<int64_t>(prg() & mask);
            }
        }
        if (Comm::rank() == sender_rank)
        {
            compute_c();
        }
    }

    // Online phase (server ranks only from here on).
    if (Comm::rank() == receiver_rank)
    {
        std::vector<int64_t> delta(total);
        for (size_t col = 0; col < ncols; ++col)
        {
            const uint64_t mask = mask_for_width(columns[col].width);
            const size_t base = col * rows;
            const auto& x = *columns[col].shares;
            for (size_t i = 0; i < rows; ++i)
            {
                const auto xi = static_cast<uint64_t>(x[i]);
                const auto ai = static_cast<uint64_t>(corr_a[base + i]);
                const uint64_t d =
                    columns[col].is_arith ? (xi - ai) : (xi ^ ai);
                delta[base + i] = static_cast<int64_t>(d & mask);
            }
        }
        Comm::send(delta, 64, sender_rank, tag_delta);
        for (size_t col = 0; col < ncols; ++col)
        {
            const size_t base = col * rows;
            auto& x = *columns[col].shares;
            std::copy(corr_b.begin() + static_cast<int64_t>(base),
                      corr_b.begin() + static_cast<int64_t>(base + rows),
                      x.begin());
        }
    }
    else if (Comm::rank() == sender_rank)
    {
        std::vector<int64_t> delta(total);
        Comm::receive(delta, 64, receiver_rank, tag_delta);
        std::vector<int64_t> col_delta(rows);
        for (size_t col = 0; col < ncols; ++col)
        {
            const uint64_t mask = mask_for_width(columns[col].width);
            const size_t base = col * rows;
            col_delta.assign(delta.begin() + static_cast<int64_t>(base),
                             delta.begin()
                                 + static_cast<int64_t>(base + rows));
            apply_permutation(pi, col_delta);
            auto& x = *columns[col].shares;
            apply_permutation(pi, x);
            for (size_t i = 0; i < rows; ++i)
            {
                const auto xi = static_cast<uint64_t>(x[i]);
                const auto di = static_cast<uint64_t>(col_delta[i]);
                const auto ci = static_cast<uint64_t>(corr_c[base + i]);
                const uint64_t out = columns[col].is_arith
                    ? (xi + di + ci)
                    : (xi ^ di ^ ci);
                x[i] = static_cast<int64_t>(out & mask);
            }
        }
    }
}
} // anonymous namespace

// -----------------------------------------------------------------------
// Rank queries
// -----------------------------------------------------------------------

void init(int argc, char** argv)
{
    System::init(argc, argv);
}

void finalize()
{
    System::finalize();
}

const std::string* find_user_param(const std::string& key)
{
    const auto it = Conf::_userParams.find(key);
    return it == Conf::_userParams.end() ? nullptr : &it->second;
}

void send_control_message(const std::string& msg, int to_rank, int tag)
{
    Comm::send(msg, to_rank, tag);
}

void receive_control_message(std::string& msg, int from_rank, int tag)
{
    Comm::receive(msg, from_rank, tag);
}

void send_control_ack(int to_rank, int tag)
{
    const int64_t ack = 0;
    Comm::send(ack, 1, to_rank, tag);
}

void receive_control_ack(int from_rank, int tag)
{
    int64_t ack = 0;
    Comm::receive(ack, 1, from_rank, tag);
}

bool is_server()
{
    return Comm::isServer();
}

bool is_client()
{
    return Comm::isClient();
}

int rank()
{
    return Comm::rank();
}

int64_t current_time_ms()
{
    return System::currentTimeMillis();
}

void abort_job(const std::string& reason)
{
    std::cerr << "[privdex rank " << Comm::rank() << "] fatal: " << reason
              << "\n";
    MPI_Abort(MPI_COMM_WORLD, EXIT_FAILURE);
    // MPI_Abort does not return, but it is not declared [[noreturn]].
    std::exit(EXIT_FAILURE);
}

// -----------------------------------------------------------------------
// Secret sharing
// -----------------------------------------------------------------------

std::vector<int64_t> bool_share(std::vector<int64_t>& origins,
                                int width)
{
    const auto tag = reserve_tags(kShareTagStride);
    return BoolBatchOperator(origins, width, tag.task_tag, tag.msg_tag_offset,
                             kClientRank)
        ._zis;
}

std::vector<int64_t> bool_reconstruct(std::vector<int64_t>& shares,
                                      int width)
{
    const auto tag = reserve_tags(kShareTagStride);
    return BoolBatchOperator(shares, width, tag.task_tag, tag.msg_tag_offset,
                             SecureOperator::NO_CLIENT_COMPUTE)
        .reconstruct(kClientRank)
        ->_results;
}

std::vector<int64_t> arith_share(std::vector<int64_t>& origins,
                                 int width)
{
    const auto tag = reserve_tags(kShareTagStride);
    return ArithBatchOperator(origins, width, tag.task_tag, tag.msg_tag_offset,
                              kClientRank)
        ._zis;
}

std::vector<int64_t> arith_reconstruct(std::vector<int64_t>& shares,
                                       int width)
{
    const auto tag = reserve_tags(kShareTagStride);
    return ArithBatchOperator(shares, width, tag.task_tag, tag.msg_tag_offset,
                              SecureOperator::NO_CLIENT_COMPUTE)
        .reconstruct(kClientRank)
        ->_results;
}

std::vector<int64_t> bool_random(int64_t count, int width)
{
    if (count < 0)
    {
        throw std::logic_error("bool_random: count must be non-negative");
    }
    const uint64_t mask = mask_for_width(width);
    if (Comm::isClient())
    {
        return {};
    }

    std::vector<int64_t> out;
    out.reserve(static_cast<size_t>(count));
    for (int64_t i = 0; i < count; ++i)
    {
        out.push_back(static_cast<int64_t>(rand_u64() & mask));
    }
    return out;
}

std::vector<int64_t> bool_refresh(std::vector<int64_t>& shares, int width)
{
    ++g_bool_mux_call_count;
    const int bmt_tag_stride = BitwiseBmtBatchGenerator::tagStride();
    const int mux_tag_stride = BoolMutexBatchOperator::tagStride();
    const auto tag = reserve_tags(bmt_tag_stride + mux_tag_stride);
    if (Comm::isClient())
    {
        return {};
    }

    const int64_t count = static_cast<int64_t>(shares.size());
    const int bmt_count = fresh_bool_mutex_bmt_count(count, width);
    std::vector<BitwiseBmt> bmts;
    if (bmt_count > 0)
    {
        bmts = BitwiseBmtBatchGenerator(bmt_count, 64, tag.task_tag,
                                        tag.msg_tag_offset)
            .execute()
            ->_bmts;
    }

    auto sel = bool_random(count, 1);
    auto a = shares;
    auto b = shares;
    return BoolMutexBatchOperator(&a, &b, &sel, width, tag.task_tag,
                                  tag.msg_tag_offset + bmt_tag_stride,
                                  SecureOperator::NO_CLIENT_COMPUTE)
        .setBmts(&bmts)
        ->execute()
        ->_zis;
}

std::vector<int64_t> arith_refresh(std::vector<int64_t>& shares, int width)
{
    auto bool_shares = arith_to_bool(shares, width);
    auto refreshed_bool = bool_refresh(bool_shares, width);
    return bool_to_arith(refreshed_bool, width);
}

// -----------------------------------------------------------------------
// Oblivious shuffle + public open
// -----------------------------------------------------------------------

void secret_shuffle(std::vector<ShuffleColumn>& columns,
                    int64_t row_count,
                    ShuffleCorrMode mode)
{
    ++g_secret_shuffle_call_count;
    const uint64_t seq = g_shuffle_seq.fetch_add(1);
    // 4 message tags per permute-and-share half: pi, C, A||B, delta.
    const auto tag = reserve_tags(8);

    if (row_count <= 1 || columns.empty())
    {
        return;
    }
    for (const auto& col : columns)
    {
        (void)mask_for_width(col.width);
        if (Comm::isServer())
        {
            if (col.shares == nullptr
                || col.shares->size() != static_cast<size_t>(row_count))
            {
                throw std::logic_error(
                    "secret_shuffle: column shares must hold row_count "
                    "elements on server ranks");
            }
        }
    }

    const uint64_t dummy_seed =
        0x5afec0de5afec0deULL ^ (seq * 0xd1b54a32d192ed03ULL);
    permute_and_share_half(columns, row_count, mode, /*sender_rank=*/0,
                           tag, /*msg_base=*/0, dummy_seed);
    permute_and_share_half(columns, row_count, mode, /*sender_rank=*/1,
                           tag, /*msg_base=*/4, dummy_seed);
}

std::vector<int64_t> bool_open_public(std::vector<int64_t>& shares,
                                      int64_t count,
                                      int width)
{
    const auto tag = reserve_tags(2);
    const uint64_t mask = mask_for_width(width);
    if (count <= 0)
    {
        return {};
    }
    const int tag_exchange = build_wire_tag(tag, 0);
    const int tag_client = build_wire_tag(tag, 1);

    if (Comm::isClient())
    {
        std::vector<int64_t> s0(static_cast<size_t>(count));
        std::vector<int64_t> s1(static_cast<size_t>(count));
        Comm::receive(s0, 64, 0, tag_client);
        Comm::receive(s1, 64, 1, tag_client);
        std::vector<int64_t> out(static_cast<size_t>(count));
        for (size_t i = 0; i < out.size(); ++i)
        {
            out[i] = static_cast<int64_t>(
                (static_cast<uint64_t>(s0[i]) ^ static_cast<uint64_t>(s1[i]))
                & mask);
        }
        return out;
    }

    if (shares.size() != static_cast<size_t>(count))
    {
        throw std::logic_error(
            "bool_open_public: count must equal shares.size() on servers");
    }
    // Rank-ordered blocking exchange: rank 0 sends first, rank 1 receives
    // first, so the pattern is deadlock-free regardless of whether the
    // transport rendezvous-blocks.
    std::vector<int64_t> other(static_cast<size_t>(count));
    if (Comm::rank() == 0)
    {
        Comm::send(shares, 64, 1, tag_exchange);
        Comm::receive(other, 64, 1, tag_exchange);
    }
    else
    {
        Comm::receive(other, 64, 0, tag_exchange);
        Comm::send(shares, 64, 0, tag_exchange);
    }
    Comm::send(shares, 64, kClientRank, tag_client);

    std::vector<int64_t> out(static_cast<size_t>(count));
    for (size_t i = 0; i < out.size(); ++i)
    {
        out[i] = static_cast<int64_t>(
            (static_cast<uint64_t>(shares[i])
             ^ static_cast<uint64_t>(other[i]))
            & mask);
    }
    return out;
}

std::vector<int64_t> arith_open_public(std::vector<int64_t>& shares,
                                       int64_t count,
                                       int width)
{
    const auto tag = reserve_tags(2);
    const uint64_t mask = mask_for_width(width);
    if (count <= 0)
    {
        return {};
    }
    const int tag_exchange = build_wire_tag(tag, 0);
    const int tag_client = build_wire_tag(tag, 1);

    if (Comm::isClient())
    {
        std::vector<int64_t> s0(static_cast<size_t>(count));
        std::vector<int64_t> s1(static_cast<size_t>(count));
        Comm::receive(s0, 64, 0, tag_client);
        Comm::receive(s1, 64, 1, tag_client);
        std::vector<int64_t> out(static_cast<size_t>(count));
        for (size_t i = 0; i < out.size(); ++i)
        {
            out[i] = static_cast<int64_t>(
                (static_cast<uint64_t>(s0[i]) + static_cast<uint64_t>(s1[i]))
                & mask);
        }
        return out;
    }

    if (shares.size() != static_cast<size_t>(count))
    {
        throw std::logic_error(
            "arith_open_public: count must equal shares.size() on servers");
    }
    // Rank-ordered blocking exchange, mirroring bool_open_public.
    std::vector<int64_t> other(static_cast<size_t>(count));
    if (Comm::rank() == 0)
    {
        Comm::send(shares, 64, 1, tag_exchange);
        Comm::receive(other, 64, 1, tag_exchange);
    }
    else
    {
        Comm::receive(other, 64, 0, tag_exchange);
        Comm::send(shares, 64, 0, tag_exchange);
    }
    Comm::send(shares, 64, kClientRank, tag_client);

    std::vector<int64_t> out(static_cast<size_t>(count));
    for (size_t i = 0; i < out.size(); ++i)
    {
        out[i] = static_cast<int64_t>(
            (static_cast<uint64_t>(shares[i])
             + static_cast<uint64_t>(other[i]))
            & mask);
    }
    return out;
}

// -----------------------------------------------------------------------
// Bool batch operators
// -----------------------------------------------------------------------

std::vector<int64_t> bool_equal_xor_reduce(std::vector<int64_t>& xs,
                                           std::vector<int64_t>& ys,
                                           int width)
{
    (void)mask_for_width(width);

    std::vector<int64_t> same;
    if (Comm::isServer())
    {
        if (xs.size() != ys.size())
        {
            throw std::logic_error(
                "mpc_backend::bool_equal_xor_reduce: size mismatch");
        }

        const uint64_t width_mask = mask_for_width(width);
        same.resize(xs.size());
        for (size_t i = 0; i < xs.size(); ++i)
        {
            uint64_t share = (static_cast<uint64_t>(xs[i])
                              ^ static_cast<uint64_t>(ys[i]))
                             & width_mask;
            // NOT over XOR shares: flip the public one-mask on exactly one
            // server. After this, `same` shares NOT(xs XOR ys) bitwise.
            if (Comm::rank() == 1)
            {
                share ^= width_mask;
            }
            same[i] = static_cast<int64_t>(share);
        }
    }

    // Binary AND reduction: each level pairs the low `half` bits with the high
    // `half` bits and ANDs them, halving the live width. When the level width is
    // odd the single unpaired top bit is padded with the AND identity 1. The
    // per-level AND runs at `half` width, so total AND work is
    // width/2 + width/4 + ... = O(width) rather than the O(width * log width) of
    // a full-width Hillis-Steele scan; both take ceil(log2(width)) rounds.
    int w = width;
    while (w > 1)
    {
        const int half = (w + 1) / 2;
        const uint64_t half_mask = mask_for_width(half);
        // Unpaired high bits occupy [w - half, half); nonzero only when w is odd
        // (exactly one bit). Pad them to identity 1 on one server.
        const uint64_t pad_mask =
            (2 * half > w) ? (half_mask ^ mask_for_width(w - half)) : 0;

        std::vector<int64_t> lo;
        std::vector<int64_t> hi;
        if (Comm::isServer())
        {
            lo.resize(same.size());
            hi.resize(same.size());
            for (size_t i = 0; i < same.size(); ++i)
            {
                const uint64_t s = static_cast<uint64_t>(same[i]);
                lo[i] = static_cast<int64_t>(s & half_mask);
                uint64_t high =
                    (s >> static_cast<uint32_t>(half)) & half_mask;
                if (pad_mask != 0 && Comm::rank() == 1)
                {
                    high ^= pad_mask;
                }
                hi[i] = static_cast<int64_t>(high);
            }
        }
        same = bool_and(lo, hi, half);
        w = half;
    }

    if (Comm::isServer())
    {
        for (auto& share : same)
        {
            share &= 1;
        }
    }
    return same;
}

// An index scan can read no row. For an empty input the functions below return an
// empty output without calling the library. Tags are reserved before, on every rank.

std::vector<int64_t> bool_less(std::vector<int64_t>& xs,
                               std::vector<int64_t>& ys,
                               int width)
{
    ++g_bool_less_call_count;
    // BoolLessBatchOperator runs floor(log2(width)) rounds, which fits widths
    // that are a power of two. Pad the operator width to the next power of
    // two and mask both inputs to
    // `width` bits: the padded MSB is then always 0, so the result is
    // unsigned less-than over the width-bit values at every width.
    int padded_width = 1;
    while (padded_width < width)
    {
        padded_width <<= 1;
    }
    const auto tag = reserve_tags(BoolLessBatchOperator::tagStride());
    if (Comm::isClient() || xs.empty())
    {
        return {};
    }
    if (padded_width != width)
    {
        const uint64_t mask = mask_for_width(width);
        for (auto& v : xs)
        {
            v = static_cast<int64_t>(static_cast<uint64_t>(v) & mask);
        }
        for (auto& v : ys)
        {
            v = static_cast<int64_t>(static_cast<uint64_t>(v) & mask);
        }
    }
    return BoolLessBatchOperator(&xs, &ys, padded_width, tag.task_tag,
                                 tag.msg_tag_offset,
                                 SecureOperator::NO_CLIENT_COMPUTE)
        .execute()
        ->_zis;
}

std::vector<int64_t> bool_and(std::vector<int64_t>& xs,
                              std::vector<int64_t>& ys,
                              int width)
{
    ++g_bool_and_call_count;
    const auto tag = reserve_tags(BoolAndBatchOperator::tagStride());
    if (Comm::isClient() || xs.empty())
    {
        return {};
    }
    return BoolAndBatchOperator(&xs, &ys, width, tag.task_tag,
                                tag.msg_tag_offset,
                                SecureOperator::NO_CLIENT_COMPUTE)
        .execute()
        ->_zis;
}

// -----------------------------------------------------------------------
// Domain conversion
// -----------------------------------------------------------------------

std::vector<int64_t> bool_to_arith(std::vector<int64_t>& xs,
                                   int output_width)
{
    ++g_bool_to_arith_call_count;
    if (fixed_correlations_enabled())
    {
        const auto tag = reserve_tags(1);
        if (Comm::isClient() || xs.empty())
        {
            return {};
        }
        return fixed_bool_to_arith(xs, output_width, tag);
    }
    const auto tag = reserve_tags(BoolToArithBatchOperator::tagStride());
    if (Comm::isClient() || xs.empty())
    {
        return {};
    }
    return BoolToArithBatchOperator(&xs, output_width, tag.task_tag,
                                    tag.msg_tag_offset,
                                    SecureOperator::NO_CLIENT_COMPUTE)
        .execute()
        ->_zis;
}

std::vector<int64_t> arith_to_bool(std::vector<int64_t>& xs,
                                   int width)
{
    ++g_arith_to_bool_call_count;
    const auto tag = reserve_tags(ArithToBoolBatchOperator::tagStride(width));
    if (Comm::isClient() || xs.empty())
    {
        return {};
    }
    return ArithToBoolBatchOperator(&xs, width, tag.task_tag,
                                    tag.msg_tag_offset,
                                    SecureOperator::NO_CLIENT_COMPUTE)
        .execute()
        ->_zis;
}

// -----------------------------------------------------------------------
// Arith batch operators
// -----------------------------------------------------------------------

std::vector<int64_t> arith_add(std::vector<int64_t>& xs,
                               std::vector<int64_t>& ys,
                               int width)
{
    const auto tag = reserve_tags(ArithAddBatchOperator::tagStride());
    if (Comm::isClient())
    {
        return {};
    }
    return ArithAddBatchOperator(&xs, &ys, width, tag.task_tag,
                                 tag.msg_tag_offset,
                                 SecureOperator::NO_CLIENT_COMPUTE)
        .execute()
        ->_zis;
}

std::vector<int64_t> arith_multiply(std::vector<int64_t>& xs,
                                    std::vector<int64_t>& ys,
                                    int width)
{
    if (fixed_correlations_enabled())
    {
        const auto tag = reserve_tags(1);
        if (Comm::isClient() || xs.empty())
        {
            return {};
        }
        auto out = fixed_beaver_multiply(xs, ys, tag, 0);
        const uint64_t mask = mask_for_width(width);
        for (auto& v : out)
        {
            v = static_cast<int64_t>(static_cast<uint64_t>(v) & mask);
        }
        return out;
    }
    const auto tag = reserve_tags(ArithMultiplyBatchOperator::tagStride(width));
    if (Comm::isClient() || xs.empty())
    {
        return {};
    }
    return ArithMultiplyBatchOperator(&xs, &ys, width, tag.task_tag,
                                      tag.msg_tag_offset,
                                      SecureOperator::NO_CLIENT_COMPUTE)
        .execute()
        ->_zis;
}

// -----------------------------------------------------------------------
// Mux (select)
// -----------------------------------------------------------------------
//
// Parsec's MutexBatchOperator is `out = conds ? xs : ys`. We expose the
// more conventional `mux(sel, a, b) = sel ? a : b` shape, so the wrapper
// forwards (a, b, sel). The unit test in
// tests/mpc/mux_test_main.cpp pins these semantics against a
// plaintext reference.

std::vector<int64_t> arith_mux(std::vector<int64_t>& sel,
                               std::vector<int64_t>& a,
                               std::vector<int64_t>& b,
                               int width)
{
    ++g_arith_mux_call_count;
    if (fixed_correlations_enabled())
    {
        const auto tag = reserve_tags(2);
        if (Comm::isClient() || sel.empty())
        {
            return {};
        }
        return fixed_arith_mux_pair(sel, a, b, width, tag).first;
    }
    const auto tag = reserve_tags(ArithMutexBatchOperator::tagStride(width));
    if (Comm::isClient() || sel.empty())
    {
        return {};
    }
    return ArithMutexBatchOperator(&a, &b, &sel, width, tag.task_tag,
                                   tag.msg_tag_offset,
                                   SecureOperator::NO_CLIENT_COMPUTE)
        .execute()
        ->_zis;
}

std::vector<int64_t> bool_mux(std::vector<int64_t>& sel,
                              std::vector<int64_t>& a,
                              std::vector<int64_t>& b,
                              int width)
{
    ++g_bool_mux_call_count;
    const auto tag = reserve_tags(BoolMutexBatchOperator::tagStride());
    if (Comm::isClient() || sel.empty())
    {
        return {};
    }
    return BoolMutexBatchOperator(&a, &b, &sel, width, tag.task_tag,
                                  tag.msg_tag_offset,
                                  SecureOperator::NO_CLIENT_COMPUTE)
        .execute()
        ->_zis;
}

std::pair<std::vector<int64_t>, std::vector<int64_t>>
arith_mux_bidir(std::vector<int64_t>& sel,
                std::vector<int64_t>& a,
                std::vector<int64_t>& b,
                int width)
{
    ++g_arith_mux_call_count;
    if (fixed_correlations_enabled())
    {
        const auto tag = reserve_tags(2);
        if (Comm::isClient() || sel.empty())
        {
            return {};
        }
        if (sel.size() != a.size() || a.size() != b.size())
        {
            throw std::logic_error("arith_mux_bidir: input sizes must match");
        }
        return fixed_arith_mux_pair(sel, a, b, width, tag);
    }
    const auto tag = reserve_tags(ArithMutexBatchOperator::tagStride(width));
    if (Comm::isClient() || sel.empty())
    {
        return {};
    }
    if (sel.size() != a.size() || a.size() != b.size())
    {
        throw std::logic_error("arith_mux_bidir: input sizes must match");
    }

    const size_t n = a.size();
    std::vector<int64_t> xs;
    std::vector<int64_t> ys;
    std::vector<int64_t> conds;
    xs.reserve(2 * n);
    ys.reserve(2 * n);
    conds.reserve(2 * n);

    xs.insert(xs.end(), a.begin(), a.end());
    xs.insert(xs.end(), b.begin(), b.end());
    ys.insert(ys.end(), b.begin(), b.end());
    ys.insert(ys.end(), a.begin(), a.end());
    conds.insert(conds.end(), sel.begin(), sel.end());
    conds.insert(conds.end(), sel.begin(), sel.end());

    auto both = ArithMutexBatchOperator(&xs, &ys, &conds, width,
                                        tag.task_tag, tag.msg_tag_offset,
                                        SecureOperator::NO_CLIENT_COMPUTE)
        .execute()
        ->_zis;

    std::vector<int64_t> left(both.begin(), both.begin() + static_cast<int64_t>(n));
    std::vector<int64_t> right(both.begin() + static_cast<int64_t>(n), both.end());
    return {std::move(left), std::move(right)};
}

std::pair<std::vector<int64_t>, std::vector<int64_t>>
bool_mux_bidir(std::vector<int64_t>& sel,
               std::vector<int64_t>& a,
               std::vector<int64_t>& b,
               int width)
{
    ++g_bool_mux_call_count;
    const auto tag = reserve_tags(BoolMutexBatchOperator::tagStride());
    if (Comm::isClient() || sel.empty())
    {
        return {};
    }
    if (sel.size() != a.size() || a.size() != b.size())
    {
        throw std::logic_error("bool_mux_bidir: input sizes must match");
    }

    auto both = BoolMutexBatchOperator(&a, &b, &sel, width,
                                       tag.task_tag, tag.msg_tag_offset)
        .execute()
        ->_zis;

    const size_t n = a.size();
    std::vector<int64_t> left(both.begin(), both.begin() + static_cast<int64_t>(n));
    std::vector<int64_t> right(both.begin() + static_cast<int64_t>(n), both.end());
    return {std::move(left), std::move(right)};
}

// -----------------------------------------------------------------------
// Test-only counter accessors
// -----------------------------------------------------------------------

int64_t bool_less_call_count()       { return g_bool_less_call_count.load(); }
int64_t bool_and_call_count()        { return g_bool_and_call_count.load(); }
int64_t bool_to_arith_call_count()   { return g_bool_to_arith_call_count.load(); }
int64_t arith_to_bool_call_count()   { return g_arith_to_bool_call_count.load(); }
int64_t arith_mux_call_count()       { return g_arith_mux_call_count.load(); }
int64_t bool_mux_call_count()        { return g_bool_mux_call_count.load(); }
int64_t secret_shuffle_call_count()
{
    return g_secret_shuffle_call_count.load();
}
void reset_call_counters()
{
    g_bool_less_call_count.store(0);
    g_bool_and_call_count.store(0);
    g_bool_to_arith_call_count.store(0);
    g_arith_to_bool_call_count.store(0);
    g_arith_mux_call_count.store(0);
    g_bool_mux_call_count.store(0);
    g_secret_shuffle_call_count.store(0);
}

} // namespace mpc_backend
} // namespace privdex
