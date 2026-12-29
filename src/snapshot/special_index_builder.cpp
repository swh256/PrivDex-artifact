#include "privdex/snapshot/special_index_builder.h"

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <string>
#include <vector>

#include "privdex/dp/laplace.h"

namespace privdex
{

namespace
{

void secure_zero(void* p, size_t n)
{
    volatile unsigned char* vp = static_cast<volatile unsigned char*>(p);
    while (n--) *vp++ = 0;
}

void secure_zero_vec(std::vector<int64_t>& v)
{
    if (!v.empty())
    {
        secure_zero(v.data(), v.size() * sizeof(int64_t));
    }
}

int64_t clamp_to_payload(int64_t v, int64_t row_count)
{
    if (v < 0) return 0;
    if (v > row_count) return row_count;
    return v;
}

} // anonymous namespace

bool build_special_index(const SpecialIndexBuilderInput& in,
                            const std::string& base_column_name,
                            SpecialIndexBuilderOutput& out,
                            std::string& error_out)
{
    if (in.base_columns == nullptr)
    {
        error_out = "special_index: base_columns must not be null";
        return false;
    }
    const auto& cols = *in.base_columns;
    const size_t C = cols.size();
    if (C == 0)
    {
        error_out = "special_index: base_columns is empty";
        return false;
    }
    if (in.indexed_column >= C)
    {
        error_out = "special_index: indexed_column "
                    + std::to_string(in.indexed_column)
                    + " out of range [0, " + std::to_string(C) + ")";
        return false;
    }
    if (in.bin_width <= 0)
    {
        error_out = "special_index: bin_width must be > 0";
        return false;
    }
    if (in.domain_min > in.domain_max)
    {
        error_out = "special_index: domain_min ("
                    + std::to_string(in.domain_min)
                    + ") must be <= domain_max ("
                    + std::to_string(in.domain_max) + ")";
        return false;
    }
    if (base_column_name.empty())
    {
        error_out = "special_index: base_column_name must not be empty";
        return false;
    }
    if (!(in.epsilon > 0.0))
    {
        error_out = "special_index: epsilon must be > 0";
        return false;
    }
    if (!(in.delta > 0.0 && in.delta < 1.0))
    {
        error_out = "special_index: delta must be in (0, 1)";
        return false;
    }

    const size_t R = cols[0].size();
    for (size_t c = 1; c < C; ++c)
    {
        if (cols[c].size() != R)
        {
            error_out = "special_index: base_columns["
                        + std::to_string(c) + "] has row count "
                        + std::to_string(cols[c].size()) + ", expected "
                        + std::to_string(R);
            return false;
        }
    }

    const int64_t domain_size = in.domain_max - in.domain_min + 1;
    const int64_t num_bins = (domain_size + in.bin_width - 1) / in.bin_width;
    if (num_bins <= 0)
    {
        error_out = "special_index: derived num_bins must be > 0";
        return false;
    }

    const auto& key_col = cols[in.indexed_column];
    for (size_t r = 0; r < R; ++r)
    {
        const int64_t v = key_col[r];
        if (v < in.domain_min || v > in.domain_max)
        {
            error_out = "special_index: row " + std::to_string(r)
                        + " has indexed value " + std::to_string(v)
                        + " outside [" + std::to_string(in.domain_min)
                        + ", " + std::to_string(in.domain_max) + "]";
            return false;
        }
    }

    std::vector<int64_t> perm(R);
    std::iota(perm.begin(), perm.end(), int64_t{0});
    std::stable_sort(perm.begin(), perm.end(),
        [&key_col](int64_t a, int64_t b) {
            return key_col[static_cast<size_t>(a)]
                 < key_col[static_cast<size_t>(b)];
        });

    std::vector<int64_t> true_hist(static_cast<size_t>(num_bins), 0);
    for (int64_t rid : perm)
    {
        const int64_t v = key_col[static_cast<size_t>(rid)];
        const int64_t i = (v - in.domain_min) / in.bin_width;
        ++true_hist[static_cast<size_t>(i)];
    }

    // Bounded-DP budget split (SPECIAL Definition 5.1): the DP release is the
    // bounding histogram pair {h+, h-}. Under replacement adjacency each
    // histogram has L1 sensitivity 2 (one bin -1, another +1), so the pair's
    // overall sensitivity is 4 and every per-bin one-sided draw gets eps/4,
    // delta/4. The CFC intervals below are deterministic post-processing
    // (prefix sums) of the released pair and consume no extra budget.
    const double bin_eps   = in.epsilon / 4.0;
    const double bin_delta = in.delta / 4.0;
    if (in.deterministic_expectation)
    {
        // What-if pricing: each draw replaced by its location, no per-bin
        // truncation and no payload clamp, so window [a, b] has size
        // sum_{a..b} c_k + (a + b + 1) * pad -- a bin-set count plus a public
        // pad, the locality the selection sensitivity needs (one row moves
        // only the windows of its own bin; see
        // SpecialIndexDescriptor::expectation_mode). Offsets may go negative.
        const int64_t pos = privdex::dp::lap_pos_mu(bin_eps, bin_delta);
        const int64_t neg = privdex::dp::lap_neg_mu(bin_eps, bin_delta);
        std::vector<int64_t> bucket_offset(static_cast<size_t>(num_bins), 0);
        std::vector<int64_t> bucket_size(static_cast<size_t>(num_bins), 0);
        int64_t lower_prefix = 0;
        int64_t upper_prefix = 0;
        for (size_t i = 0; i < static_cast<size_t>(num_bins); ++i)
        {
            upper_prefix += true_hist[i] + pos;
            bucket_offset[i] = lower_prefix;
            bucket_size[i] = upper_prefix - lower_prefix;
            lower_prefix += true_hist[i] + neg;
        }
        out.payload = std::move(perm);
        out.descriptor.base_column = base_column_name;
        out.descriptor.bin_width = in.bin_width;
        out.descriptor.domain_min = in.domain_min;
        out.descriptor.num_bins = num_bins;
        out.descriptor.bucket_offset = std::move(bucket_offset);
        out.descriptor.bucket_size = std::move(bucket_size);
        out.descriptor.epsilon = in.epsilon;
        out.descriptor.delta = in.delta;
        out.descriptor.expectation_mode = true;
        secure_zero_vec(true_hist);
        return true;
    }
    std::vector<int64_t> noisy_upper(static_cast<size_t>(num_bins), 0);
    std::vector<int64_t> noisy_lower(static_cast<size_t>(num_bins), 0);
    for (size_t i = 0; i < static_cast<size_t>(num_bins); ++i)
    {
        noisy_upper[i] =
            true_hist[i] + privdex::dp::sample_lap_pos(bin_eps, bin_delta);
        noisy_lower[i] = std::max<int64_t>(
            0, true_hist[i] + privdex::dp::sample_lap_neg(bin_eps, bin_delta));
    }

    // CFC intervals (SPECIAL Definition 5.1): hi_i = min(|D|, sum_{k<=i} c_k+) and
    // lo_1 = 0, lo_i = sum_{k<i} max(0, c_k-); noisy_lower is already clamped
    // per bin so lower_prefix accumulates max(0, c_k-).
    std::vector<int64_t> bucket_offset(static_cast<size_t>(num_bins), 0);
    std::vector<int64_t> bucket_size(static_cast<size_t>(num_bins), 0);
    int64_t lower_prefix = 0;
    int64_t upper_prefix = 0;
    const int64_t row_count = static_cast<int64_t>(R);
    for (size_t i = 0; i < static_cast<size_t>(num_bins); ++i)
    {
        // lower_prefix is the noisy lower bound on rows in bins [0, i); at
        // i == 0 it is still its 0 initializer, so no special case is needed.
        const int64_t lo = lower_prefix;
        upper_prefix += noisy_upper[i];
        const int64_t off = clamp_to_payload(lo, row_count);
        const int64_t hi = clamp_to_payload(upper_prefix, row_count);
        bucket_offset[i] = off;
        bucket_size[i] = std::max<int64_t>(0, hi - off);
        lower_prefix += noisy_lower[i];
    }

    out.payload = std::move(perm);
    out.descriptor.base_column = base_column_name;
    out.descriptor.bin_width = in.bin_width;
    out.descriptor.domain_min = in.domain_min;
    out.descriptor.num_bins = num_bins;
    out.descriptor.bucket_offset = std::move(bucket_offset);
    out.descriptor.bucket_size = std::move(bucket_size);
    out.descriptor.epsilon = in.epsilon;
    out.descriptor.delta = in.delta;

    secure_zero_vec(true_hist);
    secure_zero_vec(noisy_upper);
    secure_zero_vec(noisy_lower);

    return true;
}

} // namespace privdex
