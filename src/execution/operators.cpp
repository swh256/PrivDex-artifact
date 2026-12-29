#include "privdex/execution/operators.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/execution/sec_opac.h"
#include "privdex/mpc/backend.h"

namespace privdex
{

namespace
{

constexpr int kBoolMaskWidth = 1;
constexpr int kArithCountWidth = 64;
constexpr int kAvgMaxBit = 62;

/// Runtime precondition check. Unlike `assert`, this is retained under
/// -DNDEBUG so the 1-bit mask contract is actually enforced in release
/// builds. A broken contract here means silently miscomputed shares, so
/// we fail loudly rather than continue.
[[noreturn]] void fail_precondition(const char* op, const char* detail)
{
    throw std::logic_error(std::string("privdex::") + op
                           + ": precondition violated: " + detail);
}

#define PRIVDEX_REQUIRE(op, cond, detail) \
    do { if (!(cond)) fail_precondition((op), (detail)); } while (0)

/// Sum a vector of 64-bit arith shares into a single share.
/// Local; no MPI involved — additive shares are closed under addition.
int64_t sum_shares(const std::vector<int64_t>& shares)
{
    uint64_t acc = 0;
    for (int64_t v : shares)
    {
        acc += static_cast<uint64_t>(v);
    }
    return static_cast<int64_t>(acc);
}

SecColumn make_secret_scalar(const std::string& name, int64_t value)
{
    SecColumn result;
    result.name = name;
    result.domain = ShareDomain::kArith;
    result.bit_width = kArithCountWidth;
    result.row_count = 1;

    std::vector<int64_t> origins;
    if (mpc_backend::is_client())
    {
        origins.push_back(value);
    }
    auto shares = mpc_backend::arith_share(origins, kArithCountWidth);
    if (mpc_backend::is_server())
    {
        result.shares = std::move(shares);
    }
    return result;
}

void xor_bool_shares_inplace(std::vector<int64_t>& xs,
                             const std::vector<int64_t>& ys)
{
    PRIVDEX_REQUIRE("xor_bool_shares_inplace",
                     xs.size() == ys.size(),
                     "row_count mismatch");
    for (size_t i = 0; i < xs.size(); ++i)
    {
        xs[i] ^= ys[i];
    }
}

int64_t bool_const_share(int64_t bit)
{
    return (mpc_backend::is_server() && mpc_backend::rank() == 1)
        ? (bit & 1)
        : 0;
}

int64_t arith_const_share(int64_t value)
{
    return (mpc_backend::is_server() && mpc_backend::rank() == 1)
        ? value
        : 0;
}

int64_t prev_pow2_less_than(int64_t n)
{
    PRIVDEX_REQUIRE("prev_pow2_less_than", n > 1, "n must be > 1");
    int64_t p = 1;
    while (p < n)
    {
        if (p > std::numeric_limits<int64_t>::max() / 2)
        {
            throw std::overflow_error("prev_pow2_less_than overflow");
        }
        p <<= 1;
    }
    return p >> 1;
}

struct OblivatorComparator
{
    int64_t left = 0;
    int64_t right = 0;
    bool ascending = true;
};

struct OblivatorSortLevel
{
    std::vector<OblivatorComparator> comparators;
};

void append_levels(std::vector<OblivatorSortLevel>& out,
                   const std::vector<OblivatorSortLevel>& levels)
{
    out.insert(out.end(), levels.begin(), levels.end());
}

std::vector<OblivatorSortLevel> make_oblivator_merge_schedule(int64_t lo,
                                                              int64_t hi,
                                                              bool ascending)
{
    std::vector<OblivatorSortLevel> levels;
    if (hi <= lo + 1) return levels;

    // The bitonic merge for arbitrary lengths, as in OBLIVIATOR (cited in
    // THIRD_PARTY_NOTICES.md): the greatest power of two below the range length
    // is the comparison distance, so no dummy rows are needed.
    const int64_t mid_len = prev_pow2_less_than(hi - lo);
    OblivatorSortLevel first;
    first.comparators.reserve(static_cast<size_t>(hi - mid_len - lo));
    for (int64_t i = lo; i < hi - mid_len; ++i)
    {
        first.comparators.push_back({i, i + mid_len, ascending});
    }
    levels.push_back(std::move(first));

    auto left = make_oblivator_merge_schedule(lo, lo + mid_len, ascending);
    auto right = make_oblivator_merge_schedule(lo + mid_len, hi, ascending);
    append_levels(levels, left);
    append_levels(levels, right);
    return levels;
}

std::vector<OblivatorSortLevel> make_oblivator_sort_schedule(int64_t lo,
                                                             int64_t hi,
                                                             bool ascending)
{
    std::vector<OblivatorSortLevel> levels;
    if (hi <= lo + 1) return levels;

    const int64_t mid = lo + (hi - lo) / 2;
    auto left = make_oblivator_sort_schedule(lo, mid, !ascending);
    auto right = make_oblivator_sort_schedule(mid, hi, ascending);
    append_levels(levels, left);
    append_levels(levels, right);

    auto merge = make_oblivator_merge_schedule(lo, hi, ascending);
    append_levels(levels, merge);
    return levels;
}

std::vector<int64_t> bool_const_vector(int64_t count, int64_t bit)
{
    std::vector<int64_t> out;
    if (mpc_backend::is_server())
    {
        out.assign(static_cast<size_t>(count), bool_const_share(bit));
    }
    return out;
}

std::vector<int64_t> arith_const_vector(int64_t count, int64_t value)
{
    std::vector<int64_t> out;
    if (mpc_backend::is_server())
    {
        out.assign(static_cast<size_t>(count), arith_const_share(value));
    }
    return out;
}

// Bool-domain share of a public multi-bit constant: rank 1 carries the value,
// every other rank carries 0, so the XOR opens to `value`.
std::vector<int64_t> bool_const_value_vector(int64_t count, int64_t value)
{
    std::vector<int64_t> out;
    if (mpc_backend::is_server())
    {
        const int64_t share =
            (mpc_backend::rank() == 1) ? value : int64_t{0};
        out.assign(static_cast<size_t>(count), share);
    }
    return out;
}

std::vector<int64_t> bool_not_vector(std::vector<int64_t> shares)
{
    if (mpc_backend::is_server() && mpc_backend::rank() == 1)
    {
        for (auto& s : shares)
        {
            s ^= 1;
        }
    }
    return shares;
}

std::vector<int64_t> bool_or_vector(std::vector<int64_t> a,
                                    std::vector<int64_t> b)
{
    auto not_a = bool_not_vector(std::move(a));
    auto not_b = bool_not_vector(std::move(b));
    auto both_not = mpc_backend::bool_and(not_a, not_b, kBoolMaskWidth);
    return bool_not_vector(std::move(both_not));
}

void apply_orq_swap_column(
    SecColumn& col,
    const std::vector<int64_t>& sel,
    const std::vector<std::pair<int64_t, int64_t>>& pairs)
{
    std::vector<int64_t> left;
    std::vector<int64_t> right;
    if (mpc_backend::is_server())
    {
        left.reserve(pairs.size());
        right.reserve(pairs.size());
        for (const auto& [a, b] : pairs)
        {
            left.push_back(col.shares[static_cast<size_t>(a)]);
            right.push_back(col.shares[static_cast<size_t>(b)]);
        }
    }

    auto sel_copy = sel;
    auto right_copy = right;
    auto left_copy = left;
    std::pair<std::vector<int64_t>, std::vector<int64_t>> swapped;
    if (col.domain == ShareDomain::kArith)
    {
        swapped = mpc_backend::arith_mux_bidir(sel_copy, right_copy,
                                               left_copy, col.bit_width);
    }
    else
    {
        swapped = mpc_backend::bool_mux_bidir(sel_copy, right_copy,
                                              left_copy, col.bit_width);
    }

    if (mpc_backend::is_server())
    {
        for (size_t i = 0; i < pairs.size(); ++i)
        {
            col.shares[static_cast<size_t>(pairs[i].first)] = swapped.first[i];
            col.shares[static_cast<size_t>(pairs[i].second)] = swapped.second[i];
        }
    }
}

std::vector<int64_t> compute_orq_level_swap(
    const std::vector<SecColumn>& keys,
    const std::vector<OrqSortDirection>& directions,
    const OblivatorSortLevel& level,
    std::vector<std::pair<int64_t, int64_t>>& pairs_out)
{
    pairs_out.clear();
    pairs_out.reserve(level.comparators.size());
    for (const auto& cmp : level.comparators)
    {
        pairs_out.emplace_back(cmp.left, cmp.right);
    }
    if (pairs_out.empty()) return {};

    std::vector<int64_t> swap = bool_const_vector(
        static_cast<int64_t>(pairs_out.size()), 0);
    std::vector<int64_t> prefix_equal = bool_const_vector(
        static_cast<int64_t>(pairs_out.size()), 1);

    for (size_t k = 0; k < keys.size(); ++k)
    {
        const auto& key = keys[k];
        std::vector<int64_t> left;
        std::vector<int64_t> right;
        std::vector<int64_t> less_lhs;
        std::vector<int64_t> less_rhs;
        if (mpc_backend::is_server())
        {
            left.reserve(pairs_out.size());
            right.reserve(pairs_out.size());
            less_lhs.reserve(pairs_out.size());
            less_rhs.reserve(pairs_out.size());
            for (const auto& cmp : level.comparators)
            {
                const int64_t l = key.shares[static_cast<size_t>(cmp.left)];
                const int64_t r = key.shares[static_cast<size_t>(cmp.right)];
                left.push_back(l);
                right.push_back(r);

                const bool want_desc =
                    (directions[k] == OrqSortDirection::kDesc)
                    ^ (!cmp.ascending);
                if (want_desc)
                {
                    // Right row precedes left row under DESC iff left < right.
                    less_lhs.push_back(l);
                    less_rhs.push_back(r);
                }
                else
                {
                    // Right row precedes left row under ASC iff right < left.
                    less_lhs.push_back(r);
                    less_rhs.push_back(l);
                }
            }
        }

        auto eq_left = left;
        auto eq_right = right;
        auto key_equal = mpc_backend::bool_equal_xor_reduce(
            eq_left, eq_right, key.bit_width);
        auto key_wrong = mpc_backend::bool_less(less_lhs, less_rhs,
                                                key.bit_width);
        auto first_deciding_key = mpc_backend::bool_and(prefix_equal,
                                                       key_wrong,
                                                       kBoolMaskWidth);
        xor_bool_shares_inplace(swap, first_deciding_key);
        prefix_equal = mpc_backend::bool_and(prefix_equal, key_equal,
                                             kBoolMaskWidth);
    }

    return swap;
}

// -----------------------------------------------------------------------
// ORQ-style shuffle-quicksort (--orq_sort=quicksort)
// -----------------------------------------------------------------------

/// Sort protocol selected once per process via --orq_sort=bitonic|quicksort.
/// The compiled default is bitonic; the paper's experiments select quicksort.
enum class OrqSortProtocol
{
    kBitonic,
    kQuicksort,
};

OrqSortProtocol orq_sort_protocol()
{
    static const OrqSortProtocol protocol = []
    {
        const std::string* v = mpc_backend::find_user_param("orq_sort");
        if (v == nullptr || *v == "bitonic")
        {
            return OrqSortProtocol::kBitonic;
        }
        if (*v == "quicksort")
        {
            return OrqSortProtocol::kQuicksort;
        }
        throw std::logic_error(
            "--orq_sort must be 'bitonic' or 'quicksort', got '" + *v + "'");
    }();
    return protocol;
}

mpc_backend::ShuffleCorrMode shuffle_corr_mode()
{
    static const mpc_backend::ShuffleCorrMode mode = []
    {
        const std::string* v = mpc_backend::find_user_param("shuffle_corr");
        if (v == nullptr || *v == "dealer")
        {
            return mpc_backend::ShuffleCorrMode::kDealer;
        }
        if (*v == "dummy")
        {
            return mpc_backend::ShuffleCorrMode::kDummy;
        }
        throw std::logic_error(
            "--shuffle_corr must be 'dealer' or 'dummy', got '" + *v + "'");
    }();
    return mode;
}

/// Contiguous row range [start, end) still awaiting partitioning.
struct QuicksortSegment
{
    int64_t start = 0;
    int64_t end = 0;
};

/// One batched round of pivot comparisons: for every (element, pivot) pair
/// decide whether the element strictly precedes the pivot under the
/// composite order (keys with their directions, then tie-break tag ASC).
/// The tag carries the secret pre-shuffle row index, so the composite order
/// is a strict total order over distinct values — a precondition for
/// opening the bits (see orq_quicksort_table_inplace).
std::vector<int64_t> compute_quicksort_precedes(
    const std::vector<SecColumn>& keys,
    const std::vector<OrqSortDirection>& directions,
    const SecColumn& tag,
    const std::vector<std::pair<int64_t, int64_t>>& pairs)
{
    const auto n_pairs = static_cast<int64_t>(pairs.size());
    std::vector<int64_t> precedes = bool_const_vector(n_pairs, 0);
    std::vector<int64_t> prefix_equal = bool_const_vector(n_pairs, 1);

    for (size_t k = 0; k < keys.size(); ++k)
    {
        const auto& key = keys[k];
        std::vector<int64_t> eq_lhs;
        std::vector<int64_t> eq_rhs;
        std::vector<int64_t> less_lhs;
        std::vector<int64_t> less_rhs;
        if (mpc_backend::is_server())
        {
            eq_lhs.reserve(pairs.size());
            eq_rhs.reserve(pairs.size());
            less_lhs.reserve(pairs.size());
            less_rhs.reserve(pairs.size());
            for (const auto& [elem, pivot] : pairs)
            {
                const int64_t e = key.shares[static_cast<size_t>(elem)];
                const int64_t p = key.shares[static_cast<size_t>(pivot)];
                eq_lhs.push_back(e);
                eq_rhs.push_back(p);
                if (directions[k] == OrqSortDirection::kAsc)
                {
                    less_lhs.push_back(e);
                    less_rhs.push_back(p);
                }
                else
                {
                    less_lhs.push_back(p);
                    less_rhs.push_back(e);
                }
            }
        }
        auto key_equal = mpc_backend::bool_equal_xor_reduce(eq_lhs, eq_rhs,
                                                            key.bit_width);
        auto key_precedes = mpc_backend::bool_less(less_lhs, less_rhs,
                                                   key.bit_width);
        auto deciding = mpc_backend::bool_and(prefix_equal, key_precedes,
                                              kBoolMaskWidth);
        xor_bool_shares_inplace(precedes, deciding);
        prefix_equal = mpc_backend::bool_and(prefix_equal, key_equal,
                                             kBoolMaskWidth);
    }

    std::vector<int64_t> tag_lhs;
    std::vector<int64_t> tag_rhs;
    if (mpc_backend::is_server())
    {
        tag_lhs.reserve(pairs.size());
        tag_rhs.reserve(pairs.size());
        for (const auto& [elem, pivot] : pairs)
        {
            tag_lhs.push_back(tag.shares[static_cast<size_t>(elem)]);
            tag_rhs.push_back(tag.shares[static_cast<size_t>(pivot)]);
        }
    }
    auto tag_precedes = mpc_backend::bool_less(tag_lhs, tag_rhs,
                                               tag.bit_width);
    auto deciding = mpc_backend::bool_and(prefix_equal, tag_precedes,
                                          kBoolMaskWidth);
    xor_bool_shares_inplace(precedes, deciding);
    return precedes;
}

/// Swap two physical rows across every carried column. Plaintext share
/// swaps — free of MPC cost, identical on both servers because they act on
/// publicly opened comparison bits.
void quicksort_swap_rows(OrqSortResult& table, SecColumn& tag,
                         int64_t a, int64_t b)
{
    if (!mpc_backend::is_server() || a == b)
    {
        return;
    }
    const auto ia = static_cast<size_t>(a);
    const auto ib = static_cast<size_t>(b);
    for (auto& key : table.keys)
    {
        std::swap(key.shares[ia], key.shares[ib]);
    }
    for (auto& payload : table.payloads)
    {
        std::swap(payload.shares[ia], payload.shares[ib]);
    }
    std::swap(tag.shares[ia], tag.shares[ib]);
}

/// ORQ-style shuffle-then-quicksort, sorting `table` in place by `directions`
/// over table.keys.
///
/// Protocol per round (all active segments batched together):
///   1. compare every non-pivot element against its segment's first element
///      (the pivot) under the composite order,
///   2. open the comparison bits to all ranks (bool_open_public),
///   3. partition each segment with plaintext swaps (no oblivious muxes).
///
/// Leakage contract: rows are first passed through secret_shuffle under a
/// permutation hidden from both servers, and the composite order is made
/// strictly total by appending the secret pre-shuffle row index as final
/// tie-break key (ORQ's pad_input). The opened bits are then a function of
/// the hidden permutation alone, so in each server's view their joint
/// distribution depends only on n — never on the data. Both matter: without
/// distinctness, duplicate keys make transcripts data-dependent; without the
/// shuffle, sorted input takes O(n^2) comparisons.
///
/// The client mirrors the segment bookkeeping from the same opened bits so
/// its backend tag reservations stay in lockstep with the servers.
///
/// Side effect of the tag: the sort is stable w.r.t. the pre-shuffle input
/// order (the bitonic path is not).
void orq_quicksort_table_inplace(OrqSortResult& table,
                                 const std::vector<OrqSortDirection>& directions,
                                 int64_t n)
{
    int tag_width = 1;
    while ((int64_t{1} << tag_width) < n)
    {
        ++tag_width;
    }
    SecColumn tag;
    tag.name = "quicksort_tag";
    tag.domain = ShareDomain::kBool;
    tag.bit_width = tag_width;
    tag.row_count = n;
    if (mpc_backend::is_server())
    {
        // Public row index i, XOR-shared as (0, i): rank 1 carries the value.
        tag.shares.assign(static_cast<size_t>(n), 0);
        if (mpc_backend::rank() == 1)
        {
            for (int64_t i = 0; i < n; ++i)
            {
                tag.shares[static_cast<size_t>(i)] = i;
            }
        }
    }

    std::vector<mpc_backend::ShuffleColumn> shuffle_columns;
    shuffle_columns.reserve(table.keys.size() + table.payloads.size() + 1);
    for (auto& key : table.keys)
    {
        shuffle_columns.push_back(
            {&key.shares, key.bit_width, key.domain == ShareDomain::kArith});
    }
    for (auto& payload : table.payloads)
    {
        shuffle_columns.push_back({&payload.shares, payload.bit_width,
                                   payload.domain == ShareDomain::kArith});
    }
    shuffle_columns.push_back({&tag.shares, tag.bit_width, false});
    mpc_backend::secret_shuffle(shuffle_columns, n, shuffle_corr_mode());

    std::vector<QuicksortSegment> segments{{0, n}};
    while (!segments.empty())
    {
        std::vector<std::pair<int64_t, int64_t>> pairs;
        for (const auto& seg : segments)
        {
            for (int64_t j = seg.start + 1; j < seg.end; ++j)
            {
                pairs.emplace_back(j, seg.start);
            }
        }

        auto precedes_shares = compute_quicksort_precedes(table.keys,
                                                          directions, tag,
                                                          pairs);
        auto precedes = mpc_backend::bool_open_public(
            precedes_shares, static_cast<int64_t>(pairs.size()),
            kBoolMaskWidth);

        std::vector<QuicksortSegment> next_segments;
        size_t offset = 0;
        for (const auto& seg : segments)
        {
            // Lomuto partition on the opened bits; `boundary` ends at the
            // last element that strictly precedes the pivot.
            int64_t boundary = seg.start;
            for (int64_t j = seg.start + 1; j < seg.end; ++j)
            {
                if ((precedes[offset + static_cast<size_t>(j - seg.start - 1)]
                     & 1) != 0)
                {
                    ++boundary;
                    quicksort_swap_rows(table, tag, boundary, j);
                }
            }
            quicksort_swap_rows(table, tag, seg.start, boundary);
            offset += static_cast<size_t>(seg.end - seg.start - 1);

            if (boundary - seg.start >= 2)
            {
                next_segments.push_back({seg.start, boundary});
            }
            if (seg.end - (boundary + 1) >= 2)
            {
                next_segments.push_back({boundary + 1, seg.end});
            }
        }
        segments = std::move(next_segments);
    }
}

} // anonymous namespace

/// Under --orq_sort=quicksort this is RANK-ROUTE compaction, O(n) instead of
/// the O(n log n) of sorting by a validity flag:
///   1. B2A the validity bits; local prefix sums over the additive shares
///      give every row a destination rank — valid rows take their rank among
///      the valid (0..n_valid-1), invalid rows take n_valid + their rank
///      among the invalid — a TIE-FREE permutation of {0..n-1} by
///      construction, assembled with one arith multiply per row.
///   2. ONE secret shuffle over destinations + validity + every payload (a
///      single hidden permutation keeps all columns aligned).
///   3. Open the shuffled destinations, route rows to them with plaintext
///      moves, and truncate to the public bound.
/// Leakage contract: the only opened values are the shuffled destinations.
/// They form a permutation of {0..n-1} for EVERY input, so after the uniform
/// hidden shuffle their joint distribution in each server's view is the
/// uniform permutation, depending only on n — in particular the true number
/// of valid rows stays hidden from the servers, as in the quicksort above.
/// Stability holds by construction: prefix ranks are monotone in input
/// position within each validity class.
OpacResult orq_compact_valid_rows(const SecColumn& validity,
                                  const std::vector<SecColumn>& payloads,
                                  int64_t target_size)
{
    if (orq_sort_protocol() != OrqSortProtocol::kQuicksort)
    {
        return sec_opac(validity, payloads, target_size);
    }

    PRIVDEX_REQUIRE("orq_compact_valid_rows",
                     target_size >= 0 && target_size <= validity.row_count,
                     "target_size must be in [0, row_count]");
    const int64_t n = validity.row_count;
    for (const auto& payload : payloads)
    {
        PRIVDEX_REQUIRE("orq_compact_valid_rows", payload.row_count == n,
                         "payload row_count mismatch");
    }

    OpacResult result;
    result.validity = validity;
    result.payloads = payloads;

    if (n > 0)
    {
        // Destination ranks. All backend calls run on every rank in
        // lockstep; share arithmetic is server-only. Public constants enter
        // additive shares through the carrier rank, matching
        // arith_const_share.
        auto v_bool = validity.shares;
        auto va = mpc_backend::bool_to_arith(v_bool, kArithCountWidth);
        std::vector<int64_t> base; // B_i = n_valid + i - pv_i  (invalid dest)
        std::vector<int64_t> diff; // A_i - B_i with A_i = pv_i - 1 (valid dest)
        if (mpc_backend::is_server())
        {
            const bool carrier = mpc_backend::rank() == 1;
            base.resize(va.size());
            diff.resize(va.size());
            int64_t pv = 0;
            int64_t nv = 0;
            for (int64_t x : va) nv += x;
            for (size_t i = 0; i < va.size(); ++i)
            {
                pv += va[i];
                const int64_t pub_i =
                    carrier ? static_cast<int64_t>(i) : int64_t{0};
                const int64_t one = carrier ? int64_t{1} : int64_t{0};
                base[i] = nv + pub_i - pv;
                diff[i] = (pv - one) - base[i];
            }
        }
        auto prod = mpc_backend::arith_multiply(va, diff, kArithCountWidth);
        std::vector<int64_t> dest_arith;
        if (mpc_backend::is_server())
        {
            dest_arith.resize(prod.size());
            for (size_t i = 0; i < prod.size(); ++i)
            {
                dest_arith[i] = base[i] + prod[i];
            }
        }

        std::vector<mpc_backend::ShuffleColumn> shuffle_columns;
        shuffle_columns.reserve(2 + result.payloads.size());
        shuffle_columns.push_back({&dest_arith, kArithCountWidth, true});
        shuffle_columns.push_back({&result.validity.shares,
                                   result.validity.bit_width,
                                   result.validity.domain
                                       == ShareDomain::kArith});
        for (auto& payload : result.payloads)
        {
            shuffle_columns.push_back({&payload.shares, payload.bit_width,
                                       payload.domain == ShareDomain::kArith});
        }
        mpc_backend::secret_shuffle(shuffle_columns, n, shuffle_corr_mode());

        auto dest = mpc_backend::arith_open_public(dest_arith, n,
                                                   kArithCountWidth);

        // The permutation property is the root of both correctness and the
        // leakage contract; a protocol fault must fail loudly, never route
        // out of bounds.
        std::vector<char> seen(static_cast<size_t>(n), 0);
        for (int64_t i = 0; i < n; ++i)
        {
            const int64_t d = dest[static_cast<size_t>(i)];
            PRIVDEX_REQUIRE("orq_compact_valid_rows",
                             d >= 0 && d < n && !seen[static_cast<size_t>(d)],
                             "opened destinations must form a permutation");
            seen[static_cast<size_t>(d)] = 1;
        }

        if (mpc_backend::is_server())
        {
            std::vector<int64_t> routed(static_cast<size_t>(n));
            auto route = [&](std::vector<int64_t>& shares)
            {
                for (int64_t i = 0; i < n; ++i)
                {
                    routed[static_cast<size_t>(dest[static_cast<size_t>(i)])] =
                        shares[static_cast<size_t>(i)];
                }
                shares.assign(routed.begin(), routed.end());
            };
            route(result.validity.shares);
            for (auto& payload : result.payloads)
            {
                route(payload.shares);
            }
        }
    }

    auto truncate = [target_size](SecColumn& col)
    {
        col.row_count = target_size;
        if (mpc_backend::is_server())
        {
            col.shares.resize(static_cast<size_t>(target_size));
        }
    };
    truncate(result.validity);
    for (auto& payload : result.payloads)
    {
        truncate(payload);
    }
    return result;
}

// -----------------------------------------------------------------------
// sec_scan
// -----------------------------------------------------------------------

SecColumn sec_scan(const std::string& table, const std::string& column)
{
    SecColumn result;
    const auto* entry = Catalog::instance().find_table(table);
    if (!entry)
    {
        std::cerr << "[operator] sec_scan: unknown table '" << table << "'\n";
        return result;
    }

    int col_index = -1;
    for (size_t i = 0; i < entry->columns.size(); ++i)
    {
        if (entry->columns[i].name == column)
        {
            col_index = static_cast<int>(i);
            break;
        }
    }
    if (col_index < 0)
    {
        std::cerr << "[operator] sec_scan: unknown column '" << column
                  << "' in table '" << table << "'\n";
        return result;
    }

    const auto& meta = entry->columns[col_index];
    result.name = meta.name;
    result.domain = meta.domain;
    result.bit_width = meta.bit_width;
    result.row_count = entry->row_count;

    if (mpc_backend::is_server())
    {
        result.shares = entry->shares[col_index];
    }

    return result;
}

// -----------------------------------------------------------------------
// sec_filter_eq
// -----------------------------------------------------------------------

SecColumn sec_filter_eq(const SecColumn& col, int64_t literal_value)
{
    PRIVDEX_REQUIRE("sec_filter_eq", col.domain == ShareDomain::kBool,
                     "input column must be bool-domain");
    const auto num = static_cast<int>(col.row_count);

    // Step 1: gateway shares the literal (repeated N times).
    std::vector<int64_t> literal_origins;
    if (mpc_backend::is_client())
    {
        literal_origins.assign(static_cast<size_t>(num), literal_value);
    }
    auto literal_shares =
        mpc_backend::bool_share(literal_origins, col.bit_width);

    // Step 2: servers run equality against their column shares.
    SecColumn mask;
    mask.name = col.name + "_eq_mask";
    mask.domain = ShareDomain::kBool;
    mask.bit_width = kBoolMaskWidth;
    mask.row_count = col.row_count;

    auto col_shares = col.shares; // operator takes non-const ref
    mask.shares =
        mpc_backend::bool_equal_xor_reduce(col_shares, literal_shares,
                                           col.bit_width);

    return mask;
}

// -----------------------------------------------------------------------
// sec_filter_less
// -----------------------------------------------------------------------

SecColumn sec_filter_less(const SecColumn& col, int64_t literal_value)
{
    const auto num = static_cast<int>(col.row_count);

    std::vector<int64_t> literal_origins;
    if (mpc_backend::is_client())
    {
        literal_origins.assign(static_cast<size_t>(num), literal_value);
    }
    auto literal_shares =
        mpc_backend::bool_share(literal_origins, col.bit_width);

    SecColumn mask;
    mask.name = col.name + "_lt_mask";
    mask.domain = ShareDomain::kBool;
    mask.bit_width = kBoolMaskWidth;
    mask.row_count = col.row_count;

    auto col_shares = col.shares;
    mask.shares =
        mpc_backend::bool_less(col_shares, literal_shares, col.bit_width);

    return mask;
}

// -----------------------------------------------------------------------
// sec_mask_and
// -----------------------------------------------------------------------

SecColumn sec_mask_and(const SecColumn& a, const SecColumn& b)
{
    // Both operands must be 1-bit bool-domain masks of the same length.
    // The underlying bool_and runs at kBoolMaskWidth, so wider shares would
    // leave high bits unmasked and break downstream sec_bool_not / reveals.
    PRIVDEX_REQUIRE("sec_mask_and", a.domain == ShareDomain::kBool,
                     "lhs must be bool-domain");
    PRIVDEX_REQUIRE("sec_mask_and", b.domain == ShareDomain::kBool,
                     "rhs must be bool-domain");
    PRIVDEX_REQUIRE("sec_mask_and", a.bit_width == kBoolMaskWidth,
                     "lhs must have bit_width == 1");
    PRIVDEX_REQUIRE("sec_mask_and", b.bit_width == kBoolMaskWidth,
                     "rhs must have bit_width == 1");
    PRIVDEX_REQUIRE("sec_mask_and", a.row_count == b.row_count,
                     "row_count mismatch");

    SecColumn result;
    result.name = "and_mask";
    result.domain = ShareDomain::kBool;
    result.bit_width = kBoolMaskWidth;
    result.row_count = a.row_count;

    auto a_shares = a.shares;
    auto b_shares = b.shares;
    result.shares =
        mpc_backend::bool_and(a_shares, b_shares, kBoolMaskWidth);

    return result;
}

// -----------------------------------------------------------------------
// sec_project
// -----------------------------------------------------------------------

SecColumn sec_project(const SecColumn& col)
{
    return col;
}

// -----------------------------------------------------------------------
// sec_count
// -----------------------------------------------------------------------

int64_t sec_count(const SecColumn& mask)
{
    return sec_reveal_scalar(sec_count_secret(mask));
}

SecColumn sec_count_secret(const SecColumn& mask)
{
    auto mask_shares = mask.shares;
    auto arith_shares =
        mpc_backend::bool_to_arith(mask_shares, kArithCountWidth);

    SecColumn result;
    result.name = mask.name + "_count_secret";
    result.domain = ShareDomain::kArith;
    result.bit_width = kArithCountWidth;
    result.row_count = 1;

    if (mpc_backend::is_server())
    {
        result.shares.push_back(sum_shares(arith_shares));
    }
    return result;
}

SecColumn sec_sum_secret(const SecColumn& col)
{
    SecColumn arith = col;
    if (col.domain != ShareDomain::kArith)
    {
        auto shares = col.shares;
        arith.domain = ShareDomain::kArith;
        arith.bit_width = kArithCountWidth;
        arith.shares = mpc_backend::bool_to_arith(shares, kArithCountWidth);
    }

    SecColumn result;
    result.name = col.name + "_sum_secret";
    result.domain = ShareDomain::kArith;
    result.bit_width = kArithCountWidth;
    result.row_count = 1;

    if (mpc_backend::is_server())
    {
        result.shares.push_back(sum_shares(arith.shares));
    }
    return result;
}

SecColumn sec_masked_sum_secret(const SecColumn& mask, const SecColumn& col)
{
    auto mask_shares = mask.shares;
    auto mask_arith =
        mpc_backend::bool_to_arith(mask_shares, kArithCountWidth);

    std::vector<int64_t> col_arith;
    if (col.domain == ShareDomain::kArith)
    {
        col_arith = col.shares;
    }
    else
    {
        auto col_shares = col.shares;
        col_arith = mpc_backend::bool_to_arith(col_shares, kArithCountWidth);
    }

    auto weighted = mpc_backend::arith_multiply(mask_arith, col_arith,
                                                kArithCountWidth);

    SecColumn result;
    result.name = col.name + "_masked_sum_secret";
    result.domain = ShareDomain::kArith;
    result.bit_width = kArithCountWidth;
    result.row_count = 1;

    if (mpc_backend::is_server())
    {
        result.shares.push_back(sum_shares(weighted));
    }
    return result;
}

// -----------------------------------------------------------------------
// sec_reveal_scalar
// -----------------------------------------------------------------------

int64_t sec_reveal_scalar(const SecColumn& val)
{
    std::vector<int64_t> shares;
    if (mpc_backend::is_server())
    {
        shares = val.shares;
    }
    std::vector<int64_t> reconstructed;
    if (val.domain == ShareDomain::kArith)
    {
        reconstructed =
            mpc_backend::arith_reconstruct(shares, val.bit_width);
    }
    else
    {
        reconstructed =
            mpc_backend::bool_reconstruct(shares, val.bit_width);
    }

    if (mpc_backend::is_client())
    {
        return reconstructed.empty() ? 0 : reconstructed[0];
    }
    return 0;
}

// -----------------------------------------------------------------------
// sec_materialized_join_eq — general materialized pair join
// -----------------------------------------------------------------------

MaterializedJoinResult sec_materialized_join_eq(
    const SecColumn& left_validity,
    const SecColumn& left_key,
    const SecColumn& right_validity,
    const SecColumn& right_key,
    const std::vector<SecColumn>& left_payloads,
    const std::vector<SecColumn>& right_payloads)
{
    PRIVDEX_REQUIRE("sec_materialized_join_eq",
                     left_key.domain == ShareDomain::kBool,
                     "left_key must be bool-domain");
    PRIVDEX_REQUIRE("sec_materialized_join_eq",
                     right_key.domain == ShareDomain::kBool,
                     "right_key must be bool-domain");
    PRIVDEX_REQUIRE("sec_materialized_join_eq",
                     left_key.bit_width == right_key.bit_width,
                     "left_key and right_key must share bit_width");

    const int64_t n = left_key.row_count;
    const int64_t m = right_key.row_count;
    PRIVDEX_REQUIRE("sec_materialized_join_eq", n >= 0,
                     "left_key row_count must be non-negative");
    PRIVDEX_REQUIRE("sec_materialized_join_eq", m >= 0,
                     "right_key row_count must be non-negative");
    PRIVDEX_REQUIRE("sec_materialized_join_eq",
                     m == 0 || n <= std::numeric_limits<int64_t>::max() / m,
                     "pair relation row_count overflow");
    const int64_t pair_count = n * m;

    const bool has_left_validity = (left_validity.row_count != 0);
    if (has_left_validity)
    {
        PRIVDEX_REQUIRE("sec_materialized_join_eq",
                         left_validity.domain == ShareDomain::kBool,
                         "left_validity must be bool-domain");
        PRIVDEX_REQUIRE("sec_materialized_join_eq",
                         left_validity.bit_width == kBoolMaskWidth,
                         "left_validity must be a 1-bit mask");
        PRIVDEX_REQUIRE("sec_materialized_join_eq",
                         left_validity.row_count == n,
                         "left_validity must match left_key row_count");
    }

    const bool has_right_validity = (right_validity.row_count != 0);
    if (has_right_validity)
    {
        PRIVDEX_REQUIRE("sec_materialized_join_eq",
                         right_validity.domain == ShareDomain::kBool,
                         "right_validity must be bool-domain");
        PRIVDEX_REQUIRE("sec_materialized_join_eq",
                         right_validity.bit_width == kBoolMaskWidth,
                         "right_validity must be a 1-bit mask");
        PRIVDEX_REQUIRE("sec_materialized_join_eq",
                         right_validity.row_count == m,
                         "right_validity must match right_key row_count");
    }

    for (size_t c = 0; c < left_payloads.size(); ++c)
    {
        PRIVDEX_REQUIRE("sec_materialized_join_eq",
                         left_payloads[c].row_count == n,
                         ("left payload row_count mismatch (column "
                          + std::to_string(c) + ")").c_str());
    }
    for (size_t c = 0; c < right_payloads.size(); ++c)
    {
        PRIVDEX_REQUIRE("sec_materialized_join_eq",
                         right_payloads[c].row_count == m,
                         ("right payload row_count mismatch (column "
                          + std::to_string(c) + ")").c_str());
    }

    if (mpc_backend::is_server())
    {
        PRIVDEX_REQUIRE("sec_materialized_join_eq",
                         left_key.shares.size() == static_cast<size_t>(n),
                         "left_key shares.size() must equal row_count");
        PRIVDEX_REQUIRE("sec_materialized_join_eq",
                         right_key.shares.size() == static_cast<size_t>(m),
                         "right_key shares.size() must equal row_count");
        if (has_left_validity)
        {
            PRIVDEX_REQUIRE(
                "sec_materialized_join_eq",
                left_validity.shares.size() == static_cast<size_t>(n),
                "left_validity shares.size() must equal row_count");
        }
        if (has_right_validity)
        {
            PRIVDEX_REQUIRE(
                "sec_materialized_join_eq",
                right_validity.shares.size() == static_cast<size_t>(m),
                "right_validity shares.size() must equal row_count");
        }
        for (size_t c = 0; c < left_payloads.size(); ++c)
        {
            PRIVDEX_REQUIRE(
                "sec_materialized_join_eq",
                left_payloads[c].shares.size() == static_cast<size_t>(n),
                ("left payload shares.size() mismatch (column "
                 + std::to_string(c) + ")").c_str());
        }
        for (size_t c = 0; c < right_payloads.size(); ++c)
        {
            PRIVDEX_REQUIRE(
                "sec_materialized_join_eq",
                right_payloads[c].shares.size() == static_cast<size_t>(m),
                ("right payload shares.size() mismatch (column "
                 + std::to_string(c) + ")").c_str());
        }
    }

    MaterializedJoinResult result;
    result.validity.name = "materialized_join_validity";
    result.validity.domain = ShareDomain::kBool;
    result.validity.bit_width = kBoolMaskWidth;
    result.validity.row_count = pair_count;

    result.left_payloads.reserve(left_payloads.size());
    for (const auto& payload : left_payloads)
    {
        SecColumn out;
        out.name = "materialized_join_left_" + payload.name;
        out.domain = payload.domain;
        out.bit_width = payload.bit_width;
        out.row_count = pair_count;
        result.left_payloads.push_back(std::move(out));
    }

    result.right_payloads.reserve(right_payloads.size());
    for (const auto& payload : right_payloads)
    {
        SecColumn out;
        out.name = "materialized_join_right_" + payload.name;
        out.domain = payload.domain;
        out.bit_width = payload.bit_width;
        out.row_count = pair_count;
        result.right_payloads.push_back(std::move(out));
    }

    if (mpc_backend::is_server())
    {
        result.validity.shares.reserve(static_cast<size_t>(pair_count));
        for (auto& payload : result.left_payloads)
        {
            payload.shares.reserve(static_cast<size_t>(pair_count));
        }
        for (auto& payload : result.right_payloads)
        {
            payload.shares.reserve(static_cast<size_t>(pair_count));
        }
    }

    for (int64_t i = 0; i < m; ++i)
    {
        std::vector<int64_t> right_key_broadcast;
        if (mpc_backend::is_server())
        {
            right_key_broadcast.assign(
                static_cast<size_t>(n),
                right_key.shares[static_cast<size_t>(i)]);
        }

        auto left_key_copy = left_key.shares;
        auto hit_bool = mpc_backend::bool_equal_xor_reduce(
            left_key_copy, right_key_broadcast, left_key.bit_width);

        if (has_right_validity)
        {
            std::vector<int64_t> right_mask_broadcast;
            if (mpc_backend::is_server())
            {
                right_mask_broadcast.assign(
                    static_cast<size_t>(n),
                    right_validity.shares[static_cast<size_t>(i)]);
            }
            hit_bool = mpc_backend::bool_and(hit_bool, right_mask_broadcast,
                                             kBoolMaskWidth);
        }

        if (has_left_validity)
        {
            auto lv = left_validity.shares;
            hit_bool = mpc_backend::bool_and(hit_bool, lv, kBoolMaskWidth);
        }

        if (mpc_backend::is_server())
        {
            result.validity.shares.insert(result.validity.shares.end(),
                                          hit_bool.begin(), hit_bool.end());

            for (size_t c = 0; c < left_payloads.size(); ++c)
            {
                result.left_payloads[c].shares.insert(
                    result.left_payloads[c].shares.end(),
                    left_payloads[c].shares.begin(),
                    left_payloads[c].shares.end());
            }

            for (size_t c = 0; c < right_payloads.size(); ++c)
            {
                result.right_payloads[c].shares.insert(
                    result.right_payloads[c].shares.end(),
                    static_cast<size_t>(n),
                    right_payloads[c].shares[static_cast<size_t>(i)]);
            }
        }
    }

    return result;
}

// -----------------------------------------------------------------------
// sec_bool_not — local XOR flip
// -----------------------------------------------------------------------

SecColumn sec_bool_not(const SecColumn& mask)
{
    // Precondition: 1-bit bool-domain mask. The local XOR-flip below is only
    // valid when shares hold a single bit; wider shares would leave high bits
    // unchanged and produce an inconsistent "NOT".
    PRIVDEX_REQUIRE("sec_bool_not", mask.domain == ShareDomain::kBool,
                     "input must be bool-domain");
    PRIVDEX_REQUIRE("sec_bool_not", mask.bit_width == kBoolMaskWidth,
                     "input must have bit_width == 1");

    SecColumn result = mask;
    result.name = mask.name + "_not";
    // In XOR secret sharing, NOT(s0 XOR s1) = (s0 XOR 1) XOR s1.
    // Server rank 1 (the first server) flips its shares.
    if (mpc_backend::is_server() && mpc_backend::rank() == 1)
    {
        for (auto& s : result.shares)
        {
            s ^= 1;
        }
    }
    return result;
}

// -----------------------------------------------------------------------
// Element-wise arithmetic helpers
// -----------------------------------------------------------------------

namespace
{

/// Convert a SecColumn to arith domain if it is currently in bool domain.
/// If already arith, returns a copy unchanged.
SecColumn ensure_arith(const SecColumn& col)
{
    if (col.domain == ShareDomain::kArith)
    {
        return col;
    }
    SecColumn result;
    result.name = col.name + "_arith";
    result.domain = ShareDomain::kArith;
    result.bit_width = kArithCountWidth;
    result.row_count = col.row_count;

    auto shares = col.shares;
    result.shares = mpc_backend::bool_to_arith(shares, kArithCountWidth);
    return result;
}

/// Expand a literal marker (row_count == 0, gateway stores value in
/// shares[0]) into a full N-element arith-domain column.
SecColumn broadcast_literal(const SecColumn& lit, int64_t target_rows)
{
    std::vector<int64_t> origins;
    if (mpc_backend::is_client() && !lit.shares.empty())
    {
        origins.assign(static_cast<size_t>(target_rows), lit.shares[0]);
    }
    auto shares = mpc_backend::arith_share(origins, kArithCountWidth);

    SecColumn result;
    result.name = lit.name + "_bcast";
    result.domain = ShareDomain::kArith;
    result.bit_width = kArithCountWidth;
    result.row_count = target_rows;
    if (mpc_backend::is_server())
    {
        result.shares = std::move(shares);
    }
    return result;
}

/// Prepare two operands for element-wise arithmetic: convert to arith
/// domain and expand literal broadcasts.
void prepare_arith_pair(const SecColumn& a, const SecColumn& b,
                        SecColumn& out_a, SecColumn& out_b)
{
    out_a = ensure_arith(a);
    out_b = ensure_arith(b);

    if (out_a.row_count == 0 && out_b.row_count > 0)
    {
        out_a = broadcast_literal(a, out_b.row_count);
    }
    else if (out_b.row_count == 0 && out_a.row_count > 0)
    {
        out_b = broadcast_literal(b, out_a.row_count);
    }
    else if (out_a.row_count == 0 && out_b.row_count == 0)
    {
        // A column without rows, for example from an index scan of an empty
        // range: the result has no rows either. The other operand is a second
        // such column or a literal; the binder folds operations on two literals.
        out_a.shares.clear();
        out_b.shares.clear();
    }
}

SecColumn ensure_scalar_arith(const SecColumn& col)
{
    SecColumn result = ensure_arith(col);
    if (result.row_count == 0)
    {
        result = broadcast_literal(col, 1);
    }
    return result;
}

SecColumn scalar_bool_bits(const SecColumn& col)
{
    SecColumn scalar = ensure_scalar_arith(col);
    SecColumn result;
    result.name = scalar.name + "_bits";
    result.domain = ShareDomain::kBool;
    result.bit_width = kArithCountWidth;
    result.row_count = 1;

    auto shares = scalar.shares;
    result.shares = mpc_backend::arith_to_bool(shares, kArithCountWidth);
    return result;
}

SecColumn scalar_equal(const SecColumn& a, const SecColumn& b)
{
    SecColumn lhs = scalar_bool_bits(a);
    SecColumn rhs = scalar_bool_bits(b);

    SecColumn result;
    result.name = "scalar_equal";
    result.domain = ShareDomain::kBool;
    result.bit_width = kBoolMaskWidth;
    result.row_count = 1;

    auto lhs_shares = lhs.shares;
    auto rhs_shares = rhs.shares;
    result.shares = mpc_backend::bool_equal_xor_reduce(
        lhs_shares, rhs_shares, kArithCountWidth);
    return result;
}

SecColumn scalar_non_zero_mask(const SecColumn& val)
{
    SecColumn zero = make_secret_scalar("zero", 0);
    return sec_bool_not(scalar_equal(val, zero));
}

} // anonymous namespace

// -----------------------------------------------------------------------
// ORQ-style oblivious relational operators
// -----------------------------------------------------------------------

OrqSortResult sec_orq_table_sort(
    const std::vector<SecColumn>& keys,
    const std::vector<OrqSortDirection>& directions,
    const std::vector<SecColumn>& payload_columns)
{
    PRIVDEX_REQUIRE("sec_orq_table_sort", !keys.empty(),
                     "at least one sort key is required");
    PRIVDEX_REQUIRE("sec_orq_table_sort",
                     keys.size() == directions.size(),
                     "directions.size() must equal keys.size()");

    const int64_t n = keys.front().row_count;
    for (size_t i = 0; i < keys.size(); ++i)
    {
        PRIVDEX_REQUIRE("sec_orq_table_sort",
                         keys[i].domain == ShareDomain::kBool,
                         "sort keys must be bool-domain");
        PRIVDEX_REQUIRE("sec_orq_table_sort",
                         keys[i].row_count == n,
                         "all sort keys must share row_count");
        PRIVDEX_REQUIRE("sec_orq_table_sort",
                         keys[i].bit_width > 0 && keys[i].bit_width <= 62,
                         "sort key bit_width must be in [1, 62]");
        if (mpc_backend::is_server())
        {
            PRIVDEX_REQUIRE("sec_orq_table_sort",
                             keys[i].shares.size()
                                 == static_cast<size_t>(n),
                             "sort key shares.size() must equal row_count");
        }
    }
    for (size_t i = 0; i < payload_columns.size(); ++i)
    {
        PRIVDEX_REQUIRE("sec_orq_table_sort",
                         payload_columns[i].row_count == n,
                         "payload columns must share key row_count");
        if (mpc_backend::is_server())
        {
            PRIVDEX_REQUIRE("sec_orq_table_sort",
                             payload_columns[i].shares.size()
                                 == static_cast<size_t>(n),
                             "payload shares.size() must equal row_count");
        }
    }

    OrqSortResult result;
    result.keys = keys;
    result.payloads = payload_columns;
    for (auto& key : result.keys)
    {
        key.name = "orq_sort_" + key.name;
    }
    for (auto& payload : result.payloads)
    {
        payload.name = "orq_sort_" + payload.name;
    }

    if (n <= 1)
    {
        return result;
    }

    if (orq_sort_protocol() == OrqSortProtocol::kQuicksort)
    {
        orq_quicksort_table_inplace(result, directions, n);
        return result;
    }

    const auto levels = make_oblivator_sort_schedule(0, n, /*ascending=*/true);
    for (const auto& level : levels)
    {
        std::vector<std::pair<int64_t, int64_t>> pairs;
        auto swap = compute_orq_level_swap(result.keys, directions, level,
                                           pairs);
        if (pairs.empty()) continue;
        for (auto& key : result.keys)
        {
            apply_orq_swap_column(key, swap, pairs);
        }
        for (auto& payload : result.payloads)
        {
            apply_orq_swap_column(payload, swap, pairs);
        }
    }

    return result;
}

SecColumn sec_orq_distinct_sorted(const std::vector<SecColumn>& sorted_keys)
{
    int64_t n = 0;
    if (!sorted_keys.empty())
    {
        n = sorted_keys.front().row_count;
        for (const auto& key : sorted_keys)
        {
            PRIVDEX_REQUIRE("sec_orq_distinct_sorted",
                             key.domain == ShareDomain::kBool,
                             "distinct keys must be bool-domain");
            PRIVDEX_REQUIRE("sec_orq_distinct_sorted",
                             key.row_count == n,
                             "distinct keys must share row_count");
            if (mpc_backend::is_server())
            {
                PRIVDEX_REQUIRE("sec_orq_distinct_sorted",
                                 key.shares.size()
                                     == static_cast<size_t>(n),
                                 "key shares.size() must equal row_count");
            }
        }
    }

    SecColumn result;
    result.name = "orq_distinct";
    result.domain = ShareDomain::kBool;
    result.bit_width = kBoolMaskWidth;
    result.row_count = n;
    if (n == 0)
    {
        return result;
    }

    if (sorted_keys.empty())
    {
        if (mpc_backend::is_server())
        {
            result.shares.assign(static_cast<size_t>(n), 0);
            result.shares[0] = bool_const_share(1);
        }
        return result;
    }

    std::vector<int64_t> any_diff =
        bool_const_vector(n - 1, 0);
    bool first_key = true;
    for (const auto& key : sorted_keys)
    {
        std::vector<int64_t> prev;
        std::vector<int64_t> cur;
        if (mpc_backend::is_server())
        {
            prev.reserve(static_cast<size_t>(n - 1));
            cur.reserve(static_cast<size_t>(n - 1));
            for (int64_t i = 1; i < n; ++i)
            {
                prev.push_back(key.shares[static_cast<size_t>(i - 1)]);
                cur.push_back(key.shares[static_cast<size_t>(i)]);
            }
        }
        auto eq = mpc_backend::bool_equal_xor_reduce(prev, cur,
                                                     key.bit_width);
        auto diff = bool_not_vector(std::move(eq));
        if (first_key)
        {
            any_diff = std::move(diff);
            first_key = false;
        }
        else
        {
            any_diff = bool_or_vector(std::move(any_diff), std::move(diff));
        }
    }

    if (mpc_backend::is_server())
    {
        result.shares.reserve(static_cast<size_t>(n));
        result.shares.push_back(bool_const_share(1));
        result.shares.insert(result.shares.end(), any_diff.begin(),
                             any_diff.end());
    }
    return result;
}

namespace
{

SecColumn make_orq_group_end_mask(const std::vector<SecColumn>& sorted_keys,
                                  const SecColumn& validity_mask)
{
    const int64_t n = !sorted_keys.empty()
        ? sorted_keys.front().row_count
        : validity_mask.row_count;

    const bool has_validity = validity_mask.row_count != 0;
    if (has_validity)
    {
        PRIVDEX_REQUIRE("sec_orq_aggnet_sorted",
                         validity_mask.domain == ShareDomain::kBool,
                         "validity_mask must be bool-domain");
        PRIVDEX_REQUIRE("sec_orq_aggnet_sorted",
                         validity_mask.bit_width == kBoolMaskWidth,
                         "validity_mask must have bit_width == 1");
        PRIVDEX_REQUIRE("sec_orq_aggnet_sorted",
                         validity_mask.row_count == n,
                         "validity_mask row_count mismatch");
    }

    SecColumn candidate;
    candidate.name = "orq_group_end_candidate";
    candidate.domain = ShareDomain::kBool;
    candidate.bit_width = kBoolMaskWidth;
    candidate.row_count = n;
    if (n == 0)
    {
        return candidate;
    }

    std::vector<int64_t> next_break = bool_const_vector(n - 1, 0);
    bool initialized = false;
    for (const auto& key : sorted_keys)
    {
        std::vector<int64_t> cur;
        std::vector<int64_t> next;
        if (mpc_backend::is_server())
        {
            cur.reserve(static_cast<size_t>(n - 1));
            next.reserve(static_cast<size_t>(n - 1));
            for (int64_t i = 0; i + 1 < n; ++i)
            {
                cur.push_back(key.shares[static_cast<size_t>(i)]);
                next.push_back(key.shares[static_cast<size_t>(i + 1)]);
            }
        }
        auto eq = mpc_backend::bool_equal_xor_reduce(cur, next,
                                                     key.bit_width);
        auto diff = bool_not_vector(std::move(eq));
        if (!initialized)
        {
            next_break = std::move(diff);
            initialized = true;
        }
        else
        {
            next_break = bool_or_vector(std::move(next_break),
                                        std::move(diff));
        }
    }

    if (has_validity)
    {
        std::vector<int64_t> next_valid;
        if (mpc_backend::is_server())
        {
            next_valid.reserve(static_cast<size_t>(n - 1));
            for (int64_t i = 0; i + 1 < n; ++i)
            {
                next_valid.push_back(
                    validity_mask.shares[static_cast<size_t>(i + 1)]);
            }
        }
        auto next_invalid = bool_not_vector(std::move(next_valid));
        if (initialized)
        {
            next_break = bool_or_vector(std::move(next_break),
                                        std::move(next_invalid));
        }
        else
        {
            next_break = std::move(next_invalid);
            initialized = true;
        }
    }

    if (!initialized)
    {
        next_break = bool_const_vector(n - 1, 0);
    }

    if (mpc_backend::is_server())
    {
        candidate.shares.reserve(static_cast<size_t>(n));
        candidate.shares.insert(candidate.shares.end(), next_break.begin(),
                                next_break.end());
        candidate.shares.push_back(bool_const_share(1));
    }

    if (!has_validity)
    {
        return candidate;
    }
    SecColumn result = sec_mask_and(candidate, validity_mask);
    result.name = "orq_group_end";
    return result;
}

// Equality over the FIRST `k_cols` columns of `sorted_keys` at the given
// distance; any trailing columns (e.g. a sort mark carried alongside the keys)
// are ignored. Returns group[i] = AND over k<k_cols of
// (sorted_keys[k][i] == sorted_keys[k][i+distance]).
std::vector<int64_t> orq_group_equal_at_distance(
    const std::vector<SecColumn>& sorted_keys,
    size_t k_cols,
    int64_t distance,
    int64_t n)
{
    const int64_t count = n - distance;
    if (k_cols == 0)
    {
        return bool_const_vector(count, 1);
    }

    // Batch every key column's at-distance equality into ONE xor-reduce:
    // concatenate the aligned slices of all K columns into a single K*count
    // vector so the log(width) AND-reduction runs once instead of once per
    // column -- K sequential calls collapse to 1, saving (K-1)*log(width)
    // interactive rounds on a networked deployment.
    //
    // Columns of different widths are reduced one by one, each at its own width,
    // because one batch would widen the narrow ones.
    bool uniform_width = true;
    const int width0 = sorted_keys[0].bit_width;
    for (size_t k = 1; k < k_cols; ++k)
    {
        if (sorted_keys[k].bit_width != width0)
        {
            uniform_width = false;
            break;
        }
    }

    if (k_cols >= 2 && !uniform_width)
    {
        std::vector<int64_t> group;
        for (size_t k = 0; k < k_cols; ++k)
        {
            const auto& key = sorted_keys[k];
            std::vector<int64_t> left;
            std::vector<int64_t> right;
            if (mpc_backend::is_server())
            {
                left.reserve(static_cast<size_t>(count));
                right.reserve(static_cast<size_t>(count));
                for (int64_t i = 0; i < count; ++i)
                {
                    left.push_back(key.shares[static_cast<size_t>(i)]);
                    right.push_back(
                        key.shares[static_cast<size_t>(i + distance)]);
                }
            }
            auto eq = mpc_backend::bool_equal_xor_reduce(left, right,
                                                         key.bit_width);
            group = (k == 0)
                ? std::move(eq)
                : mpc_backend::bool_and(group, eq, kBoolMaskWidth);
        }
        return group;
    }

    // Single column, or uniform width: one batched reduction over K*count pairs.
    std::vector<int64_t> a;
    std::vector<int64_t> b;
    if (mpc_backend::is_server())
    {
        a.reserve(static_cast<size_t>(count) * k_cols);
        b.reserve(static_cast<size_t>(count) * k_cols);
        for (size_t k = 0; k < k_cols; ++k)
        {
            const auto& key = sorted_keys[k];
            for (int64_t i = 0; i < count; ++i)
            {
                a.push_back(key.shares[static_cast<size_t>(i)]);
                b.push_back(key.shares[static_cast<size_t>(i + distance)]);
            }
        }
    }

    auto eq_all = mpc_backend::bool_equal_xor_reduce(a, b, width0);
    if (k_cols == 1)
    {
        return eq_all; // one column: the reduction output is the answer
    }

    // Fold the K contiguous per-column blocks: group[i] = AND_k eq_all[k*count+i].
    std::vector<int64_t> group;
    if (mpc_backend::is_server())
    {
        group.assign(eq_all.begin(), eq_all.begin() + count);
    }
    for (size_t k = 1; k < k_cols; ++k)
    {
        std::vector<int64_t> slice;
        if (mpc_backend::is_server())
        {
            const size_t base = k * static_cast<size_t>(count);
            slice.assign(eq_all.begin() + base, eq_all.begin() + base + count);
        }
        group = mpc_backend::bool_and(group, slice, kBoolMaskWidth);
    }
    return group;
}

} // anonymous namespace

OrqAggregateResult sec_orq_aggnet_sorted(
    const std::vector<SecColumn>& sorted_keys,
    const SecColumn& validity_mask,
    const std::vector<OrqAggregationSpec>& aggregations)
{
    int64_t n = validity_mask.row_count;
    if (!sorted_keys.empty())
    {
        n = sorted_keys.front().row_count;
    }
    PRIVDEX_REQUIRE("sec_orq_aggnet_sorted", n >= 0,
                     "row_count must be non-negative");
    for (const auto& key : sorted_keys)
    {
        PRIVDEX_REQUIRE("sec_orq_aggnet_sorted",
                         key.domain == ShareDomain::kBool,
                         "aggregation keys must be bool-domain");
        PRIVDEX_REQUIRE("sec_orq_aggnet_sorted",
                         key.row_count == n,
                         "aggregation keys must share row_count");
    }

    const bool has_validity = validity_mask.row_count != 0;
    if (has_validity)
    {
        PRIVDEX_REQUIRE("sec_orq_aggnet_sorted",
                         validity_mask.domain == ShareDomain::kBool,
                         "validity_mask must be bool-domain");
        PRIVDEX_REQUIRE("sec_orq_aggnet_sorted",
                         validity_mask.bit_width == kBoolMaskWidth,
                         "validity_mask must have bit_width == 1");
        PRIVDEX_REQUIRE("sec_orq_aggnet_sorted",
                         validity_mask.row_count == n,
                         "validity_mask row_count mismatch");
    }

    OrqAggregateResult result;
    result.validity = make_orq_group_end_mask(sorted_keys, validity_mask);
    result.validity.name = "orq_aggnet_validity";
    result.outputs.reserve(aggregations.size());

    std::vector<int64_t> validity_arith;
    if (has_validity)
    {
        auto validity_shares = validity_mask.shares;
        validity_arith = mpc_backend::bool_to_arith(validity_shares,
                                                    kArithCountWidth);
    }
    else
    {
        validity_arith = arith_const_vector(n, 1);
    }

    // SUM/COUNT accumulate additively in the arithmetic domain; MIN/MAX
    // accumulate by comparison in the boolean domain at the measure's width.
    std::vector<std::vector<int64_t>> accs;
    std::vector<OrqAggregateKind> acc_kinds;
    std::vector<int> acc_widths;
    accs.reserve(aggregations.size());
    for (size_t i = 0; i < aggregations.size(); ++i)
    {
        const auto& spec = aggregations[i];
        std::vector<int64_t> acc;
        int width = kArithCountWidth;
        if (spec.kind == OrqAggregateKind::kCount)
        {
            acc = validity_arith;
        }
        else if (spec.kind == OrqAggregateKind::kSum)
        {
            PRIVDEX_REQUIRE("sec_orq_aggnet_sorted",
                             spec.input.row_count == n,
                             "SUM input row_count mismatch");
            SecColumn input_arith = ensure_arith(spec.input);
            acc = input_arith.shares;
            if (has_validity)
            {
                auto validity_copy = validity_arith;
                acc = mpc_backend::arith_multiply(validity_copy, acc,
                                                  kArithCountWidth);
            }
        }
        else  // kMin / kMax
        {
            PRIVDEX_REQUIRE("sec_orq_aggnet_sorted",
                             spec.input.row_count == n,
                             "MIN/MAX input row_count mismatch");
            PRIVDEX_REQUIRE("sec_orq_aggnet_sorted",
                             spec.input.domain == ShareDomain::kBool,
                             "MIN/MAX input must be bool-domain");
            width = spec.input.bit_width;
            acc = spec.input.shares;
            if (has_validity)
            {
                // Neutralize invalid rows: MIN sees the max value, MAX sees 0.
                const int64_t sentinel = (spec.kind == OrqAggregateKind::kMin)
                    ? (width >= 64 ? int64_t{-1}
                                   : ((int64_t{1} << width) - 1))
                    : int64_t{0};
                auto sentinel_vec = bool_const_value_vector(n, sentinel);
                auto valid_copy = validity_mask.shares;
                acc = mpc_backend::bool_mux(valid_copy, acc, sentinel_vec,
                                            width);
            }
        }
        accs.push_back(std::move(acc));
        acc_kinds.push_back(spec.kind);
        acc_widths.push_back(width);

        SecColumn out;
        out.name = spec.output_name.empty()
            ? ("orq_aggnet_" + std::to_string(i))
            : spec.output_name;
        const bool is_minmax = spec.kind == OrqAggregateKind::kMin
            || spec.kind == OrqAggregateKind::kMax;
        out.domain = is_minmax ? ShareDomain::kBool : ShareDomain::kArith;
        out.bit_width = width;
        out.row_count = n;
        result.outputs.push_back(std::move(out));
    }

    for (int64_t distance = 1; distance < n; distance <<= 1)
    {
        const int64_t count = n - distance;
        auto group_bool = orq_group_equal_at_distance(sorted_keys,
                                                      sorted_keys.size(),
                                                      distance,
                                                      n);
        auto group_arith = mpc_backend::bool_to_arith(group_bool,
                                                      kArithCountWidth);
        for (size_t ai = 0; ai < accs.size(); ++ai)
        {
            auto& acc = accs[ai];
            std::vector<int64_t> src;
            std::vector<int64_t> dst;
            if (mpc_backend::is_server())
            {
                src.reserve(static_cast<size_t>(count));
                dst.reserve(static_cast<size_t>(count));
                for (int64_t i = 0; i < count; ++i)
                {
                    src.push_back(acc[static_cast<size_t>(i)]);
                    dst.push_back(acc[static_cast<size_t>(i + distance)]);
                }
            }

            std::vector<int64_t> updated;
            if (acc_kinds[ai] == OrqAggregateKind::kMin
                || acc_kinds[ai] == OrqAggregateKind::kMax)
            {
                const int w = acc_widths[ai];
                auto less = mpc_backend::bool_less(src, dst, w);  // src < dst
                std::vector<int64_t> combined;
                if (acc_kinds[ai] == OrqAggregateKind::kMin)
                {
                    auto less_copy = less;
                    combined = mpc_backend::bool_mux(less_copy, src, dst, w);
                }
                else
                {
                    auto less_copy = less;
                    combined = mpc_backend::bool_mux(less_copy, dst, src, w);
                }
                auto group_copy = group_bool;
                updated = mpc_backend::bool_mux(group_copy, combined, dst, w);
            }
            else
            {
                auto group_copy = group_arith;
                auto weighted = mpc_backend::arith_multiply(group_copy, src,
                                                            kArithCountWidth);
                updated = mpc_backend::arith_add(dst, weighted,
                                                 kArithCountWidth);
            }
            if (mpc_backend::is_server())
            {
                for (int64_t i = 0; i < count; ++i)
                {
                    acc[static_cast<size_t>(i + distance)] =
                        updated[static_cast<size_t>(i)];
                }
            }
        }
    }

    if (mpc_backend::is_server())
    {
        for (size_t i = 0; i < accs.size(); ++i)
        {
            result.outputs[i].shares = std::move(accs[i]);
        }
    }
    return result;
}

OrqJoinAggResult sec_orq_join_agg(
    const SecColumn& left_key,
    const SecColumn& left_validity,
    const SecColumn& right_key,
    const SecColumn& right_validity,
    const std::vector<SecColumn>& left_payloads,
    const std::vector<OrqAggregationSpec>& right_aggregations)
{
    PRIVDEX_REQUIRE("sec_orq_join_agg",
                     left_key.domain == ShareDomain::kBool,
                     "left_key must be bool-domain");
    PRIVDEX_REQUIRE("sec_orq_join_agg",
                     right_key.domain == ShareDomain::kBool,
                     "right_key must be bool-domain");
    PRIVDEX_REQUIRE("sec_orq_join_agg",
                     left_key.bit_width == right_key.bit_width,
                     "left_key and right_key must share bit_width");

    const int64_t n_left = left_key.row_count;
    const int64_t n_right = right_key.row_count;
    const bool has_left_validity = left_validity.row_count != 0;
    const bool has_right_validity = right_validity.row_count != 0;
    if (has_left_validity)
    {
        PRIVDEX_REQUIRE("sec_orq_join_agg",
                         left_validity.domain == ShareDomain::kBool,
                         "left_validity must be bool-domain");
        PRIVDEX_REQUIRE("sec_orq_join_agg",
                         left_validity.bit_width == kBoolMaskWidth,
                         "left_validity must have bit_width == 1");
        PRIVDEX_REQUIRE("sec_orq_join_agg",
                         left_validity.row_count == n_left,
                         "left_validity row_count mismatch");
    }
    if (has_right_validity)
    {
        PRIVDEX_REQUIRE("sec_orq_join_agg",
                         right_validity.domain == ShareDomain::kBool,
                         "right_validity must be bool-domain");
        PRIVDEX_REQUIRE("sec_orq_join_agg",
                         right_validity.bit_width == kBoolMaskWidth,
                         "right_validity must have bit_width == 1");
        PRIVDEX_REQUIRE("sec_orq_join_agg",
                         right_validity.row_count == n_right,
                         "right_validity row_count mismatch");
    }
    for (const auto& payload : left_payloads)
    {
        PRIVDEX_REQUIRE("sec_orq_join_agg",
                         payload.row_count == n_left,
                         "left payload row_count mismatch");
        PRIVDEX_REQUIRE("sec_orq_join_agg",
                         payload.domain == ShareDomain::kBool
                         || payload.domain == ShareDomain::kArith,
                         "left payload must be bool or arith domain");
    }

    std::vector<SecColumn> right_sort_keys{right_key};
    std::vector<OrqSortDirection> right_dirs{OrqSortDirection::kAsc};
    std::vector<SecColumn> right_payloads;
    if (has_right_validity)
    {
        right_sort_keys.push_back(right_validity);
        right_dirs.push_back(OrqSortDirection::kDesc);
    }
    std::vector<int> sum_payload_index(right_aggregations.size(), -1);
    for (size_t i = 0; i < right_aggregations.size(); ++i)
    {
        if (right_aggregations[i].kind == OrqAggregateKind::kSum)
        {
            PRIVDEX_REQUIRE("sec_orq_join_agg",
                             right_aggregations[i].input.row_count == n_right,
                             "right SUM input row_count mismatch");
            sum_payload_index[i] = static_cast<int>(right_payloads.size());
            right_payloads.push_back(right_aggregations[i].input);
        }
    }

    auto sorted_right = sec_orq_table_sort(right_sort_keys, right_dirs,
                                           right_payloads);

    SecColumn sorted_right_validity;
    if (has_right_validity)
    {
        sorted_right_validity = sorted_right.keys[1];
    }
    std::vector<OrqAggregationSpec> sorted_specs;
    sorted_specs.reserve(right_aggregations.size());
    for (size_t i = 0; i < right_aggregations.size(); ++i)
    {
        OrqAggregationSpec spec;
        spec.kind = right_aggregations[i].kind;
        spec.output_name = right_aggregations[i].output_name;
        if (spec.kind == OrqAggregateKind::kSum)
        {
            spec.input = sorted_right.payloads[
                static_cast<size_t>(sum_payload_index[i])];
        }
        sorted_specs.push_back(std::move(spec));
    }

    auto right_group = sec_orq_aggnet_sorted(
        {sorted_right.keys[0]}, sorted_right_validity, sorted_specs);

    const int64_t total = n_right + n_left;
    SecColumn concat_key;
    concat_key.name = "orq_join_key";
    concat_key.domain = ShareDomain::kBool;
    concat_key.bit_width = left_key.bit_width;
    concat_key.row_count = total;

    SecColumn is_agg;
    is_agg.name = "orq_join_is_agg";
    is_agg.domain = ShareDomain::kBool;
    is_agg.bit_width = kBoolMaskWidth;
    is_agg.row_count = total;

    SecColumn is_left;
    is_left.name = "orq_join_is_left";
    is_left.domain = ShareDomain::kBool;
    is_left.bit_width = kBoolMaskWidth;
    is_left.row_count = total;

    std::vector<SecColumn> concat_aggs;
    concat_aggs.reserve(right_group.outputs.size());
    for (const auto& out : right_group.outputs)
    {
        SecColumn c;
        c.name = "orq_join_" + out.name;
        c.domain = ShareDomain::kArith;
        c.bit_width = kArithCountWidth;
        c.row_count = total;
        concat_aggs.push_back(std::move(c));
    }

    std::vector<SecColumn> concat_left_payloads;
    concat_left_payloads.reserve(left_payloads.size());
    for (const auto& payload : left_payloads)
    {
        SecColumn c;
        c.name = "orq_join_left_" + payload.name;
        c.domain = payload.domain;
        c.bit_width = payload.bit_width;
        c.row_count = total;
        concat_left_payloads.push_back(std::move(c));
    }

    if (mpc_backend::is_server())
    {
        concat_key.shares.reserve(static_cast<size_t>(total));
        concat_key.shares.insert(concat_key.shares.end(),
                                 sorted_right.keys[0].shares.begin(),
                                 sorted_right.keys[0].shares.end());
        concat_key.shares.insert(concat_key.shares.end(),
                                 left_key.shares.begin(),
                                 left_key.shares.end());

        is_agg.shares.reserve(static_cast<size_t>(total));
        is_agg.shares.insert(is_agg.shares.end(),
                             right_group.validity.shares.begin(),
                             right_group.validity.shares.end());
        is_agg.shares.insert(is_agg.shares.end(), static_cast<size_t>(n_left),
                             0);

        is_left.shares.reserve(static_cast<size_t>(total));
        is_left.shares.insert(is_left.shares.end(), static_cast<size_t>(n_right),
                              0);
        if (has_left_validity)
        {
            is_left.shares.insert(is_left.shares.end(),
                                  left_validity.shares.begin(),
                                  left_validity.shares.end());
        }
        else
        {
            is_left.shares.insert(is_left.shares.end(),
                                  static_cast<size_t>(n_left),
                                  bool_const_share(1));
        }

        for (size_t a = 0; a < concat_aggs.size(); ++a)
        {
            concat_aggs[a].shares.reserve(static_cast<size_t>(total));
            concat_aggs[a].shares.insert(concat_aggs[a].shares.end(),
                                         right_group.outputs[a].shares.begin(),
                                         right_group.outputs[a].shares.end());
            concat_aggs[a].shares.insert(concat_aggs[a].shares.end(),
                                         static_cast<size_t>(n_left),
                                         0);
        }

        for (size_t p = 0; p < concat_left_payloads.size(); ++p)
        {
            concat_left_payloads[p].shares.reserve(static_cast<size_t>(total));
            concat_left_payloads[p].shares.insert(
                concat_left_payloads[p].shares.end(),
                static_cast<size_t>(n_right), 0);
            concat_left_payloads[p].shares.insert(
                concat_left_payloads[p].shares.end(),
                left_payloads[p].shares.begin(),
                left_payloads[p].shares.end());
        }
    }

    std::vector<SecColumn> concat_payloads;
    concat_payloads.reserve(2 + concat_left_payloads.size()
                            + concat_aggs.size());
    concat_payloads.push_back(is_agg);
    concat_payloads.push_back(is_left);
    concat_payloads.insert(concat_payloads.end(), concat_left_payloads.begin(),
                           concat_left_payloads.end());
    concat_payloads.insert(concat_payloads.end(), concat_aggs.begin(),
                           concat_aggs.end());

    auto sorted = sec_orq_table_sort(
        {concat_key, is_agg},
        {OrqSortDirection::kAsc, OrqSortDirection::kDesc},
        concat_payloads);

    const SecColumn& sorted_key = sorted.keys[0];
    const SecColumn& sorted_is_agg = sorted.payloads[0];
    const SecColumn& sorted_is_left = sorted.payloads[1];
    const size_t sorted_agg_offset = 2 + concat_left_payloads.size();

    SecColumn join_validity;
    join_validity.name = "orq_join_agg_validity";
    join_validity.domain = ShareDomain::kBool;
    join_validity.bit_width = kBoolMaskWidth;
    join_validity.row_count = total;

    SecColumn out_key = sorted_key;
    out_key.name = "orq_join_agg_left_key";
    std::vector<SecColumn> out_aggs;
    out_aggs.reserve(right_group.outputs.size());
    for (size_t a = 0; a < right_group.outputs.size(); ++a)
    {
        SecColumn out;
        out.name = right_group.outputs[a].name.empty()
            ? ("orq_join_agg_" + std::to_string(a))
            : right_group.outputs[a].name;
        out.domain = ShareDomain::kArith;
        out.bit_width = kArithCountWidth;
        out.row_count = total;
        out_aggs.push_back(std::move(out));
    }

    std::vector<int64_t> propagated_has;
    std::vector<std::vector<int64_t>> propagated_aggs(out_aggs.size());
    if (mpc_backend::is_server())
    {
        propagated_has = sorted_is_agg.shares;
        for (size_t a = 0; a < out_aggs.size(); ++a)
        {
            propagated_aggs[a] = sorted.payloads[sorted_agg_offset + a].shares;
        }
    }

    // ORQ's join uses a reverse aggregation network to copy aggregate rows to
    // matching rows in the same sorted key group. Here each group has at most
    // one aggregate row and sorting puts it first, so a log-depth forward
    // doubling pass broadcasts that row to the rest of the group.
    for (int64_t distance = 1; distance < total; distance <<= 1)
    {
        const int64_t count = total - distance;
        std::vector<int64_t> left_key;
        std::vector<int64_t> right_key;
        std::vector<int64_t> src_has;
        std::vector<int64_t> dst_has;
        if (mpc_backend::is_server())
        {
            left_key.reserve(static_cast<size_t>(count));
            right_key.reserve(static_cast<size_t>(count));
            src_has.reserve(static_cast<size_t>(count));
            dst_has.reserve(static_cast<size_t>(count));
            for (int64_t i = 0; i < count; ++i)
            {
                const auto src = static_cast<size_t>(i);
                const auto dst = static_cast<size_t>(i + distance);
                left_key.push_back(sorted_key.shares[src]);
                right_key.push_back(sorted_key.shares[dst]);
                src_has.push_back(propagated_has[src]);
                dst_has.push_back(propagated_has[dst]);
            }
        }

        auto key_equal = mpc_backend::bool_equal_xor_reduce(
            left_key, right_key, sorted_key.bit_width);
        auto select = mpc_backend::bool_and(key_equal, src_has,
                                            kBoolMaskWidth);
        auto one = bool_const_vector(count, 1);
        auto select_for_has = select;
        auto updated_has = mpc_backend::bool_mux(select_for_has, one, dst_has,
                                                 kBoolMaskWidth);
        if (mpc_backend::is_server())
        {
            for (int64_t i = 0; i < count; ++i)
            {
                propagated_has[static_cast<size_t>(i + distance)] =
                    updated_has[static_cast<size_t>(i)];
            }
        }

        for (size_t a = 0; a < propagated_aggs.size(); ++a)
        {
            std::vector<int64_t> src_agg;
            std::vector<int64_t> dst_agg;
            if (mpc_backend::is_server())
            {
                src_agg.reserve(static_cast<size_t>(count));
                dst_agg.reserve(static_cast<size_t>(count));
                for (int64_t i = 0; i < count; ++i)
                {
                    src_agg.push_back(
                        propagated_aggs[a][static_cast<size_t>(i)]);
                    dst_agg.push_back(propagated_aggs[a][
                        static_cast<size_t>(i + distance)]);
                }
            }
            auto select_for_agg = select;
            auto updated = mpc_backend::arith_mux(select_for_agg, src_agg,
                                                  dst_agg,
                                                  kArithCountWidth);
            if (mpc_backend::is_server())
            {
                for (int64_t i = 0; i < count; ++i)
                {
                    propagated_aggs[a][static_cast<size_t>(i + distance)] =
                        updated[static_cast<size_t>(i)];
                }
            }
        }
    }

    auto left_shares = sorted_is_left.shares;
    join_validity.shares = mpc_backend::bool_and(left_shares, propagated_has,
                                                 kBoolMaskWidth);
    if (mpc_backend::is_server())
    {
        for (size_t a = 0; a < out_aggs.size(); ++a)
        {
            out_aggs[a].shares = std::move(propagated_aggs[a]);
        }
    }

    std::vector<SecColumn> compact_payloads;
    compact_payloads.reserve(1 + concat_left_payloads.size()
                             + out_aggs.size());
    compact_payloads.push_back(out_key);
    for (size_t p = 0; p < concat_left_payloads.size(); ++p)
    {
        SecColumn out = sorted.payloads[2 + p];
        out.name = left_payloads[p].name.empty()
            ? ("orq_join_left_payload_" + std::to_string(p))
            : left_payloads[p].name;
        compact_payloads.push_back(std::move(out));
    }
    compact_payloads.insert(compact_payloads.end(), out_aggs.begin(),
                            out_aggs.end());
    auto compacted = orq_compact_valid_rows(join_validity, compact_payloads,
                                            n_left);

    OrqJoinAggResult result;
    result.validity = std::move(compacted.validity);
    result.validity.name = "orq_join_agg_validity";
    if (!compacted.payloads.empty())
    {
        result.left_key = std::move(compacted.payloads[0]);
        result.left_key.name = "orq_join_agg_left_key";
        size_t next = 1;
        for (size_t p = 0; p < left_payloads.size()
             && next < compacted.payloads.size(); ++p, ++next)
        {
            result.left_payloads.push_back(std::move(compacted.payloads[next]));
        }
        for (size_t a = next; a < compacted.payloads.size(); ++a)
        {
            result.aggregates.push_back(std::move(compacted.payloads[a]));
        }
    }
    return result;
}

// -----------------------------------------------------------------------
// sec_orq_join — table-output PK-FK inner equi-join
// -----------------------------------------------------------------------

OrqJoinResult sec_orq_join(
    const std::vector<SecColumn>& left_keys,
    const SecColumn& left_validity,
    const std::vector<SecColumn>& left_payloads,
    const std::vector<SecColumn>& right_keys,
    const SecColumn& right_validity,
    const std::vector<SecColumn>& right_payloads,
    OrqJoinType join_type)
{
    PRIVDEX_REQUIRE("sec_orq_join", !left_keys.empty(),
                     "join requires at least one key");
    PRIVDEX_REQUIRE("sec_orq_join", left_keys.size() == right_keys.size(),
                     "left/right key arity mismatch");

    const int64_t n_left = left_keys.front().row_count;
    const int64_t n_right = right_keys.front().row_count;
    PRIVDEX_REQUIRE("sec_orq_join", n_left >= 0 && n_right >= 0,
                     "row counts must be non-negative");
    const int64_t total = n_left + n_right;

    for (size_t k = 0; k < left_keys.size(); ++k)
    {
        PRIVDEX_REQUIRE("sec_orq_join",
                         left_keys[k].domain == ShareDomain::kBool
                         && right_keys[k].domain == ShareDomain::kBool,
                         "join keys must be bool-domain");
        PRIVDEX_REQUIRE("sec_orq_join",
                         left_keys[k].bit_width == right_keys[k].bit_width,
                         "join key bit_width mismatch");
        PRIVDEX_REQUIRE("sec_orq_join", left_keys[k].row_count == n_left,
                         "left key row_count mismatch");
        PRIVDEX_REQUIRE("sec_orq_join", right_keys[k].row_count == n_right,
                         "right key row_count mismatch");
    }
    for (const auto& p : left_payloads)
    {
        PRIVDEX_REQUIRE("sec_orq_join", p.row_count == n_left,
                         "left payload row_count mismatch");
    }
    for (const auto& p : right_payloads)
    {
        PRIVDEX_REQUIRE("sec_orq_join", p.row_count == n_right,
                         "right payload row_count mismatch");
    }

    const bool has_left_validity = left_validity.row_count != 0;
    const bool has_right_validity = right_validity.row_count != 0;

    // ---- Build the concatenated table [left rows ; right rows] ----
    // Sorting on (keys ASC, src_mark DESC) places, within each key group, the
    // single valid left (PK) row first so a forward doubling pass can copy its
    // payload down into the matching right rows.
    const size_t K = left_keys.size();
    std::vector<SecColumn> concat_keys(K);
    for (size_t k = 0; k < K; ++k)
    {
        SecColumn c;
        c.name = "orq_join_key_" + std::to_string(k);
        c.domain = ShareDomain::kBool;
        c.bit_width = left_keys[k].bit_width;
        c.row_count = total;
        concat_keys[k] = std::move(c);
    }

    SecColumn src_mark;  // 1 for valid left rows, 0 otherwise
    src_mark.name = "orq_join_src_mark";
    src_mark.domain = ShareDomain::kBool;
    src_mark.bit_width = kBoolMaskWidth;
    src_mark.row_count = total;

    SecColumn right_valid;  // 1 for valid right rows, 0 otherwise
    right_valid.name = "orq_join_right_valid";
    right_valid.domain = ShareDomain::kBool;
    right_valid.bit_width = kBoolMaskWidth;
    right_valid.row_count = total;

    std::vector<SecColumn> concat_left_payloads(left_payloads.size());
    for (size_t p = 0; p < left_payloads.size(); ++p)
    {
        SecColumn c;
        c.name = "orq_join_lp_" + std::to_string(p);
        c.domain = left_payloads[p].domain;
        c.bit_width = left_payloads[p].bit_width;
        c.row_count = total;
        concat_left_payloads[p] = std::move(c);
    }
    std::vector<SecColumn> concat_right_payloads(right_payloads.size());
    for (size_t p = 0; p < right_payloads.size(); ++p)
    {
        SecColumn c;
        c.name = "orq_join_rp_" + std::to_string(p);
        c.domain = right_payloads[p].domain;
        c.bit_width = right_payloads[p].bit_width;
        c.row_count = total;
        concat_right_payloads[p] = std::move(c);
    }

    if (mpc_backend::is_server())
    {
        for (size_t k = 0; k < K; ++k)
        {
            concat_keys[k].shares.reserve(static_cast<size_t>(total));
            concat_keys[k].shares.insert(concat_keys[k].shares.end(),
                                         left_keys[k].shares.begin(),
                                         left_keys[k].shares.end());
            concat_keys[k].shares.insert(concat_keys[k].shares.end(),
                                         right_keys[k].shares.begin(),
                                         right_keys[k].shares.end());
        }

        src_mark.shares.reserve(static_cast<size_t>(total));
        if (has_left_validity)
        {
            src_mark.shares.insert(src_mark.shares.end(),
                                   left_validity.shares.begin(),
                                   left_validity.shares.end());
        }
        else
        {
            src_mark.shares.insert(src_mark.shares.end(),
                                   static_cast<size_t>(n_left),
                                   bool_const_share(1));
        }
        src_mark.shares.insert(src_mark.shares.end(),
                               static_cast<size_t>(n_right), 0);

        right_valid.shares.reserve(static_cast<size_t>(total));
        right_valid.shares.insert(right_valid.shares.end(),
                                  static_cast<size_t>(n_left), 0);
        if (has_right_validity)
        {
            right_valid.shares.insert(right_valid.shares.end(),
                                      right_validity.shares.begin(),
                                      right_validity.shares.end());
        }
        else
        {
            right_valid.shares.insert(right_valid.shares.end(),
                                      static_cast<size_t>(n_right),
                                      bool_const_share(1));
        }

        for (size_t p = 0; p < left_payloads.size(); ++p)
        {
            concat_left_payloads[p].shares.reserve(static_cast<size_t>(total));
            concat_left_payloads[p].shares.insert(
                concat_left_payloads[p].shares.end(),
                left_payloads[p].shares.begin(),
                left_payloads[p].shares.end());
            concat_left_payloads[p].shares.insert(
                concat_left_payloads[p].shares.end(),
                static_cast<size_t>(n_right), 0);
        }
        for (size_t p = 0; p < right_payloads.size(); ++p)
        {
            concat_right_payloads[p].shares.reserve(static_cast<size_t>(total));
            concat_right_payloads[p].shares.insert(
                concat_right_payloads[p].shares.end(),
                static_cast<size_t>(n_left), 0);
            concat_right_payloads[p].shares.insert(
                concat_right_payloads[p].shares.end(),
                right_payloads[p].shares.begin(),
                right_payloads[p].shares.end());
        }
    }

    // ---- Sort on (keys ASC, src_mark DESC) ----
    std::vector<SecColumn> sort_keys = concat_keys;
    sort_keys.push_back(src_mark);
    std::vector<OrqSortDirection> sort_dirs(K, OrqSortDirection::kAsc);
    sort_dirs.push_back(OrqSortDirection::kDesc);

    std::vector<SecColumn> sort_payloads;
    sort_payloads.reserve(1 + concat_left_payloads.size()
                          + concat_right_payloads.size());
    sort_payloads.push_back(right_valid);
    sort_payloads.insert(sort_payloads.end(), concat_left_payloads.begin(),
                         concat_left_payloads.end());
    sort_payloads.insert(sort_payloads.end(), concat_right_payloads.begin(),
                         concat_right_payloads.end());

    auto sorted = sec_orq_table_sort(sort_keys, sort_dirs, sort_payloads);

    const std::vector<SecColumn>& sorted_keys = sorted.keys;  // K keys + mark
    const SecColumn& sorted_right_valid = sorted.payloads[0];
    const size_t lp_off = 1;
    const size_t rp_off = lp_off + left_payloads.size();

    // ---- Forward doubling broadcast: copy each valid left row's payload to
    // every later row in the same key group, and mark those rows as matched. ----
    std::vector<int64_t> propagated_mark;
    std::vector<std::vector<int64_t>> propagated_lp(left_payloads.size());
    if (mpc_backend::is_server())
    {
        propagated_mark = sorted_keys[K].shares;  // sorted src_mark
        for (size_t p = 0; p < left_payloads.size(); ++p)
        {
            propagated_lp[p] = sorted.payloads[lp_off + p].shares;
        }
    }

    for (int64_t distance = 1; distance < total; distance <<= 1)
    {
        const int64_t count = total - distance;

        // key_equal[i] = AND_k (sorted_key[k][i] == sorted_key[k][i+distance]).
        // Reuse the batched multi-column equality helper instead of looping one
        // xor-reduce per key column; it concatenates all K columns into a
        // single reduction.
        std::vector<int64_t> key_equal =
            orq_group_equal_at_distance(sorted_keys, K, distance, total);

        std::vector<int64_t> src_mark_vec;
        std::vector<int64_t> dst_mark_vec;
        if (mpc_backend::is_server())
        {
            src_mark_vec.reserve(static_cast<size_t>(count));
            dst_mark_vec.reserve(static_cast<size_t>(count));
            for (int64_t i = 0; i < count; ++i)
            {
                src_mark_vec.push_back(propagated_mark[static_cast<size_t>(i)]);
                dst_mark_vec.push_back(
                    propagated_mark[static_cast<size_t>(i + distance)]);
            }
        }
        auto select = mpc_backend::bool_and(key_equal, src_mark_vec,
                                            kBoolMaskWidth);

        auto one = bool_const_vector(count, 1);
        auto select_for_mark = select;
        auto updated_mark = mpc_backend::bool_mux(select_for_mark, one,
                                                  dst_mark_vec, kBoolMaskWidth);
        if (mpc_backend::is_server())
        {
            for (int64_t i = 0; i < count; ++i)
            {
                propagated_mark[static_cast<size_t>(i + distance)] =
                    updated_mark[static_cast<size_t>(i)];
            }
        }

        for (size_t p = 0; p < left_payloads.size(); ++p)
        {
            std::vector<int64_t> src_val;
            std::vector<int64_t> dst_val;
            if (mpc_backend::is_server())
            {
                src_val.reserve(static_cast<size_t>(count));
                dst_val.reserve(static_cast<size_t>(count));
                for (int64_t i = 0; i < count; ++i)
                {
                    src_val.push_back(propagated_lp[p][static_cast<size_t>(i)]);
                    dst_val.push_back(
                        propagated_lp[p][static_cast<size_t>(i + distance)]);
                }
            }
            auto sel = select;
            std::vector<int64_t> updated;
            if (left_payloads[p].domain == ShareDomain::kBool)
            {
                updated = mpc_backend::bool_mux(sel, src_val, dst_val,
                                                left_payloads[p].bit_width);
            }
            else
            {
                updated = mpc_backend::arith_mux(sel, src_val, dst_val,
                                                 left_payloads[p].bit_width);
            }
            if (mpc_backend::is_server())
            {
                for (int64_t i = 0; i < count; ++i)
                {
                    propagated_lp[p][static_cast<size_t>(i + distance)] =
                        updated[static_cast<size_t>(i)];
                }
            }
        }
    }

    // ---- Output validity. A sorted row is always gated by the right row being
    // valid; the join type only decides how the propagated match mark
    // (whether the row's key group held a valid left PK) participates. This
    // mirrors the validity branches of ORQ's join operator:
    //   inner/semi -> valid right AND matched
    //   anti       -> valid right AND NOT matched
    //   left outer -> valid right (left payload already broadcast; 0 == NULL)
    SecColumn out_valid;
    out_valid.name = "orq_join_validity";
    out_valid.domain = ShareDomain::kBool;
    out_valid.bit_width = kBoolMaskWidth;
    out_valid.row_count = total;
    {
        auto rv = sorted_right_valid.shares;
        switch (join_type)
        {
            case OrqJoinType::kInner:
            case OrqJoinType::kSemi:
                out_valid.shares = mpc_backend::bool_and(rv, propagated_mark,
                                                         kBoolMaskWidth);
                break;
            case OrqJoinType::kAnti:
            {
                // NOT matched = (matched ? 0 : 1); the backend exposes no
                // standalone complement, so select between bool constants.
                auto zeros = bool_const_vector(total, 0);
                auto ones = bool_const_vector(total, 1);
                auto not_matched = mpc_backend::bool_mux(
                    propagated_mark, zeros, ones, kBoolMaskWidth);
                out_valid.shares = mpc_backend::bool_and(rv, not_matched,
                                                         kBoolMaskWidth);
                break;
            }
            case OrqJoinType::kLeftOuter:
                out_valid.shares = std::move(rv);
                break;
        }
    }

    // ---- Assemble output columns: left payloads (now broadcast) ++ keys ++
    // right payloads, then compact to the public bound |R|. ----
    std::vector<SecColumn> out_columns;
    out_columns.reserve(left_payloads.size() + K + right_payloads.size());
    for (size_t p = 0; p < left_payloads.size(); ++p)
    {
        SecColumn c = sorted.payloads[lp_off + p];
        c.name = left_payloads[p].name;
        if (mpc_backend::is_server())
        {
            c.shares = std::move(propagated_lp[p]);
        }
        out_columns.push_back(std::move(c));
    }
    for (size_t k = 0; k < K; ++k)
    {
        SecColumn c = sorted_keys[k];
        c.name = left_keys[k].name;
        out_columns.push_back(std::move(c));
    }
    for (size_t p = 0; p < right_payloads.size(); ++p)
    {
        SecColumn c = sorted.payloads[rp_off + p];
        c.name = right_payloads[p].name;
        out_columns.push_back(std::move(c));
    }

    auto compacted = orq_compact_valid_rows(out_valid, out_columns, n_right);

    OrqJoinResult result;
    result.validity = std::move(compacted.validity);
    result.validity.name = "orq_join_validity";
    result.columns = std::move(compacted.payloads);
    return result;
}

// -----------------------------------------------------------------------
// sec_orq_group_aggregate — sort + oblivious aggregation network
// -----------------------------------------------------------------------

OrqGroupAggregateResult sec_orq_group_aggregate(
    const std::vector<SecColumn>& group_keys,
    const SecColumn& validity,
    const std::vector<OrqAggregationSpec>& aggregations,
    bool input_presorted)
{
    // Empty group keys are allowed: the whole input is one group, giving a
    // scalar reduction (used for aggregates with no GROUP BY).
    const int64_t n = group_keys.empty() ? validity.row_count
                                         : group_keys.front().row_count;
    for (const auto& key : group_keys)
    {
        PRIVDEX_REQUIRE("sec_orq_group_aggregate",
                         key.domain == ShareDomain::kBool,
                         "group keys must be bool-domain");
        PRIVDEX_REQUIRE("sec_orq_group_aggregate", key.row_count == n,
                         "group keys must share row_count");
    }
    const bool has_validity = validity.row_count != 0;
    if (has_validity)
    {
        PRIVDEX_REQUIRE("sec_orq_group_aggregate",
                         validity.domain == ShareDomain::kBool
                         && validity.bit_width == kBoolMaskWidth,
                         "validity must be a 1-bit bool mask");
        PRIVDEX_REQUIRE("sec_orq_group_aggregate", validity.row_count == n,
                         "validity row_count mismatch");
    }
    // An index scan or a bucket join can have no row; the aggregate then has none.
    auto has_no_row = [](const OrqAggregationSpec& spec)
    {
        return spec.kind != OrqAggregateKind::kCount && spec.input.row_count == 0;
    };
    if (group_keys.empty() && !has_validity && !aggregations.empty()
        && std::all_of(aggregations.begin(), aggregations.end(), has_no_row))
    {
        OrqGroupAggregateResult result;
        result.validity = validity;
        for (const auto& spec : aggregations)
        {
            result.aggregates.push_back(spec.input);
            result.aggregates.back().name = spec.output_name;
        }
        return result;
    }
    // The sort needs at least one key; a scalar reduction over an unfiltered
    // input (no keys, no validity) has no oblivious work to do here.
    PRIVDEX_REQUIRE("sec_orq_group_aggregate",
                     !group_keys.empty() || has_validity,
                     "scalar group aggregate requires a validity mask");
    PRIVDEX_REQUIRE("sec_orq_group_aggregate",
                     !input_presorted || (!group_keys.empty() && !has_validity),
                     "presorted input requires keys and no validity mask");

    if (input_presorted)
    {
        // Rows already arrive key-sorted (planner-verified public order) and
        // carry no validity mask, so the sec_orq_aggnet_sorted contract is
        // met without the oblivious sort.
        std::vector<OrqAggregationSpec> specs = aggregations;
        SecColumn no_validity;
        no_validity.domain = ShareDomain::kBool;
        no_validity.bit_width = kBoolMaskWidth;
        no_validity.row_count = 0;
        auto agg = sec_orq_aggnet_sorted(group_keys, no_validity, specs);
        OrqGroupAggregateResult result;
        result.validity = std::move(agg.validity);
        result.validity.name = "orq_group_validity";
        result.group_keys = group_keys;
        result.aggregates = std::move(agg.outputs);
        return result;
    }

    // Sort by (group keys ASC, validity DESC). Valid rows for a key precede
    // invalid ones, matching the sec_orq_aggnet_sorted contract.
    std::vector<SecColumn> sort_keys = group_keys;
    std::vector<OrqSortDirection> dirs(group_keys.size(), OrqSortDirection::kAsc);
    if (has_validity)
    {
        sort_keys.push_back(validity);
        dirs.push_back(OrqSortDirection::kDesc);
    }

    // Carry SUM/MIN/MAX measures through the sort as payloads (COUNT needs none).
    std::vector<SecColumn> payloads;
    std::vector<int> spec_payload_idx(aggregations.size(), -1);
    for (size_t i = 0; i < aggregations.size(); ++i)
    {
        if (aggregations[i].kind != OrqAggregateKind::kCount)
        {
            PRIVDEX_REQUIRE("sec_orq_group_aggregate",
                             aggregations[i].input.row_count == n,
                             "aggregate input row_count mismatch");
            spec_payload_idx[i] = static_cast<int>(payloads.size());
            payloads.push_back(aggregations[i].input);
        }
    }

    auto sorted = sec_orq_table_sort(sort_keys, dirs, payloads);

    std::vector<SecColumn> sorted_group_keys(
        sorted.keys.begin(), sorted.keys.begin() + group_keys.size());
    SecColumn sorted_validity;
    sorted_validity.domain = ShareDomain::kBool;
    sorted_validity.bit_width = kBoolMaskWidth;
    sorted_validity.row_count = 0;
    if (has_validity)
    {
        sorted_validity = sorted.keys[group_keys.size()];
    }

    std::vector<OrqAggregationSpec> sorted_specs;
    sorted_specs.reserve(aggregations.size());
    for (size_t i = 0; i < aggregations.size(); ++i)
    {
        OrqAggregationSpec s;
        s.kind = aggregations[i].kind;
        s.output_name = aggregations[i].output_name;
        if (spec_payload_idx[i] >= 0)
        {
            s.input = sorted.payloads[static_cast<size_t>(spec_payload_idx[i])];
        }
        sorted_specs.push_back(std::move(s));
    }

    auto agg = sec_orq_aggnet_sorted(sorted_group_keys, sorted_validity,
                                     sorted_specs);

    OrqGroupAggregateResult result;
    result.validity = std::move(agg.validity);
    result.validity.name = "orq_group_validity";
    result.group_keys = std::move(sorted_group_keys);
    result.aggregates = std::move(agg.outputs);
    return result;
}

// -----------------------------------------------------------------------
// sec_orq_count_distinct — ORQ Q16 recipe (distinct then group COUNT)
// -----------------------------------------------------------------------

OrqGroupAggregateResult sec_orq_count_distinct(
    const std::vector<SecColumn>& group_keys,
    const SecColumn& distinct_col,
    const SecColumn& validity,
    const std::string& output_name)
{
    const int64_t n = distinct_col.row_count;
    PRIVDEX_REQUIRE("sec_orq_count_distinct",
                     distinct_col.domain == ShareDomain::kBool,
                     "distinct column must be bool-domain");
    for (const auto& key : group_keys)
    {
        PRIVDEX_REQUIRE("sec_orq_count_distinct",
                         key.domain == ShareDomain::kBool,
                         "group keys must be bool-domain");
        PRIVDEX_REQUIRE("sec_orq_count_distinct", key.row_count == n,
                         "group keys must share row_count");
    }
    const bool has_validity = validity.row_count != 0;
    if (has_validity)
    {
        PRIVDEX_REQUIRE("sec_orq_count_distinct",
                         validity.domain == ShareDomain::kBool
                         && validity.bit_width == kBoolMaskWidth,
                         "validity must be a 1-bit bool mask");
        PRIVDEX_REQUIRE("sec_orq_count_distinct", validity.row_count == n,
                         "validity row_count mismatch");
    }

    // An index scan or a bucket join can have no row; the count is then one 0.
    if (group_keys.empty() && n == 0)
    {
        OrqGroupAggregateResult result;
        result.validity.name = "orq_count_distinct_validity";
        result.validity.domain = ShareDomain::kBool;
        result.validity.bit_width = kBoolMaskWidth;
        result.validity.row_count = 1;
        SecColumn count;
        count.name = output_name;
        count.domain = ShareDomain::kArith;
        count.bit_width = kArithCountWidth;
        count.row_count = 1;
        if (mpc_backend::is_server())
        {
            result.validity.shares.assign(1, bool_const_share(1));
            count.shares.assign(1, 0);
        }
        result.aggregates.push_back(std::move(count));
        return result;
    }

    // Sort by (group keys ASC, validity DESC, distinct_col ASC) so the valid
    // rows of a group come first and equal values among them are contiguous.
    // Invalid rows between them would split the group in the aggregation below.
    std::vector<SecColumn> sort_keys = group_keys;
    std::vector<OrqSortDirection> dirs(group_keys.size(),
                                       OrqSortDirection::kAsc);
    if (has_validity)
    {
        sort_keys.push_back(validity);
        dirs.push_back(OrqSortDirection::kDesc);
    }
    sort_keys.push_back(distinct_col);
    dirs.push_back(OrqSortDirection::kAsc);

    auto sorted = sec_orq_table_sort(sort_keys, dirs, {});

    std::vector<SecColumn> sorted_group_keys(
        sorted.keys.begin(), sorted.keys.begin() + group_keys.size());
    const SecColumn& sorted_distinct = sorted.keys.back();

    // distinct over (group keys ++ distinct_col): first row of each combo.
    std::vector<SecColumn> distinct_keys = sorted_group_keys;
    distinct_keys.push_back(sorted_distinct);
    SecColumn distinct_mask = sec_orq_distinct_sorted(distinct_keys);

    SecColumn sorted_validity;
    sorted_validity.domain = ShareDomain::kBool;
    sorted_validity.bit_width = kBoolMaskWidth;
    sorted_validity.row_count = 0;
    SecColumn effective = distinct_mask;
    if (has_validity)
    {
        sorted_validity = sorted.keys[group_keys.size()];
        effective = sec_mask_and(distinct_mask, sorted_validity);
    }

    // COUNT(DISTINCT) = SUM over the distinct-mask. Using SUM (not COUNT) keeps
    // the group-end output row gated by the actual row validity rather than by
    // the distinct-mask, so a group whose last row is a duplicate value still
    // yields one valid result row.
    OrqAggregationSpec sum_spec;
    sum_spec.kind = OrqAggregateKind::kSum;
    sum_spec.input = effective;
    sum_spec.output_name = output_name;

    // For the scalar reduction (no group keys) the whole table is one group, so
    // the aggnet must NOT use validity to break groups: `effective` already has
    // validity folded in, and letting interspersed invalid rows create breaks
    // would emit a spurious group-end (and output row) per distinct value. Pass
    // an all-ones mask instead of empty so the aggnet still infers the row count
    // but sees no invalid transitions (one group-end at the last row). The
    // grouped case keeps the real row validity so each group's end row is gated.
    SecColumn scalar_all_valid;
    if (group_keys.empty() && has_validity)
    {
        scalar_all_valid.name = "orq_count_distinct_scalar_valid";
        scalar_all_valid.domain = ShareDomain::kBool;
        scalar_all_valid.bit_width = kBoolMaskWidth;
        scalar_all_valid.row_count = n;
        if (mpc_backend::is_server())
        {
            scalar_all_valid.shares.assign(static_cast<size_t>(n),
                                           bool_const_share(1));
        }
    }
    const SecColumn& agg_validity =
        (group_keys.empty() && has_validity) ? scalar_all_valid
                                             : sorted_validity;

    auto agg = sec_orq_aggnet_sorted(sorted_group_keys, agg_validity,
                                     {sum_spec});

    OrqGroupAggregateResult result;
    result.validity = std::move(agg.validity);
    result.validity.name = "orq_count_distinct_validity";
    result.group_keys = std::move(sorted_group_keys);
    result.aggregates = std::move(agg.outputs);
    return result;
}

// -----------------------------------------------------------------------
// sec_arith_add
// -----------------------------------------------------------------------

SecColumn sec_arith_add(const SecColumn& a, const SecColumn& b)
{
    SecColumn aa, bb;
    prepare_arith_pair(a, b, aa, bb);

    SecColumn result;
    result.name = "arith_add";
    result.domain = ShareDomain::kArith;
    result.bit_width = kArithCountWidth;
    result.row_count = aa.row_count;
    result.shares = mpc_backend::arith_add(aa.shares, bb.shares,
                                           kArithCountWidth);
    return result;
}

// -----------------------------------------------------------------------
// sec_arith_sub — local operation on additive shares
// -----------------------------------------------------------------------

SecColumn sec_arith_sub(const SecColumn& a, const SecColumn& b)
{
    SecColumn aa, bb;
    prepare_arith_pair(a, b, aa, bb);

    SecColumn result;
    result.name = "arith_sub";
    result.domain = ShareDomain::kArith;
    result.bit_width = kArithCountWidth;
    result.row_count = aa.row_count;

    // Additive secret sharing is closed under subtraction: each server
    // computes z_i = a_i - b_i locally.
    if (mpc_backend::is_server())
    {
        const auto n = static_cast<size_t>(aa.row_count);
        result.shares.resize(n);
        for (size_t i = 0; i < n; ++i)
        {
            result.shares[i] = static_cast<int64_t>(
                static_cast<uint64_t>(aa.shares[i])
                - static_cast<uint64_t>(bb.shares[i]));
        }
    }
    return result;
}

// -----------------------------------------------------------------------
// sec_arith_mul
// -----------------------------------------------------------------------

SecColumn sec_arith_mul(const SecColumn& a, const SecColumn& b)
{
    SecColumn aa, bb;
    prepare_arith_pair(a, b, aa, bb);

    SecColumn result;
    result.name = "arith_mul";
    result.domain = ShareDomain::kArith;
    result.bit_width = kArithCountWidth;
    result.row_count = aa.row_count;
    result.shares = mpc_backend::arith_multiply(aa.shares, bb.shares,
                                                kArithCountWidth);
    return result;
}

SecColumn sec_arith_equal(const SecColumn& a, const SecColumn& b)
{
    SecColumn aa, bb;
    prepare_arith_pair(a, b, aa, bb);

    // Convert both operands to the bool domain, as sec_arith_less does, and compare
    // them with bool_equal_xor_reduce (local XOR/NOT plus a log-depth packed-AND
    // reduction). Equality is bit-pattern identity, so no sign-bit flip is needed.
    auto a_bool = mpc_backend::arith_to_bool(aa.shares, kArithCountWidth);
    auto b_bool = mpc_backend::arith_to_bool(bb.shares, kArithCountWidth);
    auto eq_bool =
        mpc_backend::bool_equal_xor_reduce(a_bool, b_bool, kArithCountWidth);

    SecColumn result;
    result.name = "arith_equal";
    result.domain = ShareDomain::kArith;
    result.bit_width = kArithCountWidth;
    result.row_count = aa.row_count;
    // Back to arithmetic 0/1 so the predicate composes with the other
    // arithmetic expression operators and SUM.
    result.shares = mpc_backend::bool_to_arith(eq_bool, kArithCountWidth);
    return result;
}

SecColumn sec_arith_less(const SecColumn& a, const SecColumn& b)
{
    SecColumn aa, bb;
    prepare_arith_pair(a, b, aa, bb);

    auto a_bool = mpc_backend::arith_to_bool(aa.shares, kArithCountWidth);
    auto b_bool = mpc_backend::arith_to_bool(bb.shares, kArithCountWidth);

    // The backend's bool_less is an unsigned magnitude comparison. Map the
    // signed (two's-complement) order onto it by flipping the sign bit of both
    // operands (XOR 2^63), which is order-preserving for signed values. On XOR
    // shares this bit flip is local to one party.
    if (mpc_backend::is_server() && mpc_backend::rank() == 1)
    {
        const uint64_t sign_bit = uint64_t{1} << 63;
        for (auto& v : a_bool)
        {
            v = static_cast<int64_t>(static_cast<uint64_t>(v) ^ sign_bit);
        }
        for (auto& v : b_bool)
        {
            v = static_cast<int64_t>(static_cast<uint64_t>(v) ^ sign_bit);
        }
    }
    auto lt_bool = mpc_backend::bool_less(a_bool, b_bool, kArithCountWidth);

    SecColumn result;
    result.name = "arith_less";
    result.domain = ShareDomain::kArith;
    result.bit_width = kArithCountWidth;
    result.row_count = aa.row_count;
    result.shares = mpc_backend::bool_to_arith(lt_bool, kArithCountWidth);
    return result;
}

SecColumn sec_arith_to_bool_mask(const SecColumn& arith01)
{
    SecColumn mask;
    mask.name = arith01.name + "_mask";
    mask.domain = ShareDomain::kBool;
    mask.bit_width = kBoolMaskWidth;
    mask.row_count = arith01.row_count;
    // Full arith->bool conversion, then keep bit 0 (local on XOR shares). The
    // value is 0/1 so bit 0 is the whole answer.
    auto shares = arith01.shares;
    auto full = mpc_backend::arith_to_bool(shares, kArithCountWidth);
    if (mpc_backend::is_server())
    {
        for (auto& v : full) v &= 1;
    }
    mask.shares = std::move(full);
    return mask;
}

SecColumn sec_broadcast_scalar(const SecColumn& scalar, const SecColumn& reference)
{
    // Replicate the single secret share to every output row. This is local:
    // additive/XOR shares of one value, copied, still reconstruct to that same
    // value on each row, so no protocol interaction is needed.
    const int64_t n = reference.row_count;
    SecColumn out;
    out.name = scalar.name + "_bcast";
    out.domain = scalar.domain;
    out.bit_width = scalar.bit_width;
    out.row_count = n;
    if (mpc_backend::is_server())
    {
        PRIVDEX_REQUIRE("sec_broadcast_scalar", !scalar.shares.empty(),
                         "scalar operand has no share to broadcast");
        out.shares.assign(static_cast<size_t>(n), scalar.shares[0]);
    }
    return out;
}

SecColumn sec_arith_div_const(const SecColumn& a, int64_t c)
{
    PRIVDEX_REQUIRE("sec_arith_div_const", c > 0,
                     "divisor must be a positive constant");

    // sec_arith_div needs a non-negative dividend. For every integer k,
    // floor(x / d) = floor((x + k * d) / d) - k, so the public multiple k * d,
    // chosen as large as the largest supported |x|, removes the sign without
    // changing the direction of rounding. Every divisor above that largest |x|
    // gives the same quotients (0 or -1); capping d there keeps x + k * d below
    // the 2^62 that sec_arith_div accepts.
    constexpr int64_t kMaxDividend = int64_t{1} << 60;
    const int64_t d = std::min(c, kMaxDividend + 1);
    const int64_t k = (kMaxDividend + d - 1) / d;

    const auto literal = [](int64_t value)
    {
        SecColumn marker;  // row_count 0: expanded to the other operand's rows
        marker.name = "div_const_literal";
        marker.domain = ShareDomain::kArith;
        marker.bit_width = kArithCountWidth;
        marker.row_count = 0;
        marker.shares = {value};
        return marker;
    };
    const SecColumn shifted = sec_arith_add(a, literal(k * d));
    SecColumn result = sec_arith_sub(sec_arith_div(shifted, literal(d)), literal(k));
    result.name = "arith_div_const";
    return result;
}

// -----------------------------------------------------------------------
// sec_arith_div — oblivious floor(a / b) with a secret divisor
// -----------------------------------------------------------------------

SecColumn sec_arith_div(const SecColumn& a, const SecColumn& b)
{
    SecColumn aa, bb;
    prepare_arith_pair(a, b, aa, bb);
    const int64_t n = aa.row_count;

    // Dividend/quotient bit count (kW) and remainder register width (kRw). The
    // remainder is kept normalized (< divisor < 2^kW), so (R << 1) needs one
    // extra bit and never reaches the sign bit; this is what lets a single
    // 64-bit word stand in for ORQ's double-width divider.
    constexpr int kW = kAvgMaxBit;
    constexpr int kRw = kAvgMaxBit + 1;
    const uint64_t reg_mask = (uint64_t{1} << kRw) - 1u;
    const bool is_party1 =
        mpc_backend::is_server() && (mpc_backend::rank() == 1);

    // XOR-shared operands. div_bool is masked to the register width once so the
    // borrow logic never sees stale high bits from the A2B conversion.
    auto num_bool = mpc_backend::arith_to_bool(aa.shares, kArithCountWidth);
    auto div_bool = mpc_backend::arith_to_bool(bb.shares, kArithCountWidth);

    std::vector<int64_t> rem;   // remainder register (XOR shares)
    std::vector<int64_t> quot;  // quotient register (XOR shares)
    if (mpc_backend::is_server())
    {
        rem.assign(static_cast<size_t>(n), 0);
        quot.assign(static_cast<size_t>(n), 0);
        for (auto& d : div_bool)
        {
            d = static_cast<int64_t>(static_cast<uint64_t>(d) & reg_mask);
        }
    }

    for (int i = kW - 1; i >= 0; --i)
    {
        std::vector<int64_t> xor_rd;   // R ^ D (per-bit difference sans borrow)
        std::vector<int64_t> not_rem;  // ~R over the register width
        if (mpc_backend::is_server())
        {
            const size_t cnt = rem.size();
            xor_rd.resize(cnt);
            not_rem.resize(cnt);
            for (size_t e = 0; e < cnt; ++e)
            {
                // R = (R << 1) | bit_i(N). Bit 0 of (R << 1) is 0 and the
                // shifted-in dividend bit only occupies bit 0, so the OR is a
                // local XOR.
                const uint64_t ni =
                    (static_cast<uint64_t>(num_bool[e]) >> i) & 1u;
                const uint64_t r =
                    ((static_cast<uint64_t>(rem[e]) << 1) ^ ni) & reg_mask;
                rem[e] = static_cast<int64_t>(r);

                const uint64_t d = static_cast<uint64_t>(div_bool[e]);
                xor_rd[e] = static_cast<int64_t>(r ^ d);
                // NOT over XOR shares flips the public mask on exactly one party.
                not_rem[e] = static_cast<int64_t>(is_party1 ? (r ^ reg_mask) : r);
            }
        }

        // Borrow-generate G = (~R) & D for every bit lane at once; bit `bit` of
        // G feeds the corresponding borrow step. (Copy the divisor because the
        // backend takes its inputs by non-const reference.)
        std::vector<int64_t> div_copy = div_bool;
        auto gen = mpc_backend::bool_and(not_rem, div_copy, kRw);

        // Ripple the borrow across the register. For each bit:
        //   diff_i   = R_i ^ D_i ^ borrow
        //   borrow'  = G_i ^ (P_i & borrow),   P_i = ~(R_i ^ D_i)
        // G_i and (P_i & borrow) are mutually exclusive, so ^ acts as |.
        std::vector<int64_t> borrow;
        std::vector<int64_t> diff;
        if (mpc_backend::is_server())
        {
            borrow.assign(rem.size(), 0);
            diff.assign(rem.size(), 0);
        }
        for (int bit = 0; bit < kRw; ++bit)
        {
            std::vector<int64_t> prop;  // propagate bit P_i
            std::vector<int64_t> bin;   // borrow-in bit
            if (mpc_backend::is_server())
            {
                const size_t cnt = diff.size();
                prop.resize(cnt);
                bin.resize(cnt);
                for (size_t e = 0; e < cnt; ++e)
                {
                    const uint64_t x =
                        (static_cast<uint64_t>(xor_rd[e]) >> bit) & 1u;
                    const uint64_t b_in = static_cast<uint64_t>(borrow[e]) & 1u;
                    diff[e] |= static_cast<int64_t>((x ^ b_in) << bit);
                    // P_i = NOT(x): flip the single bit on one party.
                    prop[e] = static_cast<int64_t>(x ^ (is_party1 ? 1u : 0u));
                    bin[e] = static_cast<int64_t>(b_in);
                }
            }
            auto pb = mpc_backend::bool_and(prop, bin, kBoolMaskWidth);
            if (mpc_backend::is_server())
            {
                for (size_t e = 0; e < borrow.size(); ++e)
                {
                    const uint64_t g =
                        (static_cast<uint64_t>(gen[e]) >> bit) & 1u;
                    borrow[e] = static_cast<int64_t>(
                        g ^ (static_cast<uint64_t>(pb[e]) & 1u));
                }
            }
        }

        // ge = (R >= D) = NOT(final borrow). Quotient bit i := ge; the new
        // remainder is ge ? (R - D) : R.
        std::vector<int64_t> ge;
        if (mpc_backend::is_server())
        {
            ge.resize(borrow.size());
            for (size_t e = 0; e < borrow.size(); ++e)
            {
                ge[e] = static_cast<int64_t>(
                    (static_cast<uint64_t>(borrow[e]) & 1u)
                    ^ (is_party1 ? 1u : 0u));
            }
        }
        auto new_rem = mpc_backend::bool_mux(ge, diff, rem, kRw);
        if (mpc_backend::is_server())
        {
            rem = std::move(new_rem);
            for (size_t e = 0; e < quot.size(); ++e)
            {
                quot[e] |= static_cast<int64_t>(
                    (static_cast<uint64_t>(ge[e]) & 1u) << i);
            }
        }
    }

    SecColumn result;
    result.name = "arith_div";
    result.domain = ShareDomain::kArith;
    result.bit_width = kArithCountWidth;
    result.row_count = n;
    result.shares = mpc_backend::bool_to_arith(quot, kArithCountWidth);
    return result;
}

// -----------------------------------------------------------------------
// sec_mask_or — De Morgan: OR(a, b) = NOT(AND(NOT(a), NOT(b)))
// -----------------------------------------------------------------------

SecColumn sec_mask_or(const SecColumn& a, const SecColumn& b)
{
    // Checked here (in addition to inside sec_bool_not / sec_mask_and) so a
    // malformed call fails with a clear entry-point location rather than
    // deep inside the De Morgan expansion.
    PRIVDEX_REQUIRE("sec_mask_or", a.domain == ShareDomain::kBool,
                     "lhs must be bool-domain");
    PRIVDEX_REQUIRE("sec_mask_or", b.domain == ShareDomain::kBool,
                     "rhs must be bool-domain");
    PRIVDEX_REQUIRE("sec_mask_or", a.bit_width == kBoolMaskWidth,
                     "lhs must have bit_width == 1");
    PRIVDEX_REQUIRE("sec_mask_or", b.bit_width == kBoolMaskWidth,
                     "rhs must have bit_width == 1");
    PRIVDEX_REQUIRE("sec_mask_or", a.row_count == b.row_count,
                     "row_count mismatch");

    SecColumn not_a = sec_bool_not(a);
    SecColumn not_b = sec_bool_not(b);
    SecColumn and_result = sec_mask_and(not_a, not_b);
    SecColumn result = sec_bool_not(and_result);
    result.name = "or_mask";
    return result;
}

int64_t sec_reveal_non_zero(const SecColumn& val)
{
    return sec_reveal_scalar(scalar_non_zero_mask(val));
}

// -----------------------------------------------------------------------
// sec_index_gather — server-local payload read + oblivious permutation
// -----------------------------------------------------------------------

std::vector<SecColumn> sec_index_gather(
    const std::string& auxiliary_name,
    const std::vector<std::pair<int64_t, int64_t>>& windows,
    const std::string& base_table,
    const std::vector<std::string>& columns)
{
    std::vector<SecColumn> outputs;

    const auto& cat = Catalog::instance();
    const auto* aux = cat.find_auxiliary(auxiliary_name);
    if (!aux)
    {
        std::cerr << "[operator] sec_index_gather: unknown auxiliary '"
                  << auxiliary_name << "'\n";
        return outputs;
    }
    const auto* base = cat.find_table(base_table);
    if (!base)
    {
        std::cerr << "[operator] sec_index_gather: unknown base table '"
                  << base_table << "'\n";
        return outputs;
    }

    int64_t total_size = 0;
    for (const auto& [off, sz] : windows)
    {
        if (off < 0 || sz < 0)
        {
            std::cerr << "[operator] sec_index_gather: negative window\n";
            return outputs;
        }
        total_size += sz;
    }
    const int64_t L = total_size;

    auto find_column_index = [](const auto& metas,
                                const std::string& name) -> int
    {
        for (size_t i = 0; i < metas.size(); ++i)
        {
            if (metas[i].name == name)
            {
                return static_cast<int>(i);
            }
        }
        return -1;
    };

    bool aux_covers_columns = !columns.empty();
    for (const auto& col_name : columns)
    {
        if (find_column_index(aux->columns, col_name) < 0)
        {
            aux_covers_columns = false;
            break;
        }
    }

    if (aux_covers_columns)
    {
        outputs.reserve(columns.size());
        for (const auto& col_name : columns)
        {
            const int col_idx = find_column_index(aux->columns, col_name);
            const auto& meta = aux->columns[static_cast<size_t>(col_idx)];
            SecColumn out;
            out.name = col_name + "_gathered";
            out.row_count = L;
            out.domain = meta.domain;
            out.bit_width = meta.bit_width;

            if (mpc_backend::is_server())
            {
                const auto& src = aux->shares[static_cast<size_t>(col_idx)];
                out.shares.reserve(static_cast<size_t>(L));
                for (const auto& [off, sz] : windows)
                {
                    if (off + sz > static_cast<int64_t>(src.size()))
                    {
                        std::cerr << "[operator] sec_index_gather: window ("
                                  << off << "," << sz
                                  << ") exceeds auxiliary column '" << col_name
                                  << "' of size " << src.size() << "\n";
                        return std::vector<SecColumn>{};
                    }
                    for (int64_t i = 0; i < sz; ++i)
                    {
                        out.shares.push_back(src[static_cast<size_t>(off + i)]);
                    }
                }
            }
            outputs.push_back(std::move(out));
        }
        return outputs;
    }

    // Locate the auxiliary's row_id column.
    int row_id_idx = -1;
    for (size_t i = 0; i < aux->columns.size(); ++i)
    {
        if (aux->columns[i].name == "row_id")
        {
            row_id_idx = static_cast<int>(i);
            break;
        }
    }
    if (row_id_idx < 0)
    {
        std::cerr << "[operator] sec_index_gather: auxiliary '"
                  << auxiliary_name << "' has no row_id column\n";
        return outputs;
    }
    const auto& row_id_meta = aux->columns[static_cast<size_t>(row_id_idx)];
    const int row_id_bw = row_id_meta.bit_width;

    // Step 1: server-local read of payload windows into a single row_id buffer.
    std::vector<int64_t> row_id_shares;
    if (mpc_backend::is_server())
    {
        const auto& payload = aux->shares[static_cast<size_t>(row_id_idx)];
        row_id_shares.reserve(static_cast<size_t>(L));
        for (const auto& [off, sz] : windows)
        {
            if (off + sz > static_cast<int64_t>(payload.size()))
            {
                std::cerr << "[operator] sec_index_gather: window ("
                          << off << "," << sz << ") exceeds payload of size "
                          << payload.size() << "\n";
                return std::vector<SecColumn>{};
            }
            for (int64_t i = 0; i < sz; ++i)
            {
                row_id_shares.push_back(
                    payload[static_cast<size_t>(off + i)]);
            }
        }
    }

    const int64_t N_base = base->row_count;

    // Resolve base column indices and prepare arith-domain copies.
    // Pre-converting once avoids redoing bool_to_arith on every k iteration.
    // bool_to_arith is a collective (every rank advances the MPC tag
    // counter even when its result is unused on the gateway), so the call
    // is unconditional.
    struct BaseCol
    {
        int idx = -1;
        ShareDomain orig_domain = ShareDomain::kBool;
        int orig_bit_width = 32;
        std::vector<int64_t> arith_shares; // length N_base on server, empty on client
    };
    std::vector<BaseCol> base_cols;
    base_cols.reserve(columns.size());
    for (const auto& col_name : columns)
    {
        BaseCol bc;
        for (size_t i = 0; i < base->columns.size(); ++i)
        {
            if (base->columns[i].name == col_name)
            {
                bc.idx = static_cast<int>(i);
                break;
            }
        }
        if (bc.idx < 0)
        {
            std::cerr << "[operator] sec_index_gather: unknown column '"
                      << col_name << "' in '" << base_table << "'\n";
            return std::vector<SecColumn>{};
        }
        const auto& meta = base->columns[static_cast<size_t>(bc.idx)];
        bc.orig_domain = meta.domain;
        bc.orig_bit_width = meta.bit_width;

        std::vector<int64_t> tmp;
        if (mpc_backend::is_server())
        {
            tmp = base->shares[static_cast<size_t>(bc.idx)];
        }
        if (meta.domain == ShareDomain::kArith)
        {
            // No conversion needed; arith shares move straight through.
            bc.arith_shares = std::move(tmp);
        }
        else
        {
            bc.arith_shares =
                mpc_backend::bool_to_arith(tmp, kArithCountWidth);
        }
        base_cols.push_back(std::move(bc));
    }

    // Initialize per-column arith accumulators (length L on server).
    std::vector<std::vector<int64_t>> accumulators(base_cols.size());
    if (mpc_backend::is_server())
    {
        for (auto& acc : accumulators)
        {
            acc.assign(static_cast<size_t>(L), 0);
        }
    }

    // Step 2: oblivious permutation. For each base index k, compute the
    // bit-mask `eq[j] = (row_id[j] == k)` once and reuse it across all
    // requested columns; then accumulate `eq[j] * base_col[k]` into each
    // column's output. Reuse keeps the per-k MPC cost (one bool_share +
    // one bool_equal_xor_reduce + one bool_to_arith) independent of
    // `columns.size()`.
    for (int64_t k = 0; k < N_base; ++k)
    {
        std::vector<int64_t> k_origins;
        if (mpc_backend::is_client())
        {
            k_origins.assign(static_cast<size_t>(L), k);
        }
        auto k_shares = mpc_backend::bool_share(k_origins, row_id_bw);

        auto rid_copy = row_id_shares;
        auto eq_bits = mpc_backend::bool_equal_xor_reduce(
            rid_copy, k_shares, row_id_bw);
        auto eq_arith =
            mpc_backend::bool_to_arith(eq_bits, kArithCountWidth);

        for (size_t c = 0; c < base_cols.size(); ++c)
        {
            // Server-only broadcast: each server replicates its share of
            // base[k] to L copies. Two such replications, summed across
            // servers, still reconstruct to (base[k], base[k], ...) — that
            // is the property of additive sharing under broadcast.
            std::vector<int64_t> bk_broadcast;
            if (mpc_backend::is_server())
            {
                bk_broadcast.assign(
                    static_cast<size_t>(L),
                    base_cols[c].arith_shares[static_cast<size_t>(k)]);
            }
            // arith_multiply mutates its eq input by reference; pass a copy
            // so each column reuses the same eq_arith vector.
            auto eq_copy = eq_arith;
            auto weighted = mpc_backend::arith_multiply(
                eq_copy, bk_broadcast, kArithCountWidth);

            // arith_add is collective (advances tag on every rank). Calling
            // it on the gateway with empty shares is a no-op apart from the
            // tag advance, which keeps server and gateway in lockstep.
            accumulators[c] = mpc_backend::arith_add(
                accumulators[c], weighted, kArithCountWidth);
        }
    }

    // Step 3: package outputs, converting back to bool domain when the
    // base column was bool-domain so consumers (e.g. sec_filter_eq) can
    // run unchanged on the gathered SecColumns.
    outputs.reserve(base_cols.size());
    for (size_t c = 0; c < base_cols.size(); ++c)
    {
        SecColumn out;
        out.name = columns[c] + "_gathered";
        out.row_count = L;
        if (base_cols[c].orig_domain == ShareDomain::kArith)
        {
            out.domain = ShareDomain::kArith;
            out.bit_width = base_cols[c].orig_bit_width;
            if (mpc_backend::is_server())
            {
                out.shares = std::move(accumulators[c]);
            }
        }
        else
        {
            out.domain = ShareDomain::kBool;
            out.bit_width = base_cols[c].orig_bit_width;
            auto bits = mpc_backend::arith_to_bool(
                accumulators[c], base_cols[c].orig_bit_width);
            if (mpc_backend::is_server())
            {
                out.shares = std::move(bits);
            }
        }
        outputs.push_back(std::move(out));
    }

    return outputs;
}

int64_t sec_avg_finalize(const SecColumn& sum, const SecColumn& count)
{
    // Binary search for floor(sum/count), bit by bit. Two values are opened to the
    // gateway, the row count and the quotient; the servers see only shares.
    SecColumn secret_sum = ensure_scalar_arith(sum);
    SecColumn secret_count = ensure_scalar_arith(count);
    SecColumn sum_bits = scalar_bool_bits(secret_sum);
    int64_t public_count = sec_reveal_scalar(secret_count);

    bool count_is_zero = true;
    int64_t quotient = 0;
    if (mpc_backend::is_client())
    {
        count_is_zero = (public_count == 0);
    }

    for (int bit = kAvgMaxBit; bit >= 0; --bit)
    {
        int64_t product_literal = 0;
        bool overflow = false;
        if (mpc_backend::is_client() && !count_is_zero)
        {
            // Only the overflow flag gates `can_take` below, so we do not
            // need to encode overflow into `product_literal` as a sentinel.
            // Product == INT64_MAX is a legitimate value (e.g. sum = INT64_MAX,
            // count = 1) and must be passed through; only strict overflow of
            // the int64 range disqualifies the bit. bit <= kAvgMaxBit = 62,
            // so the shift itself cannot overflow.
            int64_t candidate = 0;
            overflow = __builtin_add_overflow(quotient, int64_t{1} << bit,
                                              &candidate)
                || __builtin_mul_overflow(candidate, public_count,
                                          &product_literal);
            if (overflow)
            {
                product_literal = 0;  // unused when overflow is set
            }
        }

        SecColumn too_large = sec_filter_less(sum_bits, product_literal);
        SecColumn can_take_mask = sec_bool_not(too_large);
        int64_t can_take = sec_reveal_non_zero(can_take_mask);
        if (mpc_backend::is_client() && !count_is_zero && !overflow && can_take != 0)
        {
            quotient += static_cast<int64_t>(uint64_t{1} << bit);
        }
    }

    return mpc_backend::is_client() ? quotient : 0;
}

// -----------------------------------------------------------------------
// sec_concat_bool
// -----------------------------------------------------------------------

SecColumn sec_concat_bool(const std::vector<SecColumn>& parts)
{
    SecColumn result;
    result.name = "concat_bool";
    result.domain = ShareDomain::kBool;
    // 1-bit is the canonical width for an empty match-vector concat
    // (zero buckets touched by an index probe). When `parts` is non-empty
    // the actual width is taken from the first input below.
    result.bit_width = kBoolMaskWidth;
    result.row_count = 0;

    if (parts.empty())
    {
        return result;
    }

    const int width = parts.front().bit_width;
    int64_t total = 0;
    for (const auto& p : parts)
    {
        PRIVDEX_REQUIRE("sec_concat_bool",
                         p.domain == ShareDomain::kBool,
                         "every part must be bool-domain");
        PRIVDEX_REQUIRE("sec_concat_bool",
                         p.bit_width == width,
                         "every part must share bit_width");
        PRIVDEX_REQUIRE("sec_concat_bool",
                         p.row_count >= 0,
                         "row_count cannot be negative");
        if (mpc_backend::is_server())
        {
            PRIVDEX_REQUIRE("sec_concat_bool",
                             p.shares.size()
                                 == static_cast<size_t>(p.row_count),
                             "part shares.size() must equal row_count");
        }
        total += p.row_count;
    }

    result.bit_width = width;
    result.row_count = total;
    if (mpc_backend::is_server())
    {
        result.shares.reserve(static_cast<size_t>(total));
        for (const auto& p : parts)
        {
            result.shares.insert(result.shares.end(),
                                 p.shares.begin(), p.shares.end());
        }
    }
    return result;
}

} // namespace privdex
