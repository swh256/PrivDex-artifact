#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/planner/index_window.h"

namespace privdex
{

/// How the probe turns the sorted, disjoint logical key intervals of a box
/// into physical payload windows over the noisy one-sided bound trees.
enum class ScanPlannerPolicy
{
    /// Default: the paper's DP-aware scan planning. In each gap between two
    /// logical intervals, cut where UB(x) - LB(y) is smallest over the gap
    /// endpoints and the power-of-two-aligned tree boundaries inside the gap;
    /// read through the gap when no candidate pair is negative.
    kSnap,
    /// The same per-gap rule with the gap endpoints as the only cut positions.
    kEndpoint,
    /// Never cut: one window from LB(first interval) to UB(last interval).
    kMergeAll,
    /// One window per logical interval, no gap decision. Consecutive windows
    /// overlap whenever UB(b_i) > LB(a_{i+1}). For counting only; lowering
    /// refuses it.
    kSplitAll,
};

/// Parses "snap", "endpoint", "merge_all" or "split_all"; nullopt otherwise.
[[nodiscard]] std::optional<ScanPlannerPolicy> parse_scan_planner_policy(
    std::string_view name);

/// The policy's name as parse_scan_planner_policy accepts it.
[[nodiscard]] const char* scan_planner_policy_name(ScanPlannerPolicy policy);

/// Per-column constraint for a hilbert probe.
///
/// `constrained == false` means the column is unconstrained (its whole domain
/// participates); otherwise the inclusive `[lo, hi]` range is one side of the
/// query box.
struct HilbertColumnRange
{
    bool constrained = false;
    int64_t lo = 0;
    int64_t hi = 0;
};

// The small-leading-domain lex enumeration rule (kLexLeadEnumMaxBins,
// lex_leading_enum_bins) lives in catalog.h: the catalog's predicate-match
// prefilter, this probe's lowering caller, and the advisor's candidate
// generation must all share one rule.

/// Probe a hilbert descriptor for a predicate decomposed per indexed column.
///
/// `ordered_ranges` is aligned with `d.ordered_columns`. The probe (1)
/// decomposes the ordered box into disjoint Hilbert key intervals and (2) runs
/// the scan planner `policy` over the one-sided bound trees, translating the
/// resulting fragments into payload windows. Only `d.ordered_columns`
/// constrain the box; a categorical
/// column with a declared vocabulary can be one of them (dict_sorted
/// surrogates over the public domain [0, |vocab|], equality = point range).
/// Predicates on any other column stay behind as secure post-filters.
///
/// The returned windows are lossless supersets: every row whose Hilbert
/// key satisfies the predicate lies inside some window. The post-gather secure
/// filter re-checks the original predicate to drop the false positives
/// introduced by the noisy bounds and the Hilbert false-cover.
///
/// Returns an empty vector when the predicate selects an empty box (no
/// row can match) or when the descriptor is malformed. Under kSplitAll the
/// windows may overlap (see ScanPlannerPolicy); every other policy returns
/// disjoint windows in ascending offset order.
///
/// When `logical_intervals` is non-null it receives the number of disjoint
/// key intervals the box decomposed into (0 on every early return), so an
/// offline tool can report it next to the physical window count.
[[nodiscard]] std::vector<IndexWindow> probe_hilbert(
    const HilbertDescriptor& d,
    const std::vector<HilbertColumnRange>& ordered_ranges,
    ScanPlannerPolicy policy,
    int64_t* logical_intervals = nullptr);

} // namespace privdex
