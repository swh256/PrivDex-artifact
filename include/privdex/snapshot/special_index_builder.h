#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "privdex/catalog/catalog.h"

namespace privdex
{

/// Owner-side builder for the SPECIAL index (special_index): SPECIAL's flat,
/// non-tree counterpart of IDX1 (SPECIAL Definition 5.1).
///
/// Queries read it with the same operators as every other index. The output is a
/// standard PrivDex auxiliary relation: a secret-shared `row_id` payload sorted by the
/// indexed column plus public CFC intervals (prefix sums of the one-sided
/// noisy bounding histogram pair {h+, h-}) in the descriptor.
struct SpecialIndexBuilderInput
{
    /// Plaintext base columns, column-major. The builder only reads
    /// `base_columns[indexed_column]`; other columns may be omitted if
    /// `indexed_column == 0`.
    const std::vector<std::vector<int64_t>>* base_columns = nullptr;

    /// Index of the indexed column inside `base_columns`.
    size_t indexed_column = 0;

    /// Inclusive domain bounds and public bin width for the indexed column.
    int64_t domain_min = 0;
    int64_t domain_max = -1;
    int64_t bin_width = 0;

    /// DP budget for the bounding histogram pair {h+, h-}. Each histogram has
    /// bounded-DP sensitivity 2, the pair 4, so every per-bin one-sided draw
    /// is calibrated to (epsilon / 4, delta / 4).
    double epsilon = 0.0;
    double delta = 0.0;

    /// What-if pricing only (the advisor's hypothetical flat index): replace
    /// every per-bin draw by its location (lap_pos_mu / lap_neg_mu), skip the
    /// per-bin truncation and the payload clamps, and set
    /// descriptor.expectation_mode. Draws nothing from the DP sampler. Never
    /// set when building a real index.
    bool deterministic_expectation = false;
};

struct SpecialIndexBuilderOutput
{
    /// Stable argsort payload. `payload[k]` is a row id into the unmodified
    /// base table, ordered by the indexed column.
    std::vector<int64_t> payload;

    /// Public descriptor ready to drop into AuxiliaryRelation::descriptor.
    SpecialIndexDescriptor descriptor;
};

[[nodiscard]] bool build_special_index(
    const SpecialIndexBuilderInput& in,
    const std::string& base_column_name,
    SpecialIndexBuilderOutput& out,
    std::string& error_out);

} // namespace privdex
