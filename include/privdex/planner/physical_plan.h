#pragma once

/// Physical execution plan data structures shared between planning,
/// execution, and service-layer wire encoding.

#include <cstdint>
#include <string>
#include <vector>

namespace privdex
{

/// Physical operator identifiers; each names the operator function it runs.
enum class PhysicalOp
{
    kScan,          // sec_scan(table, column)
    kFilterEq,      // sec_filter_eq(input, literal)
    kFilterLess,    // sec_filter_less(input, literal)
    kProject,       // sec_project(input)
    kCount,         // sec_count(mask) -> scalar
    kCountSecret,   // secret scalar count (no reveal)
    kCountStar,     // manifest row_count, no MPC
    kSum,           // b2a + local_sum + arith_reconstruct
    kSumSecret,     // secret scalar sum (no reveal)
    kMaskedSum,     // b2a(mask)*b2a(col) + local_sum + reconstruct
    kMaskedSumSecret, // secret scalar masked sum (no reveal)
    kRevealScalar,  // sec_reveal_scalar(input)
    kMaskAnd,       // sec_mask_and(input, input_b)
    kBoolNot,       // sec_bool_not(input) — local XOR flip
    kAvgFinalize,   // quotient reveal from secret sum/count inputs
    // Element-wise arithmetic on secret columns.
    kArithAdd,      // sec_arith_add(input, input_b) — element-wise addition
    kArithSub,      // sec_arith_sub(input, input_b) — element-wise subtraction
    kArithMul,      // sec_arith_mul(input, input_b) — element-wise multiplication
    kArithEqual,    // sec_arith_equal(input, input_b) — element-wise (a==b)?1:0
    kArithLess,     // sec_arith_less(input, input_b) — element-wise (a<b)?1:0
    kBroadcastScalar, // sec_broadcast_scalar(input=scalar, input_b=reference len)
    kArithToBoolMask, // sec_arith_to_bool_mask(input) — arith 0/1 -> 1-bit mask
    kArithDivConst, // sec_arith_div_const(input, static_value) — floor div by const
    kArithDiv,      // sec_arith_div(input, input_b) — element-wise floor(a/b), secret b
    kMaskOr,        // sec_mask_or(input, input_b) — boolean mask OR
    // Indexed scan via auxiliary relation.
    kIndexGather,   // sec_index_gather(auxiliary_name, windows, table, gather_columns)
    kMaterializedJoinEq, // sec_materialized_join_eq(...): general pair join
    kOrqJoinAgg,      // sec_orq_join_agg(...): ORQ-style join + right agg
    kOrqJoin,         // sec_orq_join(...): ORQ-style PK-FK inner join, table out
    kOrqGroupAggregate, // sec_orq_group_aggregate(...): ORQ sort+aggnet GROUP BY
    kOrqCountDistinct,  // sec_orq_count_distinct(...): ORQ distinct + group COUNT
    kOrqCompact,        // orq_compact_valid_rows(...): keep valid rows, truncate to
                        // the public limit (rank-route O(n) under quicksort, else sec_opac)
    kConcatBool,         // sec_concat_bool(parts[])
};

/// Aggregate kinds used inside physical multi-output operators.
enum class PhysicalAggregateKind
{
    kCount,
    kSum,
    kMin,
    kMax,
};

/// A single physical operation in a lowered plan.
struct LoweredStep
{
    PhysicalOp op;
    std::string output;         // unique name for this step's result

    /// For the steps of a bucketed join: the index of the step's bucket, so that
    /// the gathers of the two sides can be paired. -1 for all other steps.
    int bucket = -1;

    // kScan parameters
    std::string table;
    std::string column;

    // Primary input (references a prior step's output name)
    std::string input;

    // Second input (kMaskedSum: mask=input, column=input_b)
    std::string input_b;

    // Filter literal
    int64_t literal = 0;

    // Column bit width (for filters and sum)
    int bit_width = 32;

    // Static value (kCountStar: manifest row count)
    int64_t static_value = 0;

    // ---- kIndexGather fields ----
    /// Auxiliary relation name (resolved against the catalog at execution).
    std::string auxiliary_name;
    /// Base columns to materialize from the auxiliary's payload, in the
    /// same order as `gather_outputs`. `gather_outputs[i]` is the runtime
    /// step name under which `gather_columns[i]`'s SecColumn is published.
    std::vector<std::string> gather_columns;
    std::vector<std::string> gather_outputs;
    /// Public probe windows (offset, size) into the auxiliary's row_id
    /// payload. Empty windows yield zero-length output columns.
    std::vector<std::pair<int64_t, int64_t>> windows;

    // ---- kMaterializedJoinEq fields ----
    std::string left_validity_input;
    std::string left_key_input;
    std::string right_validity_input;
    std::string right_key_input;
    std::vector<std::string> left_payload_inputs;
    std::vector<std::string> left_payload_outputs;
    std::vector<std::string> right_payload_inputs;
    std::vector<std::string> right_payload_outputs;
    /// Public static output length. Must equal left_rows * right_rows.
    int64_t join_row_bound = 0;

    // ---- kOrqJoinAgg fields ----
    /// Left payloads carried through the ORQ join-aggregation result. This is
    /// distinct from kMaterializedJoinEq's full pair payloads: ORQ emits one
    /// compacted row per matching left row, padded to the public left bound.
    std::vector<std::string> orq_left_payload_inputs;
    std::vector<std::string> orq_left_payload_outputs;
    /// Per-aggregate requests over the right side. `orq_aggregate_inputs[i]`
    /// is empty for COUNT and names the right-side measure for SUM.
    std::vector<PhysicalAggregateKind> orq_aggregate_kinds;
    std::vector<std::string> orq_aggregate_inputs;
    std::vector<std::string> orq_aggregate_outputs;

    // ---- kOrqJoin fields (table-output PK-FK inner join) ----
    /// Join key columns. The left side is the unique/PK build side. Arity must
    /// match between the two vectors; equi-join pairs them positionally.
    std::vector<std::string> orqjoin_left_key_inputs;
    std::vector<std::string> orqjoin_right_key_inputs;
    /// Validity inputs (empty = treated as all-1).
    std::string orqjoin_left_validity_input;
    std::string orqjoin_right_validity_input;
    /// Left payload columns copied into matched right rows.
    std::vector<std::string> orqjoin_left_payload_inputs;
    std::vector<std::string> orqjoin_left_payload_outputs;
    /// Right payload columns carried through.
    std::vector<std::string> orqjoin_right_payload_inputs;
    std::vector<std::string> orqjoin_right_payload_outputs;
    /// Output names for the joined key columns (one per key pair).
    std::vector<std::string> orqjoin_key_outputs;
    /// Public output upper bound. Must equal the right side's row_count.
    int64_t orqjoin_row_bound = 0;
    /// Join flavor: "inner" (default), "semi" (IN), or "anti" (NOT IN). Semi
    /// and anti keep only right (probe) rows and carry no left payloads.
    std::string orqjoin_join_type = "inner";

    // ---- kOrqGroupAggregate fields ----
    /// Group-by key columns (bool-domain) and their representative outputs.
    std::vector<std::string> orqgroup_key_inputs;
    std::vector<std::string> orqgroup_key_outputs;
    /// Optional input validity mask (empty = all-1).
    std::string orqgroup_validity_input;
    /// True when the planner guarantees the key inputs arrive already sorted
    /// by the group keys with no validity mask (e.g. a full-window gather
    /// from a key-sorted auxiliary payload): the operator skips its oblivious
    /// sort. Only the planner may set this, from PUBLIC metadata.
    bool orqgroup_input_presorted = false;
    /// Per-aggregate requests. `orqgroup_aggregate_inputs[i]` is empty for
    /// COUNT and names the measure column for SUM.
    std::vector<PhysicalAggregateKind> orqgroup_aggregate_kinds;
    std::vector<std::string> orqgroup_aggregate_inputs;
    std::vector<std::string> orqgroup_aggregate_outputs;

    // ---- kOrqCountDistinct fields ----
    /// Group keys (may be empty for a scalar COUNT(DISTINCT)).
    std::vector<std::string> orqcd_key_inputs;
    std::vector<std::string> orqcd_key_outputs;
    /// Column whose distinct count is taken, and optional input validity.
    std::string orqcd_distinct_input;
    std::string orqcd_validity_input;
    /// Output column holding the per-group distinct count.
    std::string orqcd_output;

    // ---- kOrqCompact fields ----
    /// Bounded oblivious compaction: sort by the validity column descending
    /// and truncate to `orqcompact_limit` rows. The limit must be a PUBLIC
    /// bound that no dataset can exceed in valid rows (e.g. the join key's
    /// declared domain width caps the distinct-key count a group-aggregate
    /// can leave valid), so the truncation never drops a valid row and the
    /// output size is a data-independent constant. `output` carries the
    /// compacted validity; carries are moved by the same permutation.
    std::string orqcompact_validity_input;
    std::vector<std::string> orqcompact_carry_inputs;
    std::vector<std::string> orqcompact_carry_outputs;
    int64_t orqcompact_limit = 0;

    // ---- kConcatBool fields ----
    /// Step names of the parts to concatenate, in output order.
    std::vector<std::string> concat_inputs;
};

/// One column in the lowered plan's result set.
struct LoweredResult
{
    std::string step;   // output name of the step producing this column
    std::string alias;  // column name in the result envelope

    // Source identification for gateway-side string decode.
    // Empty for aggregate results (SUM/COUNT/AVG produce integers).
    std::string source_table;
    std::string source_column;
};

/// Records one decision about an auxiliary relation made during lowering: the
/// table and column (or join key) it concerns, whether the plan uses it and why.
struct AuxiliaryRewriteEntry
{
    std::string dim_table;
    std::string dim_column;
    std::string auxiliary_name;
    std::string kind;
    bool applied = false;
    std::string reason;
};

/// A complete lowered physical plan ready for execution.
struct LoweredPlan
{
    std::vector<LoweredStep> steps;
    std::vector<LoweredResult> results;
    bool is_aggregate = false;  // true: single-row scalar; false: columnar
    // Filtered projection: step name of the per-row validity mask. When
    // non-empty, the columnar result columns are masked (non-matching rows
    // read back as 0); the client drops rows whose reconstructed validity
    // bit is 0. This compaction is plaintext on the client rank — the
    // servers never run an oblivious compaction and never learn the result
    // cardinality.
    std::string validity_step;
    // Auxiliary-rewrite decisions for observability.
    std::vector<AuxiliaryRewriteEntry> auxiliary_rewrites;
};

} // namespace privdex
