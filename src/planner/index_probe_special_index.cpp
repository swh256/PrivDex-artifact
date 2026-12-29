#include "privdex/planner/index_probe_special_index.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

namespace privdex
{

namespace
{

int64_t effective_domain_max(const SpecialIndexDescriptor& d)
{
    return d.domain_min + d.num_bins * d.bin_width - 1;
}

bool descriptor_well_formed(const SpecialIndexDescriptor& d)
{
    if (d.num_bins <= 0 || d.bin_width <= 0) return false;
    if (d.bucket_offset.size() != d.bucket_size.size()) return false;
    if (static_cast<int64_t>(d.bucket_offset.size()) != d.num_bins)
    {
        return false;
    }
    return true;
}

std::vector<IndexWindow> merge_windows(std::vector<IndexWindow> windows)
{
    windows.erase(
        std::remove_if(windows.begin(), windows.end(),
                       [](const IndexWindow& w) { return w.second <= 0; }),
        windows.end());
    if (windows.empty()) return {};

    std::sort(windows.begin(), windows.end(),
              [](const IndexWindow& a, const IndexWindow& b) {
                  if (a.first != b.first) return a.first < b.first;
                  return a.second < b.second;
              });

    std::vector<IndexWindow> merged;
    merged.reserve(windows.size());
    int64_t cur_lo = windows[0].first;
    int64_t cur_hi = windows[0].first + windows[0].second;
    for (size_t i = 1; i < windows.size(); ++i)
    {
        const int64_t lo = windows[i].first;
        const int64_t hi = windows[i].first + windows[i].second;
        if (lo <= cur_hi)
        {
            cur_hi = std::max(cur_hi, hi);
            continue;
        }
        merged.emplace_back(cur_lo, cur_hi - cur_lo);
        cur_lo = lo;
        cur_hi = hi;
    }
    merged.emplace_back(cur_lo, cur_hi - cur_lo);
    return merged;
}

std::vector<IndexWindow> windows_in_bin_range(const SpecialIndexDescriptor& d,
                                              int64_t bin_lo,
                                              int64_t bin_hi)
{
    std::vector<IndexWindow> out;
    if (bin_lo > bin_hi) return out;
    if (d.expectation_mode)
    {
        // What-if descriptor (unclamped prefixes): bins [bin_lo, bin_hi] span
        // the single window [L_lo, U_hi), priced at its full size; only the
        // start is floored at 0, as the IDX1 expectation probe does. The size
        // is the bin-set count plus a public pad, independent of every row
        // outside [bin_lo, bin_hi].
        const int64_t lo = d.bucket_offset[static_cast<size_t>(bin_lo)];
        const int64_t hi = d.bucket_offset[static_cast<size_t>(bin_hi)]
                           + d.bucket_size[static_cast<size_t>(bin_hi)];
        out.emplace_back(std::max<int64_t>(lo, 0), hi - lo);
        return out;
    }
    out.reserve(static_cast<size_t>(bin_hi - bin_lo + 1));
    for (int64_t i = bin_lo; i <= bin_hi; ++i)
    {
        const size_t idx = static_cast<size_t>(i);
        out.emplace_back(d.bucket_offset[idx], d.bucket_size[idx]);
    }
    return merge_windows(std::move(out));
}

} // anonymous namespace

std::vector<IndexWindow> probe_special_index_point(
    const SpecialIndexDescriptor& d,
    int64_t value)
{
    if (d.forced_window_rows >= 0) return {IndexWindow{0, d.forced_window_rows}};
    if (!descriptor_well_formed(d)) return {};
    if (value < d.domain_min || value > effective_domain_max(d))
    {
        return {};
    }
    const int64_t i = (value - d.domain_min) / d.bin_width;
    if (d.expectation_mode) return windows_in_bin_range(d, i, i);
    return {IndexWindow{d.bucket_offset[static_cast<size_t>(i)],
                        d.bucket_size[static_cast<size_t>(i)]}};
}

std::vector<IndexWindow> probe_special_index_range(
    const SpecialIndexDescriptor& d,
    int64_t lo,
    int64_t hi)
{
    if (d.forced_window_rows >= 0) return {IndexWindow{0, d.forced_window_rows}};
    if (!descriptor_well_formed(d)) return {};
    if (lo > hi) return {};

    const int64_t dom_max = effective_domain_max(d);
    const int64_t lo_clamped = std::max(lo, d.domain_min);
    const int64_t hi_clamped = std::min(hi, dom_max);
    if (lo_clamped > hi_clamped)
    {
        return {};
    }

    const int64_t bin_lo = (lo_clamped - d.domain_min) / d.bin_width;
    const int64_t bin_hi = (hi_clamped - d.domain_min) / d.bin_width;
    return windows_in_bin_range(d, bin_lo, bin_hi);
}

std::vector<IndexWindow> probe_special_index(
    const SpecialIndexDescriptor& d,
    CompareOp op,
    int64_t literal)
{
    // Sensitivity hook (see SpecialIndexDescriptor::forced_window_rows).
    if (d.forced_window_rows >= 0) return {IndexWindow{0, d.forced_window_rows}};
    if (!descriptor_well_formed(d)) return {};
    const int64_t dom_max = effective_domain_max(d);

    switch (op)
    {
    case CompareOp::kEqual:
        return probe_special_index_point(d, literal);

    case CompareOp::kLess:
        if (literal == std::numeric_limits<int64_t>::min())
        {
            return {};
        }
        return probe_special_index_range(d, d.domain_min, literal - 1);

    case CompareOp::kLessEqual:
        return probe_special_index_range(d, d.domain_min, literal);

    case CompareOp::kGreater:
        if (literal == std::numeric_limits<int64_t>::max())
        {
            return {};
        }
        return probe_special_index_range(d, literal + 1, dom_max);

    case CompareOp::kGreaterEqual:
        return probe_special_index_range(d, literal, dom_max);

    case CompareOp::kNotEqual:
        return probe_special_index_range(d, d.domain_min, dom_max);
    }
    return {};
}

} // namespace privdex
