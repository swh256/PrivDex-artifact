#pragma once

#include <cstdint>
#include <utility>
#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/frontend/bound_query.h"
#include "privdex/planner/index_window.h"

namespace privdex
{

/// Probe a dp_range_tree descriptor for a point predicate
/// `indexed_column == value`.
///
/// Returns a single window when `value` lies in the descriptor's domain
/// `[domain_min, domain_min + num_bins * bin_width - 1]`. Returns an empty
/// vector when `value` is outside that domain (no row can match).
///
/// Implemented as the degenerate range probe with `lo == hi == value`; see
/// `probe_dp_range_tree_range` for the canonical-decomposition mechanics.
[[nodiscard]] std::vector<IndexWindow> probe_dp_range_tree_point(
    const DpRangeTreeDescriptor& d,
    int64_t value);

/// Probe a dp_range_tree descriptor for a range predicate
/// `lo <= indexed_column <= hi` (inclusive on both ends).
///
/// Returns a single window by canonical decomposition of the bin prefixes:
///
///   prefix_lo = canonical sum of tree_lower over [0, i_lo)
///   prefix_hi = canonical sum of tree_upper over [0, i_hi + 1)
///   window    = (offset = max(prefix_lo, 0), size = prefix_hi - offset)
///
/// `prefix_lo` can be negative when noise pushes leaf-prefix lower bounds
/// below zero; the probe clamps the emitted offset to 0 since payload indices
/// must be non-negative. The size still encloses the true window because
/// `prefix_lo <= true_start <= true_end <= prefix_hi` — clamping offset
/// upward only enlarges the window relative to the true range, preserving
/// losslessness. The probe does NOT clamp `size` against the payload row
/// count: that bound is descriptor-external (the auxiliary's row_count) and
/// is enforced by the gather.
///
/// Returns an empty vector when the clamped range is empty (e.g.
/// `hi < domain_min`, `lo > domain_max`, or `lo > hi`).
[[nodiscard]] std::vector<IndexWindow> probe_dp_range_tree_range(
    const DpRangeTreeDescriptor& d,
    int64_t lo,
    int64_t hi);

/// Generic dispatcher: lower one of the six `CompareOp` shapes against the
/// indexed column into a probe call.
///
///   kEqual         -> point(literal)
///   kLess          -> range(domain_min, literal - 1)
///   kLessEqual     -> range(domain_min, literal)
///   kGreater       -> range(literal + 1, effective_domain_max)
///   kGreaterEqual  -> range(literal, effective_domain_max)
///   kNotEqual      -> full prefix [0, num_bins) (dp_range_tree cannot prune
///                     `!=`; the post-gather filter rejects the equal value)
///
/// Open-ended ranges are clamped to the descriptor's domain. Overflow on
/// `literal +/- 1` (e.g. `>= INT64_MIN`, `> INT64_MAX`) is handled
/// explicitly: an empty result is returned when no value can match.
[[nodiscard]] std::vector<IndexWindow> probe_dp_range_tree(
    const DpRangeTreeDescriptor& d,
    CompareOp op,
    int64_t literal);

} // namespace privdex
