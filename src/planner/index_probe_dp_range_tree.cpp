#include "privdex/planner/index_probe_dp_range_tree.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace privdex
{

namespace
{

/// Implied inclusive upper bound of a dp_range_tree descriptor's bin domain.
/// The bin domain extends to a multiple of `bin_width`, which can exceed the
/// catalog's `domain_max` when the column domain doesn't align. The probe is
/// still lossless on values past `domain_max` because no row can carry them.
int64_t effective_domain_max(const DpRangeTreeDescriptor& d)
{
    return d.domain_min + d.num_bins * d.bin_width - 1;
}

bool descriptor_well_formed(const DpRangeTreeDescriptor& d)
{
    if (d.num_bins <= 0 || d.bin_width <= 0) return false;
    if (d.tree_lower.size() != d.tree_upper.size()) return false;
    // Heap layout requires at least node 1 (root). Length is always
    // `2 * next_pow2(num_bins) >= 2`.
    if (d.tree_lower.size() < 2) return false;
    return true;
}

/// Number of leaves N = `next_pow2(num_bins)`. The builder emits `tree_lower` /
/// `tree_upper` of length `2 * N` so this derivation is exact.
int64_t leaf_count(const DpRangeTreeDescriptor& d)
{
    return static_cast<int64_t>(d.tree_lower.size()) / 2;
}

/// Sum of leaf values in `[0, k)` over a heap-layout binary tree whose
/// leaves live at positions `[N, 2N)`. Uses the canonical left-prefix
/// decomposition: walk up from position `N + k`, and whenever the current
/// node is a right child, its left sibling's subtree lies entirely inside
/// the prefix — accumulate it. Touches at most `log2(N) + 1` nodes.
///
/// Special-cased extremes:
///   - `k <= 0`  -> empty prefix, sum is 0.
///   - `k >= N`  -> full prefix, sum is the root `tree[1]`. The walk-up
///     rule alone would step past index 1 and return 0; cover it explicitly.
int64_t canonical_left_prefix_sum(const std::vector<int64_t>& tree,
                                  int64_t N, int64_t k)
{
    if (k <= 0) return 0;
    if (k >= N) return tree[1];
    int64_t res = 0;
    int64_t v = N + k;
    while (v > 1)
    {
        if (v & 1)
        {
            res += tree[static_cast<size_t>(v - 1)];
        }
        v >>= 1;
    }
    return res;
}

} // anonymous namespace

std::vector<IndexWindow> probe_dp_range_tree_point(
    const DpRangeTreeDescriptor& d,
    int64_t value)
{
    return probe_dp_range_tree_range(d, value, value);
}

std::vector<IndexWindow> probe_dp_range_tree_range(
    const DpRangeTreeDescriptor& d,
    int64_t lo,
    int64_t hi)
{
    if (!descriptor_well_formed(d))
    {
        return {};
    }
    if (d.forced_window_rows >= 0)
    {
        // Sensitivity hook: window pinned at the public bound, predicate
        // ignored (see DpRangeTreeDescriptor::forced_window_rows).
        return {IndexWindow{0, d.forced_window_rows}};
    }
    if (lo > hi)
    {
        return {};
    }
    const int64_t dom_max = effective_domain_max(d);
    const int64_t lo_clamped = std::max(lo, d.domain_min);
    const int64_t hi_clamped = std::min(hi, dom_max);
    if (lo_clamped > hi_clamped)
    {
        return {};
    }
    const int64_t i_lo = (lo_clamped - d.domain_min) / d.bin_width;
    const int64_t i_hi = (hi_clamped - d.domain_min) / d.bin_width;
    const int64_t N    = leaf_count(d);

    const int64_t prefix_lo = canonical_left_prefix_sum(d.tree_lower, N, i_lo);
    const int64_t prefix_hi = canonical_left_prefix_sum(d.tree_upper, N,
                                                        i_hi + 1);

    // Noise can pull `prefix_lo` below zero. Payload indices must be
    // non-negative, so clamp; losslessness still holds because the true bin-
    // i_lo start position is in [prefix_lo, prefix_hi] and is itself >= 0.
    //
    // Expectation-mode (what-if) descriptors use the unclamped difference: the
    // size is the count of the window's own bins, [i_lo, i_hi], plus a public pad
    // (nu = 1; see DpRangeTreeDescriptor::expectation_mode). The window is never
    // gathered in what-if pricing.
    const int64_t offset = std::max(prefix_lo, int64_t{0});
    int64_t size = d.expectation_mode ? prefix_hi - prefix_lo
                                      : prefix_hi - offset;
    if (size < 0)
    {
        // Unreachable for built indexes: tree_lower[v] <= count(v) <=
        // tree_upper[v] at every node, so prefix_lo <= count of [0, i_lo) <=
        // count of [0, i_hi + 1) <= prefix_hi.
        size = 0;
    }
    return {IndexWindow{offset, size}};
}

std::vector<IndexWindow> probe_dp_range_tree(const DpRangeTreeDescriptor& d,
                                             CompareOp op,
                                             int64_t literal)
{
    if (!descriptor_well_formed(d))
    {
        return {};
    }
    const int64_t dom_max = effective_domain_max(d);

    switch (op)
    {
    case CompareOp::kEqual:
        return probe_dp_range_tree_point(d, literal);

    case CompareOp::kLess:
    {
        if (literal == std::numeric_limits<int64_t>::min())
        {
            return {};
        }
        return probe_dp_range_tree_range(d, d.domain_min, literal - 1);
    }

    case CompareOp::kLessEqual:
        return probe_dp_range_tree_range(d, d.domain_min, literal);

    case CompareOp::kGreater:
    {
        if (literal == std::numeric_limits<int64_t>::max())
        {
            return {};
        }
        return probe_dp_range_tree_range(d, literal + 1, dom_max);
    }

    case CompareOp::kGreaterEqual:
        return probe_dp_range_tree_range(d, literal, dom_max);

    case CompareOp::kNotEqual:
        // `!=` keeps the full payload window; the post-gather filter drops the
        // matching value.
        return probe_dp_range_tree_range(d, d.domain_min, dom_max);
    }
    return {};
}

} // namespace privdex
