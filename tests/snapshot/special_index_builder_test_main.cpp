// privdex_special_index_builder_test
//
// Verification of the SPECIAL index builder, the baseline index of the
// experiments. The test focuses on the index contract: stable sorted row_id
// payload, noisy-CDF windows that enclose true bin positions, overlapping
// windows being allowed, determinism under a fixed DP seed, the deployed draw
// order (noisy replay), the what-if expectation mode, and basic input
// validation.

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "privdex/dp/laplace.h"
#include "privdex/planner/index_probe_special_index.h"
#include "privdex/snapshot/special_index_builder.h"

using privdex::SpecialIndexBuilderInput;
using privdex::SpecialIndexBuilderOutput;
using privdex::build_special_index;

namespace
{

int g_failures = 0;

#define REQUIRE(cond, label) \
    do { \
        if (!(cond)) { \
            std::cerr << "FAIL [" << (label) << "] at " << __FILE__ \
                      << ":" << __LINE__ << ": " #cond "\n"; \
            ++g_failures; \
        } \
    } while (0)

struct Fixture
{
    std::vector<std::vector<int64_t>> base_columns = {
        {0, 5, 9, 3,
         10, 15, 19,
         20, 22, 25, 28, 29},
    };
    int64_t domain_min = 0;
    int64_t domain_max = 29;
    int64_t bin_width = 10;
    double epsilon = 1.0;
    double delta = 1e-5;

    SpecialIndexBuilderInput make_input() const
    {
        SpecialIndexBuilderInput in;
        in.base_columns = &base_columns;
        in.indexed_column = 0;
        in.domain_min = domain_min;
        in.domain_max = domain_max;
        in.bin_width = bin_width;
        in.epsilon = epsilon;
        in.delta = delta;
        return in;
    }
};

void test_payload_and_windows()
{
    Fixture f;
    privdex::dp::seed_dp_sampler(0xCAFEULL);
    SpecialIndexBuilderOutput out;
    std::string err;
    REQUIRE(build_special_index(f.make_input(), "v", out, err),
            "build.ok");
    REQUIRE(err.empty(), "build.no_err");

    const auto& d = out.descriptor;
    REQUIRE(d.base_column == "v", "descriptor.base_column");
    REQUIRE(d.bin_width == 10, "descriptor.bin_width");
    REQUIRE(d.domain_min == 0, "descriptor.domain_min");
    REQUIRE(d.num_bins == 3, "descriptor.num_bins");

    const int64_t R = static_cast<int64_t>(f.base_columns[0].size());
    REQUIRE(static_cast<int64_t>(out.payload.size()) == R, "payload.length");
    std::vector<int> seen(static_cast<size_t>(R), 0);
    for (int64_t rid : out.payload)
    {
        REQUIRE(rid >= 0 && rid < R, "payload.id_in_range");
        REQUIRE(seen[static_cast<size_t>(rid)] == 0, "payload.unique");
        seen[static_cast<size_t>(rid)] = 1;
    }
    for (size_t i = 1; i < out.payload.size(); ++i)
    {
        const int64_t prev = f.base_columns[0][
            static_cast<size_t>(out.payload[i - 1])];
        const int64_t cur = f.base_columns[0][
            static_cast<size_t>(out.payload[i])];
        REQUIRE(prev <= cur, "payload.sorted");
    }

    REQUIRE(static_cast<int64_t>(d.bucket_offset.size()) == d.num_bins,
            "descriptor.offset.length");
    REQUIRE(static_cast<int64_t>(d.bucket_size.size()) == d.num_bins,
            "descriptor.size.length");

    // True bin windows in the sorted payload are [0,4), [4,7), [7,12).
    // SPECIAL noisy CDF windows must enclose each true window.
    const std::vector<int64_t> true_lo = {0, 4, 7};
    const std::vector<int64_t> true_hi = {4, 7, 12};
    for (size_t i = 0; i < true_lo.size(); ++i)
    {
        const int64_t lo = d.bucket_offset[i];
        const int64_t hi = d.bucket_offset[i] + d.bucket_size[i];
        REQUIRE(lo <= true_lo[i], "window.lo_encloses_true");
        REQUIRE(hi >= true_hi[i], "window.hi_encloses_true");
        REQUIRE(lo >= 0, "window.lo_nonnegative");
        REQUIRE(hi <= R, "window.hi_in_payload");
    }
}

void test_determinism()
{
    Fixture f;
    privdex::dp::seed_dp_sampler(0xBEEFULL);
    SpecialIndexBuilderOutput a;
    std::string err_a;
    REQUIRE(build_special_index(f.make_input(), "v", a, err_a),
            "determinism.first");

    privdex::dp::seed_dp_sampler(0xBEEFULL);
    SpecialIndexBuilderOutput b;
    std::string err_b;
    REQUIRE(build_special_index(f.make_input(), "v", b, err_b),
            "determinism.second");

    REQUIRE(a.payload == b.payload, "determinism.payload");
    REQUIRE(a.descriptor.bucket_offset == b.descriptor.bucket_offset,
            "determinism.offset");
    REQUIRE(a.descriptor.bucket_size == b.descriptor.bucket_size,
            "determinism.size");
}

// The deployed noisy path, replayed draw by draw: per bin one sample_lap_pos
// for the upper count, then one sample_lap_neg for the lower count truncated
// at 0, then the payload clamps. Pins the draw order and count, so a seed
// always gives the same SPECIAL index.
void test_noisy_replay()
{
    // Bins far above the noise pad, so offsets and sizes land strictly inside
    // the payload and a swapped, split or extra draw changes them.
    const std::vector<int64_t> counts = {400, 350, 420};
    std::vector<std::vector<int64_t>> cols(1);
    for (int64_t v = 0; v < 3; ++v)
    {
        for (int64_t k = 0; k < counts[static_cast<size_t>(v)]; ++k) cols[0].push_back(v * 10);
    }
    Fixture f;
    f.epsilon = 4.0;
    SpecialIndexBuilderInput in = f.make_input();
    in.base_columns = &cols;
    privdex::dp::seed_dp_sampler(0x5EC1A1ULL);
    SpecialIndexBuilderOutput out;
    std::string err;
    REQUIRE(build_special_index(in, "v", out, err), "replay.build");
    const int64_t R = static_cast<int64_t>(cols[0].size());
    REQUIRE(out.descriptor.bucket_offset[1] > 0 && out.descriptor.bucket_offset[2] < R,
            "replay.precondition_offsets_inside_payload");
    REQUIRE(out.descriptor.bucket_offset[1] + out.descriptor.bucket_size[1] < R,
            "replay.precondition_size_not_clamped");

    privdex::dp::seed_dp_sampler(0x5EC1A1ULL);
    int64_t lower_prefix = 0;
    int64_t upper_prefix = 0;
    for (size_t i = 0; i < counts.size(); ++i)
    {
        const int64_t up = counts[i] + privdex::dp::sample_lap_pos(f.epsilon / 4.0, f.delta / 4.0);
        const int64_t lo = std::max<int64_t>(
            0, counts[i] + privdex::dp::sample_lap_neg(f.epsilon / 4.0, f.delta / 4.0));
        upper_prefix += up;
        const int64_t off = std::clamp<int64_t>(lower_prefix, 0, R);
        const int64_t hi = std::clamp<int64_t>(upper_prefix, 0, R);
        REQUIRE(out.descriptor.bucket_offset[i] == off, "replay.offset");
        REQUIRE(out.descriptor.bucket_size[i] == std::max<int64_t>(0, hi - off), "replay.size");
        lower_prefix += lo;
    }
    REQUIRE(!out.descriptor.expectation_mode, "replay.not_expectation_mode");
}

// What-if expectation mode (advisor pricing only): every per-bin draw is its
// location, lap_pos_mu / lap_neg_mu, and nothing is truncated or clamped, so a
// window's size is the bin-set count plus a public pad -- the same convention
// as the IDX1 and IDX2 what-if trees. The fixture puts sparse bins (c < mu)
// before dense ones, where per-bin truncation or a prefix clamp would differ.
void test_expectation_mode()
{
    std::vector<std::vector<int64_t>> cols(1);
    const std::vector<int64_t> counts = {1, 9, 2, 20};
    for (int64_t v = 0; v < 4; ++v)
    {
        for (int64_t k = 0; k < counts[static_cast<size_t>(v)]; ++k) cols[0].push_back(v);
    }
    SpecialIndexBuilderInput in;
    in.base_columns = &cols;
    in.domain_min = 0;
    in.domain_max = 3;
    in.bin_width = 1;
    in.epsilon = 16.0;
    in.delta = 1e-5;
    in.deterministic_expectation = true;

    const int64_t mu_pos = privdex::dp::lap_pos_mu(in.epsilon / 4.0, in.delta / 4.0);
    const int64_t mu_neg = privdex::dp::lap_neg_mu(in.epsilon / 4.0, in.delta / 4.0);
    REQUIRE(counts[0] + mu_neg < 0, "expectation.precondition_sparse_bin_below_pad");

    // Sentinel: a low-epsilon draw sequence, distinct from the sequence one
    // stray draw later, must be unchanged by the expectation build.
    auto draws = []()
    {
        std::vector<int64_t> d;
        for (int k = 0; k < 8; ++k) d.push_back(privdex::dp::sample_lap_pos(0.05, 1e-6));
        return d;
    };
    privdex::dp::seed_dp_sampler(0xE11ULL);
    const std::vector<int64_t> clean = draws();
    privdex::dp::seed_dp_sampler(0xE11ULL);
    (void)privdex::dp::sample_lap_neg(0.05, 1e-6);
    REQUIRE(draws() != clean, "expectation.precondition_sentinel_detects_a_stray_draw");
    privdex::dp::seed_dp_sampler(0xE11ULL);
    SpecialIndexBuilderOutput out;
    std::string err;
    REQUIRE(build_special_index(in, "v", out, err), "expectation.build");
    REQUIRE(draws() == clean, "expectation.draws_nothing_from_the_sampler");

    const auto& d = out.descriptor;
    REQUIRE(d.expectation_mode, "expectation.flag");
    int64_t lower_prefix = 0;
    int64_t upper_prefix = 0;
    for (size_t i = 0; i < counts.size(); ++i)
    {
        upper_prefix += counts[i] + mu_pos;
        REQUIRE(d.bucket_offset[i] == lower_prefix, "expectation.offset_unclamped");
        REQUIRE(d.bucket_size[i] == upper_prefix - lower_prefix, "expectation.size_unclamped");
        lower_prefix += counts[i] + mu_neg;
    }
    REQUIRE(d.bucket_offset[1] < 0, "expectation.negative_offset_kept");
    REQUIRE(d.bucket_offset[3] + d.bucket_size[3] > static_cast<int64_t>(cols[0].size()),
            "expectation.upper_prefix_not_clamped_to_rows");
}

// The property a flat bucket-join side relies on: on a real (noisy)
// descriptor, a range probe's windows cover every payload position whose key
// lies in the range, are pairwise disjoint and stay inside [0, R]; per-bin
// windows are monotone and consecutive ones touch. Checked over many seeds on
// dense, sparse (counts below the pad) and skewed histograms.
void test_range_probe_lossless()
{
    const std::vector<std::vector<int64_t>> shapes = {
        {300, 280, 310, 295, 305, 290},  // dense
        {1, 0, 3, 2, 0, 1},              // sparse: counts below the pad
        {500, 0, 0, 1, 0, 0},            // one-hot skew
    };
    int checked = 0;
    for (const auto& counts : shapes)
    {
        std::vector<std::vector<int64_t>> cols(1);
        for (size_t b = 0; b < counts.size(); ++b)
        {
            for (int64_t k = 0; k < counts[b]; ++k)
            {
                cols[0].push_back(static_cast<int64_t>(b) * 4 + k % 4);
            }
        }
        const int64_t R = static_cast<int64_t>(cols[0].size());
        SpecialIndexBuilderInput in;
        in.base_columns = &cols;
        in.domain_min = 0;
        in.domain_max = static_cast<int64_t>(counts.size()) * 4 - 1;
        in.bin_width = 4;
        in.epsilon = 2.0;
        in.delta = 1e-8;
        for (uint64_t seed = 1; seed <= 60; ++seed)
        {
            privdex::dp::seed_dp_sampler(seed * 7919);
            SpecialIndexBuilderOutput out;
            std::string err;
            REQUIRE(build_special_index(in, "v", out, err), "lossless.build");
            const auto& d = out.descriptor;
            for (int64_t i = 0; i + 1 < d.num_bins; ++i)
            {
                const auto u = static_cast<size_t>(i);
                REQUIRE(d.bucket_offset[u] <= d.bucket_offset[u + 1], "lossless.offsets_monotone");
                REQUIRE(d.bucket_offset[u + 1] <= d.bucket_offset[u] + d.bucket_size[u],
                        "lossless.consecutive_windows_touch");
            }
            // Sorted keys of the payload, position by position.
            std::vector<int64_t> keys;
            for (const int64_t rid : out.payload) keys.push_back(cols[0][static_cast<size_t>(rid)]);
            for (int64_t lo = 0; lo <= in.domain_max; lo += 3)
            {
                for (int64_t hi = lo; hi <= in.domain_max; hi += 5)
                {
                    const auto ws = privdex::probe_special_index_range(d, lo, hi);
                    std::vector<int> hit(static_cast<size_t>(R), 0);
                    for (const auto& [off, size] : ws)
                    {
                        REQUIRE(off >= 0 && size > 0 && off + size <= R, "lossless.in_payload");
                        for (int64_t p = off; p < off + size && p < R; ++p)
                        {
                            ++hit[static_cast<size_t>(p)];
                        }
                    }
                    for (int64_t p = 0; p < R; ++p)
                    {
                        const auto u = static_cast<size_t>(p);
                        REQUIRE(hit[u] <= 1, "lossless.windows_disjoint");
                        const int64_t bin_lo = (lo / 4) * 4;
                        const int64_t bin_hi = (hi / 4) * 4 + 3;
                        if (keys[u] >= bin_lo && keys[u] <= bin_hi)
                        {
                            REQUIRE(hit[u] == 1, "lossless.covers_every_row_of_the_bins");
                        }
                    }
                    ++checked;
                }
            }
        }
    }
    REQUIRE(checked > 1000, "lossless.precondition_enough_probes");
}

void test_validation_errors()
{
    Fixture f;
    SpecialIndexBuilderOutput out;

    {
        auto bad = f;
        bad.base_columns[0][0] = 100;
        std::string err;
        REQUIRE(!build_special_index(bad.make_input(), "v", out, err),
                "validate.out_of_domain");
        REQUIRE(!err.empty(), "validate.out_of_domain.err");
    }
    {
        auto in = f.make_input();
        in.bin_width = 0;
        std::string err;
        REQUIRE(!build_special_index(in, "v", out, err),
                "validate.bin_width");
    }
    {
        auto in = f.make_input();
        in.epsilon = 0.0;
        std::string err;
        REQUIRE(!build_special_index(in, "v", out, err),
                "validate.epsilon");
    }
    {
        auto in = f.make_input();
        in.delta = 1.0;
        std::string err;
        REQUIRE(!build_special_index(in, "v", out, err),
                "validate.delta");
    }
    {
        std::string err;
        REQUIRE(!build_special_index(f.make_input(), "", out, err),
                "validate.empty_name");
    }
}

} // namespace

int main()
{
    test_payload_and_windows();
    test_determinism();
    test_noisy_replay();
    test_expectation_mode();
    test_range_probe_lossless();
    test_validation_errors();

    if (g_failures == 0)
    {
        std::cout << "[special_index_builder_test] PASS\n";
        return 0;
    }
    std::cout << "[special_index_builder_test] FAIL (" << g_failures
              << " assertions)\n";
    return 1;
}
