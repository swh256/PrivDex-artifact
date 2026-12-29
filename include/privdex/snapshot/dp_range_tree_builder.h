#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "privdex/catalog/catalog.h"

namespace privdex
{

/// Owner-side builder for the `dp_range_tree` index (the paper's IDX1).
///
/// Operates on plaintext: the caller (`privdex_mkindex`) reconstructs
/// plaintext from the XOR shares emitted by `privdex_mksnapshot` before
/// calling, and re-emits the secret-shared `row_id` payload afterward. The
/// builder itself only touches column-major int64 arrays.
///
/// The base table stays unchanged. The auxiliary's secret payload is the
/// stable-argsort permutation of `base_columns[indexed_column]`.
///
/// Determinism contract: the argsort is fully data-determined; only the DP
/// noise needs randomness. The caller seeds `privdex::dp::seed_dp_sampler`
/// once before invoking any builder so the noisy `tree_lower` / `tree_upper`
/// arrays are byte-identical across runs under a fixed sampler seed. The
/// builder does not own a local PRNG — there is nothing else to randomize.
struct DpRangeTreeBuilderInput
{
    /// Base table, column-major. Every inner vector has length R = T.row_count.
    /// Must not be null and must have at least one column. The builder reads
    /// only `base_columns[indexed_column]` and checks that any other columns
    /// have the same number of rows.
    const std::vector<std::vector<int64_t>>* base_columns = nullptr;

    /// Index of the indexed column inside `base_columns`. Must be in range.
    size_t indexed_column = 0;

    /// Inclusive domain bounds for the indexed column. Rows whose value
    /// falls outside this range are rejected with a builder error: the catalog
    /// claim is the source of truth, so a violation flags a stale schema
    /// rather than a row to be silently coerced.
    int64_t domain_min = 0;
    int64_t domain_max = -1;

    /// Width of one bin (leaf granularity of the binary count tree). Must be
    /// > 0.
    int64_t bin_width = 0;

    /// DP budget of the whole index: epsilon > 0, 0 < delta < 1. Under
    /// bounded (replacement) adjacency one tuple changes at most 2 counts per
    /// non-root level of each of the two one-sided trees, so every node draws
    /// from (epsilon / 4h, delta / 4h) with h = max(1, log2 N) and
    /// N = next_pow2(num_bins); basic composition over those 4h counts spends
    /// (epsilon, delta). The root holds the public row count, so its noise
    /// costs no budget.
    double epsilon = 0.0;
    double delta = 0.0;

    /// OWNER-SIDE WHAT-IF ONLY: replace every noise draw by its integerized
    /// location parameter (lap_neg_mu / lap_pos_mu). The resulting trees are a
    /// deterministic function of the data — the property the advisor's
    /// Report-Noisy-Max sensitivity bound needs — and match the sampled
    /// builds in expectation. Never set on an index that is materialized:
    /// releasing expectation-centered trees carries no DP guarantee.
    bool deterministic_expectation = false;
};

struct DpRangeTreeBuilderOutput
{
    /// Index payload (the secret-shared `row_id` column on the auxiliary).
    /// `payload[k]` is the row id (into the unmodified base table) that ranks
    /// k-th when the table is sorted ascending by the indexed column.
    /// `payload.size() == R`.
    std::vector<int64_t> payload;

    /// Public descriptor ready to drop into AuxiliaryRelation::descriptor.
    /// `base_column` is set from the `base_column_name` parameter.
    DpRangeTreeDescriptor descriptor;
};

/// Build a dp_range_tree index over `base_column_name` (the indexed column).
/// On success, `out` carries the permutation payload and the public
/// descriptor; the manifest layout invariants validated by `load_manifest`
/// (`tree_lower[v] <= tree_upper[v]` for every used node, equal-length noisy
/// arrays) hold by construction. On failure, returns false with a populated
/// `error_out` and leaves `out` unspecified.
[[nodiscard]] bool build_dp_range_tree(
    const DpRangeTreeBuilderInput& in,
    const std::string& base_column_name,
    DpRangeTreeBuilderOutput& out,
    std::string& error_out);

} // namespace privdex
