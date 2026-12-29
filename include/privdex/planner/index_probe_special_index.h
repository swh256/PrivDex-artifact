#pragma once

#include <cstdint>
#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/frontend/bound_query.h"
#include "privdex/planner/index_window.h"

namespace privdex
{

/// Probe a special_index descriptor for a point predicate
/// `indexed_column == value`.
///
/// The descriptor stores noisy-CDF windows over a payload sorted by the
/// indexed column. A point lookup returns the single bin window covering
/// `value`; out-of-domain values return no window.
[[nodiscard]] std::vector<IndexWindow> probe_special_index_point(
    const SpecialIndexDescriptor& d,
    int64_t value);

/// Probe a special_index descriptor for an inclusive range.
///
/// Bucket windows can overlap because they are derived from independent
/// lower/upper noisy prefix bounds. This range probe merges overlapping or
/// adjacent windows before returning them so downstream filters and aggregates
/// do not see duplicate row_id entries.
[[nodiscard]] std::vector<IndexWindow> probe_special_index_range(
    const SpecialIndexDescriptor& d,
    int64_t lo,
    int64_t hi);

/// Generic dispatcher over the frontend comparison operators.
[[nodiscard]] std::vector<IndexWindow> probe_special_index(
    const SpecialIndexDescriptor& d,
    CompareOp op,
    int64_t literal);

} // namespace privdex
