#pragma once

/// Secure operator layer.
///
/// Composable operators that build on the MPC backend adapter. Each
/// function is a collective that must be called in lockstep on all ranks.
/// Operators never include Parsec headers — they only call
/// mpc_backend::* functions.
///
/// Basic operators:
///   - sec_scan:          load a column from the catalog into a SecColumn
///   - sec_filter_eq:     equality predicate producing a 1-bit bool mask
///   - sec_filter_less:   less-than predicate producing a 1-bit bool mask
///   - sec_mask_and:      AND two 1-bit bool masks
///   - sec_project:       select and forward columns (identity)
///   - sec_count:         aggregate a mask to a count (bool->arith->sum)
///   - sec_reveal_scalar: reconstruct a single scalar on the gateway
/// The sort-based joins, grouped aggregates and compaction (sec_orq_*), the
/// arithmetic operators and the index gather follow below. "ORQ-style" operators
/// re-implement designs of ORQ (cited in THIRD_PARTY_NOTICES.md) in this engine.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "privdex/execution/sec_opac.h"
#include "privdex/mpc/sec_column.h"

namespace privdex
{

/// Load a column's secret shares from the catalog into a SecColumn.
/// Must be called on server ranks only; on the gateway this returns an
/// empty SecColumn with metadata populated from the catalog.
[[nodiscard]] SecColumn sec_scan(const std::string& table,
                                 const std::string& column);

/// Equality filter: produce a 1-bit bool mask where mask[i] = 1 iff
/// column[i] == literal.
///
/// Collective: the gateway supplies the plaintext literal (shared via
/// bool_share to servers); servers compute XOR-reduce equality against their
/// column shares. Returns a 1-bit bool-domain SecColumn.
///
/// `literal_value` is meaningful only on the gateway rank.
[[nodiscard]] SecColumn sec_filter_eq(const SecColumn& col,
                                      int64_t literal_value);

/// Less-than filter: mask[i] = 1 iff column[i] < literal.
/// Same collective pattern as sec_filter_eq.
[[nodiscard]] SecColumn sec_filter_less(const SecColumn& col,
                                        int64_t literal_value);

/// Bitwise AND of two 1-bit bool masks. Server-only computation.
///
/// Precondition (asserted): both inputs are bool-domain, bit_width == 1, and
/// have identical row_count. Violating the contract produces inconsistent
/// shares — the internal kBoolMaskWidth=1 call would leave high bits
/// unmasked and subsequent sec_bool_not would only flip bit 0.
[[nodiscard]] SecColumn sec_mask_and(const SecColumn& a, const SecColumn& b);

/// Project (forward) a column unchanged: an identity operation that copies the
/// SecColumn, provided for operator composability.
[[nodiscard]] SecColumn sec_project(const SecColumn& col);

/// Aggregate a 1-bit bool mask into a count. Converts the mask to arith
/// domain, sums locally on each server, then reconstructs on the gateway.
///
/// Returns the plaintext count on the gateway rank; 0 on server ranks.
[[nodiscard]] int64_t sec_count(const SecColumn& mask);

/// Secret version of sec_count. Returns a 1-element arith-domain SecColumn
/// holding the secret count shares; no reconstruction occurs.
[[nodiscard]] SecColumn sec_count_secret(const SecColumn& mask);

/// Secret scalar sum of an input column. Converts bool-domain inputs to arith
/// domain, sums locally on each server, and returns a 1-element arith-domain
/// SecColumn containing the secret sum shares.
[[nodiscard]] SecColumn sec_sum_secret(const SecColumn& col);

/// Secret masked sum of `col` under `mask`. Returns a 1-element arith-domain
/// SecColumn containing the secret masked-sum shares.
[[nodiscard]] SecColumn sec_masked_sum_secret(const SecColumn& mask,
                                              const SecColumn& col);

/// Reconstruct a single scalar arith-domain value on the gateway rank.
/// Input must be a 1-element SecColumn in the arith domain.
/// Returns plaintext on the gateway and 0 on server ranks.
[[nodiscard]] int64_t sec_reveal_scalar(const SecColumn& val);

/// Reconstruct only whether a 1-element scalar is zero or non-zero.
/// Returns 1 on the gateway iff the scalar is non-zero, else 0.
[[nodiscard]] int64_t sec_reveal_non_zero(const SecColumn& val);

/// Finalize SQL AVG as floor(sum / count) on non-negative inputs.
///
/// Both inputs must be 1-element scalar SecColumns. The gateway rank is
/// returned the quotient; server ranks receive 0.
///
/// Two values are opened to the gateway, the row count and the quotient; the
/// servers see only shares.
[[nodiscard]] int64_t sec_avg_finalize(const SecColumn& sum,
                                       const SecColumn& count);

/// Multi-output return shape for a general materialized inner equi-join.
/// Payload order is left payloads followed by right payloads.
struct MaterializedJoinResult
{
    SecColumn validity;
    std::vector<SecColumn> left_payloads;
    std::vector<SecColumn> right_payloads;
};

// -----------------------------------------------------------------------
// ORQ-style oblivious relational operators
// -----------------------------------------------------------------------

/// Sort direction for ORQ-style table sort keys.
enum class OrqSortDirection
{
    kAsc,
    kDesc,
};

/// Result of an ORQ-style table sort. `keys` and `payloads` preserve the input
/// column order; every output column has the same row_count as the inputs.
struct OrqSortResult
{
    std::vector<SecColumn> keys;
    std::vector<SecColumn> payloads;
};

/// Aggregate functions supported by the ORQ-style aggregation network.
enum class OrqAggregateKind
{
    kCount,
    kSum,
    kMin,
    kMax,
};

/// One ORQ-style aggregation request.
///
/// For `kCount`, `input` is ignored. For `kSum`, `input` must have the same
/// row_count as the sorted input table. Outputs are arithmetic-domain 64-bit
/// columns.
struct OrqAggregationSpec
{
    OrqAggregateKind kind = OrqAggregateKind::kCount;
    SecColumn input;
    std::string output_name;
};

/// ORQ-style grouped aggregation result. `validity` marks the one output row
/// per group; aggregate columns are length-aligned with that validity mask.
struct OrqAggregateResult
{
    SecColumn validity;
    std::vector<SecColumn> outputs;
};

/// ORQ-style inner join with decomposable right-side aggregation.
///
/// The result is compacted to the public upper bound `left_key.row_count`.
/// `validity` marks rows whose left key matched at least one valid right row;
/// `left_key` and `aggregates` are payload columns aligned with that validity.
struct OrqJoinAggResult
{
    SecColumn validity;
    SecColumn left_key;
    std::vector<SecColumn> left_payloads;
    std::vector<SecColumn> aggregates;
};

/// Join variant for `sec_orq_join`. All variants share the same machinery
/// (concat, PK-first sort, forward-doubling broadcast); they differ only in the
/// final output-validity boolean, mirroring ORQ's join. The **left** side is
/// always the unique build side; the **right** (probe) side is the one emitted,
/// so every variant outputs at most `|right|` rows and compacts to that public
/// bound.
///
/// - `kInner`     : right rows that matched a valid left PK (left payload filled).
/// - `kSemi`      : like `kInner`, used as an existence test (IN / EXISTS); the
///                  caller supplies no left payload and keeps only right columns.
/// - `kAnti`      : right rows with **no** matching left PK (NOT IN / NOT EXISTS).
/// - `kLeftOuter` : all valid right rows; left payload is filled where a match
///                  exists and left as 0 (NULL) otherwise (R LEFT JOIN S, with R
///                  on the right/probe side and S the unique left side).
///
/// Right/full outer join are obtained by swapping operands into `kLeftOuter`
/// and are intentionally not separate variants here.
enum class OrqJoinType
{
    kInner,
    kSemi,
    kAnti,
    kLeftOuter
};

/// ORQ-style equi-join that emits the joined relation as a table.
///
/// Unlike `sec_orq_join_agg` (which folds the right side into per-left-key
/// aggregates), this operator produces one output row per surviving right row,
/// with the left side's payload columns copied in. Output column order is
/// `left_payloads` then the join `keys` then `right_payloads`.
///
/// Contract: the **left** side is the unique / primary-key build side, i.e.
/// each combination of `left_keys` appears at most once among valid left rows.
/// This mirrors ORQ's PK-FK join: the output is the secret set of surviving
/// right rows, compacted to the public upper bound `right_keys[0].row_count`.
/// Many-to-many joins are out of scope here.
struct OrqJoinResult
{
    SecColumn validity;
    std::vector<SecColumn> columns;  // left_payloads ++ keys ++ right_payloads
};

[[nodiscard]] OrqJoinResult sec_orq_join(
    const std::vector<SecColumn>& left_keys,
    const SecColumn& left_validity,
    const std::vector<SecColumn>& left_payloads,
    const std::vector<SecColumn>& right_keys,
    const SecColumn& right_validity,
    const std::vector<SecColumn>& right_payloads,
    OrqJoinType join_type = OrqJoinType::kInner);

/// Obliviously sort a table by one or more bool-domain keys, carrying all
/// payload columns in lockstep. This is the PrivDex operator-layer analogue of
/// ORQ's tabular sort: one comparison schedule moves every column together.
[[nodiscard]] OrqSortResult sec_orq_table_sort(
    const std::vector<SecColumn>& keys,
    const std::vector<OrqSortDirection>& directions,
    const std::vector<SecColumn>& payload_columns);

/// Mark the first row of each adjacent key group. Callers should sort on the
/// same keys before invoking this operator.
[[nodiscard]] SecColumn sec_orq_distinct_sorted(
    const std::vector<SecColumn>& sorted_keys);

/// ORQ-style grouped aggregation over already-sorted rows. When a non-empty
/// validity mask is supplied, callers should sort by `(group keys, validity
/// DESC)` so valid rows for a key precede invalid rows for that same key.
[[nodiscard]] OrqAggregateResult sec_orq_aggnet_sorted(
    const std::vector<SecColumn>& sorted_keys,
    const SecColumn& validity_mask,
    const std::vector<OrqAggregationSpec>& aggregations);

/// Full ORQ-style GROUP BY: sort by the group keys (then validity DESC) and run
/// the oblivious aggregation network. Unlike `sec_orq_aggnet_sorted`, this
/// operator does the sort itself and returns the representative group key per
/// output row alongside the aggregates. `validity` marks exactly one row per
/// group (the group-end row); callers compact/open valid rows downstream.
struct OrqGroupAggregateResult
{
    SecColumn validity;                 // group-end mask, length = #input rows
    std::vector<SecColumn> group_keys;  // sorted representative keys, aligned
    std::vector<SecColumn> aggregates;  // aggregate outputs, aligned
};

/// `input_presorted` skips the oblivious sort: the caller guarantees (from
/// PUBLIC metadata only, e.g. a full-window read of a key-sorted auxiliary
/// payload) that rows already arrive sorted by `group_keys`, and passes no
/// validity mask (the sort is also what moves valid rows ahead of invalid
/// ones inside a group, so a mask would need it back).
[[nodiscard]] OrqGroupAggregateResult sec_orq_group_aggregate(
    const std::vector<SecColumn>& group_keys,
    const SecColumn& validity,
    const std::vector<OrqAggregationSpec>& aggregations,
    bool input_presorted = false);

/// `COUNT(DISTINCT distinct_col)` [GROUP BY group_keys], following ORQ's Q16
/// recipe: mark the first row of each `(group_keys, distinct_col)` combination,
/// then COUNT valid distinct rows per group. `group_keys` may be empty for a
/// scalar count. Validity DESC in the sort ensures a value with any valid row
/// has a valid first row. Returns the same shape as `sec_orq_group_aggregate`
/// with a single aggregate column (the distinct count).
[[nodiscard]] OrqGroupAggregateResult sec_orq_count_distinct(
    const std::vector<SecColumn>& group_keys,
    const SecColumn& distinct_col,
    const SecColumn& validity,
    const std::string& output_name);

/// Compact valid rows to the front and truncate to the public bound
/// `target_size` (join outputs, degree compression). Under bitonic sort mode
/// this is sec_opac's compaction network; under --orq_sort=quicksort it is
/// O(n) rank-route compaction (see the definition for what it opens).
/// Stable: valid rows keep their input order, so a key-sorted input keeps
/// its key order within the valid prefix.
[[nodiscard]] OpacResult orq_compact_valid_rows(
    const SecColumn& validity,
    const std::vector<SecColumn>& payloads,
    int64_t target_size);

/// ORQ-style inner join followed by right-side decomposable aggregation.
/// Supports one bool-domain join key and `COUNT` / `SUM` aggregations over the
/// right input.
[[nodiscard]] OrqJoinAggResult sec_orq_join_agg(
    const SecColumn& left_key,
    const SecColumn& left_validity,
    const SecColumn& right_key,
    const SecColumn& right_validity,
    const std::vector<SecColumn>& left_payloads,
    const std::vector<OrqAggregationSpec>& right_aggregations);

/// General materialized inner equi-join.
///
/// Builds the public pair relation of size `left_key.row_count *
/// right_key.row_count`, in right-major order. The validity bit for pair
/// `(i,j)` is `left_validity[j] AND right_validity[i] AND
/// (left_key[j] == right_key[i])`. Empty validity inputs are treated as all-1.
/// The output cardinality is a public worst-case upper bound, not the secret
/// number of matching rows.
[[nodiscard]] MaterializedJoinResult sec_materialized_join_eq(
    const SecColumn& left_validity,
    const SecColumn& left_key,
    const SecColumn& right_validity,
    const SecColumn& right_key,
    const std::vector<SecColumn>& left_payloads,
    const std::vector<SecColumn>& right_payloads);

/// Flip a 1-bit boolean mask. In XOR secret sharing this is a local
/// operation: one server flips its shares. No MPC communication.
///
/// Precondition (asserted): bool-domain input with bit_width == 1. The
/// local XOR-flip only touches bit 0; wider shares would be silently
/// miscomputed.
[[nodiscard]] SecColumn sec_bool_not(const SecColumn& mask);

// -----------------------------------------------------------------------
// Element-wise arithmetic and boolean mask OR
// -----------------------------------------------------------------------

/// Element-wise addition of two secret columns.
/// Inputs may be bool or arith domain; both are converted to arith
/// before the operation. If one operand has row_count == 0 it is
/// treated as a literal broadcast and expanded to match the other.
/// Returns an arith-domain SecColumn.
[[nodiscard]] SecColumn sec_arith_add(const SecColumn& a,
                                      const SecColumn& b);

/// Element-wise subtraction: result[i] = a[i] - b[i].
/// Same input handling as sec_arith_add. In additive secret sharing,
/// subtraction is local (each server subtracts its shares).
[[nodiscard]] SecColumn sec_arith_sub(const SecColumn& a,
                                      const SecColumn& b);

/// Element-wise multiplication of two secret columns.
/// Same input handling as sec_arith_add.
[[nodiscard]] SecColumn sec_arith_mul(const SecColumn& a,
                                      const SecColumn& b);

/// Element-wise equality: result[i] = (a[i] == b[i]) ? 1 : 0, returned as an
/// arith-domain 0/1 column. Same input handling as sec_arith_add (bool inputs
/// are converted, a row_count==0 operand is broadcast as a literal). Producing
/// an arithmetic 0/1 lets the result feed directly into arithmetic expressions
/// and SUM, which is how CASE / boolean predicates are evaluated inside
/// aggregates (e.g. ORQ Q12's `sum(case when prio in (...) then 1 else 0)`).
[[nodiscard]] SecColumn sec_arith_equal(const SecColumn& a,
                                        const SecColumn& b);

/// Element-wise signed less-than: result[i] = (a[i] < b[i]) ? 1 : 0, returned
/// as an arith-domain 0/1 column (same input handling as sec_arith_equal). The
/// four SQL inequalities are normalized onto this primitive during binding
/// (`>` swaps operands; `<=`/`>=` add a `1 - x`). Used for comparisons inside
/// expression measures / CASE conditions (e.g. `sum(case when x < y ...)`).
[[nodiscard]] SecColumn sec_arith_less(const SecColumn& a,
                                       const SecColumn& b);

/// Convert an arithmetic 0/1 column (e.g. the result of sec_arith_less /
/// sec_arith_equal) into a 1-bit bool-domain mask suitable for combining into a
/// validity mask. Bit 0 of the arith->bool conversion holds the value; XOR-share
/// bit extraction is local. Used to turn a scalar-subquery comparison into a
/// WHERE mask.
[[nodiscard]] SecColumn sec_arith_to_bool_mask(const SecColumn& arith01);

/// Broadcast a secret-shared 1-row scalar to `reference.row_count` rows. Purely
/// local (each server replicates its own share; no communication), so every
/// output row holds the same secret value. Domain / bit_width are preserved.
/// Used to spread an uncorrelated scalar-subquery result across the outer
/// relation for an element-wise comparison. `reference` supplies only the
/// target length; its values are unused.
[[nodiscard]] SecColumn sec_broadcast_scalar(const SecColumn& scalar,
                                             const SecColumn& reference);

/// Element-wise floor division by a public constant c > 0 (asserted), returned as
/// an arith-domain column: result[i] = floor(a[i] / c), also for negative a[i].
///
/// Method: add a public multiple k * c that makes every dividend non-negative,
/// divide with sec_arith_div, and subtract k from the quotient.
///
/// Range: exact for |a[i]| <= 2^60 and every c. The magnitude cannot be checked on
/// secret shares.
///
/// Cost: that of sec_arith_div. `SUM(x) / c` divides one number and is cheaper
/// than `SUM(x / c)`.
[[nodiscard]] SecColumn sec_arith_div_const(const SecColumn& a, int64_t c);

/// Element-wise oblivious integer division: result[i] = floor(a[i] / b[i]),
/// returned as an arith-domain column. The divisor may be secret; the quotient
/// comes from a full boolean long-division circuit. It is the
/// oblivious form of ORQ TPC-H q1's grouped AVG (`SumX / CountX`), where both
/// operands are per-group secret aggregates.
///
/// Algorithm: restoring long division in the XOR (boolean) domain. The remainder
/// stays normalized (< divisor), so it fits in `kAvgMaxBit + 1` bits. Each
/// iteration shifts one dividend bit in and conditionally subtracts the divisor
/// via a ripple-borrow subtractor; the final borrow both decides the quotient
/// bit and selects the new remainder.
///
/// Preconditions: both operands non-negative and < 2^kAvgMaxBit, and b[i] > 0.
/// These hold for AVG (COUNT > 0 for any surviving group, and TPC-H measure
/// sums stay well within 62 bits). The magnitude bound cannot be checked on
/// secret shares, so callers outside that domain must not use this operator.
[[nodiscard]] SecColumn sec_arith_div(const SecColumn& a, const SecColumn& b);

/// Boolean mask OR: result[i] = a[i] | b[i].
/// Implemented via De Morgan's law: OR(a,b) = NOT(AND(NOT(a), NOT(b))).
///
/// Precondition (asserted): both inputs are bool-domain, bit_width == 1,
/// and have identical row_count.
[[nodiscard]] SecColumn sec_mask_or(const SecColumn& a,
                                    const SecColumn& b);

// -----------------------------------------------------------------------
// Index-assisted gather
// -----------------------------------------------------------------------

/// Read the listed public contiguous index windows and materialize one
/// SecColumn per requested column.
///
/// Inputs:
///   - `auxiliary_name` resolves to an `AuxEntry` in the catalog. Covering
///     auxiliaries store requested payload columns directly in index order.
///   - `windows` lists `(payload_offset, payload_size)` pairs into the
///     index layout. Window bounds are public — the caller (lowering) derives
///     them from the kind-specific probe.
///   - `base_table` resolves to the underlying base relation; it is used only
///     by the row_id fallback (auxiliaries that store no payload columns).
///   - `columns` is the set of base columns to materialize.
///
/// Output: one SecColumn per `columns` entry, each of length
/// `sum(window.size)`, in window order. The returned columns preserve
/// each base column's original (`domain`, `bit_width`).
///
/// Implementation: a covering auxiliary is a server-local direct read of the
/// public windows. An auxiliary that stores only the secret `row_id` column
/// goes through an oblivious permutation instead.
///
/// Both server ranks and the gateway must call this in lockstep with
/// identical `windows`, `base_table`, and `columns` arguments.
[[nodiscard]] std::vector<SecColumn> sec_index_gather(
    const std::string& auxiliary_name,
    const std::vector<std::pair<int64_t, int64_t>>& windows,
    const std::string& base_table,
    const std::vector<std::string>& columns);

// -----------------------------------------------------------------------
// Mask concatenation.
// -----------------------------------------------------------------------

/// Concatenate bool-domain SecColumns of identical bit width into one
/// SecColumn whose `row_count` is the sum of inputs and whose shares
/// are the per-rank concatenation of the input shares.
///
/// Server-local; no MPC. No `mpc_backend::*` call is issued, so the
/// global tag counter is not advanced. Concatenation of additive/XOR
/// shares is element-wise and rank-independent.
///
/// Preconditions:
///   - every input must be `ShareDomain::kBool`.
///   - every input must share the same `bit_width`.
///   - on server ranks, every input's `shares.size() == row_count`.
/// Empty input vector returns an empty 1-bit bool SecColumn so callers
/// (kConcatBool of zero bucket windows) never need a special case.
[[nodiscard]] SecColumn sec_concat_bool(const std::vector<SecColumn>& parts);

} // namespace privdex
