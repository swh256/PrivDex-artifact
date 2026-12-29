#pragma once

/// MPC Backend Adapter.
///
/// This header is the sole public interface to the underlying MPC framework
/// (currently Parsec). Business logic, the planner, and secure operators
/// must use only these functions — no Parsec headers may appear outside of
/// the adapter implementation in src/mpc/backend.cpp and test/bench harness
/// mains.
///
/// All adapter calls that touch Parsec message tags must be issued in the
/// same order on every MPI rank. The adapter owns Parsec `(taskTag,
/// msgTagOffset)` allocation internally so business logic never talks to
/// `System::nextTask()` directly.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace privdex
{
namespace mpc_backend
{

/// Process bootstrap/teardown for the MPC runtime (wraps Parsec + MPI init
/// and the runtime's own `--key=value` CLI parsing).
void init(int argc, char** argv);
void finalize();

/// Look up a `--key=value` CLI option parsed by the runtime during init().
/// Returns nullptr when the option was not given.
[[nodiscard]] const std::string* find_user_param(const std::string& key);

/// Rank role queries.
[[nodiscard]] bool is_server();
[[nodiscard]] bool is_client();
[[nodiscard]] int rank();

// -----------------------------------------------------------------------
// Control-plane messaging (service command channel)
// -----------------------------------------------------------------------
// Point-to-point sends between the gateway and server ranks, issued outside
// any MPC collective. Both sides must agree on rank/tag pairing.

void send_control_message(const std::string& msg, int to_rank, int tag);
void receive_control_message(std::string& msg, int from_rank, int tag);
void send_control_ack(int to_rank, int tag);
void receive_control_ack(int from_rank, int tag);

/// Current wall-clock time in milliseconds.
[[nodiscard]] int64_t current_time_ms();

/// Terminate the entire MPI job after an unrecoverable error. Used when an
/// exception escapes mid-plan: peer ranks may be blocked inside an MPC
/// collective at that point, so reporting the error in-band is impossible —
/// fast job-wide termination beats a silent three-rank deadlock.
[[noreturn]] void abort_job(const std::string& reason);

// -----------------------------------------------------------------------
// Secret sharing  (collective — all ranks must participate)
// -----------------------------------------------------------------------

/// XOR bool share: the client rank provides `origins` (N plaintext values);
/// server ranks pass an empty vector. Returns N-element share vector on
/// every rank. `width` is the bit width of each element.
[[nodiscard]] std::vector<int64_t> bool_share(std::vector<int64_t>& origins,
                                              int width);

/// Reconstruct XOR bool shares back to plaintext on the client rank.
/// Server ranks pass their share vector; the client rank receives the
/// reconstructed plaintext.
[[nodiscard]] std::vector<int64_t> bool_reconstruct(
    std::vector<int64_t>& shares, int width);

/// Additive arith share: client provides plaintext, server ranks pass
/// empty. Returns N-element share vector on every rank.
[[nodiscard]] std::vector<int64_t> arith_share(std::vector<int64_t>& origins,
                                               int width);

/// Reconstruct additive arith shares on the client rank.
[[nodiscard]] std::vector<int64_t> arith_reconstruct(
    std::vector<int64_t>& shares, int width);

/// Server-local random bool shares. Server ranks independently sample their
/// local shares; the reconstructed plaintext is therefore random and unknown
/// to either individual server under the non-collusion assumption. The client
/// rank returns an empty vector. No Parsec tags are consumed.
[[nodiscard]] std::vector<int64_t> bool_random(int64_t count, int width);

/// Re-randomize shares without changing the underlying plaintext.
///
/// Bool refresh is implemented as a secure identity mux with fresh BMTs and
/// a fresh secret random selector: `mux(rand, shares, shares)`.
[[nodiscard]] std::vector<int64_t> bool_refresh(std::vector<int64_t>& shares,
                                                int width);

/// Arithmetic refresh goes through the boolean domain:
/// arith -> bool -> bool_refresh -> arith.
[[nodiscard]] std::vector<int64_t> arith_refresh(std::vector<int64_t>& shares,
                                                 int width);

// -----------------------------------------------------------------------
// Oblivious shuffle + public open  (collective)
// -----------------------------------------------------------------------

/// Correlation source for `secret_shuffle`.
///
/// `kDealer`: the client rank (rank 2, the analyst's client; the data owner
/// is offline after setup) samples both permutation halves and their
/// correlations and sends each server its part during the query. The client
/// is trusted: it knows pi and is assumed not to collude with a server.
///
/// `kDummy`: both servers derive identical correlations from a fixed public
/// PRG seed, the benchmark convention of ORQ's DMDummyGenerator: the online
/// message pattern, sizes, and local work are identical to `kDealer`. For
/// benchmarks only; the experiments use `kDealer`.
enum class ShuffleCorrMode
{
    kDealer,
    kDummy,
};

/// One column view for `secret_shuffle`. `shares` must hold `row_count`
/// elements on server ranks and outlive the call; the client may pass
/// nullptr. `is_arith` selects additive (mod 2^width) vs XOR re-sharing.
struct ShuffleColumn
{
    std::vector<int64_t>* shares = nullptr;
    int width = 64;
    bool is_arith = false;
};

/// Obliviously shuffle all columns in lockstep under one hidden composite
/// permutation pi = pi_1 ∘ pi_0. This is ORQ's dishonest-majority
/// permute-and-share applied twice, each server contributing one half, so
/// neither server learns pi (for the client see ShuffleCorrMode).
///
/// Collective: every rank passes identical `row_count`, column count, and
/// per-column (width, is_arith) metadata.
void secret_shuffle(std::vector<ShuffleColumn>& columns,
                    int64_t row_count,
                    ShuffleCorrMode mode);

/// Open bool shares to EVERY rank (both servers and the client). `count`
/// must equal shares.size() on server ranks; the client passes an empty
/// vector plus the same `count`. Returns the `width`-bit plaintexts on all
/// ranks.
///
/// SECURITY: only call on values whose public disclosure is part of the
/// protocol contract — e.g. quicksort comparison bits after
/// `secret_shuffle`, whose joint distribution is data-independent in each
/// server's view (for the client see ShuffleCorrMode).
[[nodiscard]] std::vector<int64_t> bool_open_public(
    std::vector<int64_t>& shares, int64_t count, int width);

/// Open additive arith shares to EVERY rank. Same calling convention and
/// SECURITY contract as `bool_open_public` — e.g. rank-route compaction
/// destinations after `secret_shuffle`, whose joint distribution is the
/// uniform permutation of {0..n-1} for every input in each server's view.
/// Reconstruction is a share exchange plus a local add (no circuit), so
/// opening arith values directly is far cheaper than converting to bool first.
[[nodiscard]] std::vector<int64_t> arith_open_public(
    std::vector<int64_t>& shares, int64_t count, int width);

// -----------------------------------------------------------------------
// Bool batch operators  (server-only; gateway skips computation)
// -----------------------------------------------------------------------

/// Per-element equality using local XOR/NOT plus a secure packed AND
/// reduction over the key bits:
///     z[i] = AND_b NOT(xs[i]_b XOR ys[i]_b)
/// Output is 1-bit bool shares (width 1).
///
/// This avoids Parsec's default equality decomposition
/// `!(x < y) AND !(y < x)` and is intended for FK-PK equality joins where the
/// inputs already share the same bit encoding.
[[nodiscard]] std::vector<int64_t> bool_equal_xor_reduce(
    std::vector<int64_t>& xs,
    std::vector<int64_t>& ys,
    int width);

/// Per-element less-than: z[i] = (xs[i] < ys[i]) ? 1 : 0.
/// Output is 1-bit bool shares.
///
/// Semantics: UNSIGNED comparison over the low `width` bits. The adapter
/// masks the inputs to `width` bits and runs the Parsec operator at the
/// next power-of-two width, which its number of rounds requires.
[[nodiscard]] std::vector<int64_t> bool_less(std::vector<int64_t>& xs,
                                             std::vector<int64_t>& ys,
                                             int width);

/// Per-element bitwise AND: z[i] = xs[i] & ys[i].
[[nodiscard]] std::vector<int64_t> bool_and(std::vector<int64_t>& xs,
                                            std::vector<int64_t>& ys,
                                            int width);

// -----------------------------------------------------------------------
// Domain conversion  (server-only)
// -----------------------------------------------------------------------

/// Convert bool shares to arith shares. `output_width` is the ring bit
/// width of the output (typically 64 for counting).
[[nodiscard]] std::vector<int64_t> bool_to_arith(std::vector<int64_t>& xs,
                                                 int output_width);

/// Convert arith shares to bool shares.
[[nodiscard]] std::vector<int64_t> arith_to_bool(std::vector<int64_t>& xs,
                                                 int width);

// -----------------------------------------------------------------------
// Arith batch operators  (server-only)
// -----------------------------------------------------------------------

/// Per-element addition: z[i] = xs[i] + ys[i] (mod 2^width).
[[nodiscard]] std::vector<int64_t> arith_add(std::vector<int64_t>& xs,
                                             std::vector<int64_t>& ys,
                                             int width);

/// Per-element multiplication: z[i] = xs[i] * ys[i] (mod 2^width).
[[nodiscard]] std::vector<int64_t> arith_multiply(std::vector<int64_t>& xs,
                                                  std::vector<int64_t>& ys,
                                                  int width);

// -----------------------------------------------------------------------
// Mux (select)  (server-only)
// -----------------------------------------------------------------------
//
// out[i] = sel[i] ? a[i] : b[i]. `sel` carries 1-bit bool shares; `a`
// and `b` carry `width`-bit shares of the same flavor as the operator's
// domain (arith for arith_mux, bool for bool_mux). The select bit
// itself is secret-shared, so neither rank learns which branch was
// taken on any given row.
//
// These wrap Parsec's ArithMutexBatchOperator / BoolMutexBatchOperator.
// They are the primitive `cond_swap` for the OPAC sorting network. The Parsec
// convention is `Mutex(xs, ys, conds) = conds ? xs : ys`, so the wrapper forwards
// `(a, b, sel)` and the unit test pins the semantics.

[[nodiscard]] std::vector<int64_t> arith_mux(std::vector<int64_t>& sel,
                                             std::vector<int64_t>& a,
                                             std::vector<int64_t>& b,
                                             int width);

[[nodiscard]] std::vector<int64_t> bool_mux(std::vector<int64_t>& sel,
                                            std::vector<int64_t>& a,
                                            std::vector<int64_t>& b,
                                            int width);

/// Bidirectional mux used by Parsec's bitonic compare-swap path.
///
/// Returns `{left, right}` where:
///   left[i]  = sel[i] ? a[i] : b[i]
///   right[i] = sel[i] ? b[i] : a[i]
///
/// This is equivalent to two ordinary mux calls but maps to Parsec's
/// bidirectional BoolMutexBatchOperator for bool-domain columns.
[[nodiscard]] std::pair<std::vector<int64_t>, std::vector<int64_t>>
arith_mux_bidir(std::vector<int64_t>& sel,
                std::vector<int64_t>& a,
                std::vector<int64_t>& b,
                int width);

[[nodiscard]] std::pair<std::vector<int64_t>, std::vector<int64_t>>
bool_mux_bidir(std::vector<int64_t>& sel,
               std::vector<int64_t>& a,
               std::vector<int64_t>& b,
               int width);

// -----------------------------------------------------------------------
// Call counters
// -----------------------------------------------------------------------
//
// Process-global atomic counters, incremented on every collective call on
// every rank, with which unit tests assert operation counts. Production code
// MUST NOT branch on them.

[[nodiscard]] int64_t bool_less_call_count();
[[nodiscard]] int64_t bool_and_call_count();
[[nodiscard]] int64_t bool_to_arith_call_count();
[[nodiscard]] int64_t arith_to_bool_call_count();
[[nodiscard]] int64_t arith_mux_call_count();
[[nodiscard]] int64_t bool_mux_call_count();
[[nodiscard]] int64_t secret_shuffle_call_count();

/// Reset every test counter to zero. Idempotent.
void reset_call_counters();

} // namespace mpc_backend
} // namespace privdex
