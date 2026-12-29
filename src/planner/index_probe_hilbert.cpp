#include "privdex/planner/index_probe_hilbert.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "privdex/index/hilbert_curve.h"

namespace privdex
{

namespace
{

/// Sum of leaf values in `[0, k)` over a heap-layout binary tree whose leaves
/// live at `[N, 2N)`, using the canonical left-prefix decomposition. Identical
/// to the dp_range_tree probe helper.
int64_t canonical_left_prefix_sum(const int64_t* tree, int64_t N, int64_t k)
{
    if (k <= 0) return 0;
    if (k >= N) return tree[1];
    int64_t res = 0;
    int64_t v = N + k;
    while (v > 1)
    {
        if (v & 1)
        {
            res += tree[v - 1];
        }
        v >>= 1;
    }
    return res;
}

bool descriptor_well_formed(const HilbertDescriptor& d, int64_t& cells_out)
{
    const size_t dim = d.ordered_columns.size();
    if (dim == 0) return false;
    // Bound hilbert_bits before multiplying: a large value would wrap the
    // signed product past the `> 61` guard and then feed `1 << total_bits`
    // (UB). The upper limit is 61, not 62, because `2 * cells` must not
    // overflow int64 either — that caps a single valid cell count at 2^61.
    if (d.hilbert_bits < 0 || d.hilbert_bits > 61) return false;
    const int64_t total_bits = d.hilbert_bits * static_cast<int64_t>(dim);
    if (total_bits > 61) return false;
    const int64_t cells = int64_t{1} << total_bits;
    if (d.tree_len != 2 * cells) return false;
    if (static_cast<int64_t>(d.tree_lower.size()) != d.tree_len) return false;
    if (d.tree_lower.size() != d.tree_upper.size()) return false;
    if (d.ordered_bin_widths.size() != dim) return false;
    if (d.ordered_domain_min.size() != dim) return false;
    if (d.row_count < 0) return false;
    cells_out = cells;
    return true;
}

/// Candidate cut points inside the gap `[lo, hi]` (Hilbert keys). Always
/// includes the endpoints; with snapping enabled it adds power-of-two-aligned
/// interior boundaries (coarsest first, capped) — the public tree boundaries the
/// canonical decomposition exposes — so the planner can cut where the noisy
/// bounds happen to be tightest. Without snapping only {lo, hi} are returned.
/// The paper's scan planning section gives both rules.
std::vector<int64_t> gap_candidates(int64_t lo, int64_t hi, int64_t cells,
                                    bool enable_snapping)
{
    std::vector<int64_t> cs;
    cs.push_back(lo);
    cs.push_back(hi);
    if (enable_snapping && hi - lo > 1)
    {
        constexpr int kMaxCandidates = 32;
        for (int64_t stride = cells;
             stride >= 1 && static_cast<int>(cs.size()) < kMaxCandidates;
             stride >>= 1)
        {
            int64_t x = ((lo / stride) + 1) * stride;
            for (; x < hi && static_cast<int>(cs.size()) < kMaxCandidates;
                 x += stride)
            {
                cs.push_back(x);
            }
        }
    }
    std::sort(cs.begin(), cs.end());
    cs.erase(std::unique(cs.begin(), cs.end()), cs.end());
    return cs;
}

} // anonymous namespace

std::optional<ScanPlannerPolicy> parse_scan_planner_policy(std::string_view name)
{
    if (name == "snap") return ScanPlannerPolicy::kSnap;
    if (name == "endpoint") return ScanPlannerPolicy::kEndpoint;
    if (name == "merge_all") return ScanPlannerPolicy::kMergeAll;
    if (name == "split_all") return ScanPlannerPolicy::kSplitAll;
    return std::nullopt;
}

const char* scan_planner_policy_name(ScanPlannerPolicy policy)
{
    switch (policy)
    {
    case ScanPlannerPolicy::kSnap: return "snap";
    case ScanPlannerPolicy::kEndpoint: return "endpoint";
    case ScanPlannerPolicy::kMergeAll: return "merge_all";
    case ScanPlannerPolicy::kSplitAll: return "split_all";
    }
    return "?";
}

std::vector<IndexWindow> probe_hilbert(
    const HilbertDescriptor& d,
    const std::vector<HilbertColumnRange>& ordered_ranges,
    ScanPlannerPolicy policy,
    int64_t* logical_intervals)
{
    if (logical_intervals != nullptr)
    {
        *logical_intervals = 0;
    }
    int64_t cells = 0;
    if (!descriptor_well_formed(d, cells))
    {
        return {};
    }
    if (d.forced_window_rows >= 0)
    {
        // Sensitivity hook: window pinned at the public bound, predicate
        // ignored (see DpRangeTreeDescriptor::forced_window_rows).
        return {IndexWindow{0, d.forced_window_rows}};
    }
    const size_t dim = d.ordered_columns.size();
    if (ordered_ranges.size() != dim)
    {
        return {};
    }
    const int64_t side = (d.hilbert_bits > 0) ? (int64_t{1} << d.hilbert_bits)
                                              : 1;

    // ----- 1. Ordered box -> per-dimension bin ranges. -------------------
    std::vector<int64_t> bin_lo(dim, 0);
    std::vector<int64_t> bin_hi(dim, 0);
    for (size_t j = 0; j < dim; ++j)
    {
        const int64_t dmin = d.ordered_domain_min[j];
        const int64_t w = d.ordered_bin_widths[j];
        const int64_t grid_max_value = dmin + side * w - 1;
        if (!ordered_ranges[j].constrained)
        {
            bin_lo[j] = 0;
            bin_hi[j] = side - 1;
            continue;
        }
        const int64_t vlo = std::max(ordered_ranges[j].lo, dmin);
        const int64_t vhi = std::min(ordered_ranges[j].hi, grid_max_value);
        if (vlo > vhi)
        {
            return {};  // empty box on this dimension -> no rows match
        }
        bin_lo[j] = std::max(int64_t{0}, (vlo - dmin) / w);
        bin_hi[j] = std::min(side - 1, (vhi - dmin) / w);
        if (bin_lo[j] > bin_hi[j])
        {
            return {};
        }
    }

    // ----- 2. Enumerate box cells -> sorted key intervals. ---------------
    // The only linearization-dependent step: cells map to Hilbert ranks or —
    // for kLex — to the bit concatenation of the bin coordinates with
    // ordered_columns[0] leading. Interval merging below then recovers the
    // lex contiguity (a leading-column range collapses to one interval).
    const bool lex = (d.linearization == HilbertLinearization::kLex);
    std::vector<uint64_t> keys;
    {
        std::vector<uint64_t> coords(dim, 0);
        std::vector<int64_t> idx = bin_lo;
        bool done = false;
        while (!done)
        {
            for (size_t j = 0; j < dim; ++j)
            {
                coords[j] = static_cast<uint64_t>(idx[j]);
            }
            uint64_t key = 0;
            if (lex)
            {
                for (size_t j = 0; j < dim; ++j)
                {
                    key = (key << d.hilbert_bits) | coords[j];
                }
            }
            else
            {
                key = hilbert_encode(d.hilbert_bits, coords);
            }
            keys.push_back(key);
            // Odometer increment over the box.
            size_t j = 0;
            for (; j < dim; ++j)
            {
                if (++idx[j] <= bin_hi[j]) break;
                idx[j] = bin_lo[j];
            }
            if (j == dim) done = true;
        }
    }
    if (keys.empty())
    {
        return {};
    }
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());

    // Merge consecutive keys into half-open intervals [a_i, b_i).
    std::vector<std::pair<int64_t, int64_t>> intervals;
    {
        int64_t run_lo = static_cast<int64_t>(keys[0]);
        int64_t prev = run_lo;
        for (size_t i = 1; i < keys.size(); ++i)
        {
            const int64_t k = static_cast<int64_t>(keys[i]);
            if (k == prev + 1)
            {
                prev = k;
                continue;
            }
            intervals.emplace_back(run_lo, prev + 1);
            run_lo = k;
            prev = k;
        }
        intervals.emplace_back(run_lo, prev + 1);
    }
    if (logical_intervals != nullptr)
    {
        *logical_intervals = static_cast<int64_t>(intervals.size());
    }

    // ----- 3. Scan planner `policy` over the single one-sided bound tree
    // pair. ----------------------------------------------------------------
    const int64_t N = cells;
    const int64_t m = static_cast<int64_t>(intervals.size());
    const int64_t* lower = d.tree_lower.data();
    const int64_t* upper = d.tree_upper.data();

    auto lb = [&](int64_t v) {
        return canonical_left_prefix_sum(lower, N, v);
    };
    auto ub = [&](int64_t v) {
        return canonical_left_prefix_sum(upper, N, v);
    };
    auto clamp = [&](int64_t v) {
        // Expectation-mode (what-if) descriptors skip the payload clamp, so that
        // every window size is an exact prefix difference (nu = 1; see
        // DpRangeTreeDescriptor::expectation_mode). Nothing is gathered in
        // what-if pricing.
        if (d.expectation_mode)
        {
            return v;
        }
        return std::max(int64_t{0}, std::min(v, d.row_count));
    };

    std::vector<IndexWindow> windows;
    if (policy == ScanPlannerPolicy::kSplitAll)
    {
        for (const auto& [a, b] : intervals)
        {
            const int64_t ws = clamp(lb(a));
            const int64_t we = clamp(ub(b));
            if (we > ws)
            {
                windows.emplace_back(ws, we - ws);
            }
        }
        return windows;
    }
    if (policy == ScanPlannerPolicy::kMergeAll)
    {
        const int64_t ms = clamp(lb(intervals.front().first));
        const int64_t me = clamp(ub(intervals.back().second));
        if (me > ms)
        {
            windows.emplace_back(ms, me - ms);
        }
        return windows;
    }
    int64_t s = clamp(lb(intervals[0].first));
    int64_t e = clamp(ub(intervals[0].second));
    for (int64_t i = 0; i + 1 < m; ++i)
    {
        const int64_t gap_lo = intervals[static_cast<size_t>(i)].second;
        const int64_t gap_hi = intervals[static_cast<size_t>(i + 1)].first;
        const auto cands = gap_candidates(gap_lo, gap_hi, cells,
                                          policy == ScanPlannerPolicy::kSnap);
        // Minimize UB(x) - LB(y) over x <= y in the candidate set. A
        // negative minimum means a clean stretch separates the kept
        // intervals, so we cut there; otherwise we read through the gap.
        int64_t best_delta = std::numeric_limits<int64_t>::max();
        int64_t best_x = gap_lo;
        int64_t best_y = gap_hi;
        int64_t min_ub = std::numeric_limits<int64_t>::max();
        int64_t min_ub_x = gap_lo;
        for (int64_t x : cands)
        {
            const int64_t ux = ub(x);
            if (ux < min_ub)
            {
                min_ub = ux;
                min_ub_x = x;
            }
            const int64_t delta = min_ub - lb(x);
            if (delta < best_delta)
            {
                best_delta = delta;
                best_x = min_ub_x;
                best_y = x;
            }
        }
        if (best_delta < 0)
        {
            const int64_t close = clamp(ub(best_x));
            if (close > s)
            {
                windows.emplace_back(s, close - s);
            }
            s = clamp(lb(best_y));
        }
        e = clamp(ub(intervals[static_cast<size_t>(i + 1)].second));
    }
    if (e > s)
    {
        windows.emplace_back(s, e - s);
    }

    return windows;
}

} // namespace privdex
