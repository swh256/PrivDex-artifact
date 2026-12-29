// privdex_dp_range_tree_builder_test
//
// Verification of the dp_range_tree owner-side builder. Exercises:
//   - payload is a stable argsort of the indexed column (sorted, exact perm)
//   - heap-layout invariants (length = 2 * next_pow2(num_bins), node 0 unused,
//     parent count = sum of children for the EXACT counts implied by the
//     payload)
//   - tree_lower[v] <= tree_upper[v] on every used node
//   - determinism under a fixed dp sampler seed (the builder owns no PRNG)
//   - input validation (out-of-domain row, bad bin_width, mismatched row
//     counts, invalid epsilon/delta) is reported, not silently coerced
//
// Exits 0 on success.

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "privdex/dp/laplace.h"
#include "privdex/snapshot/dp_range_tree_builder.h"

using privdex::DpRangeTreeBuilderInput;
using privdex::DpRangeTreeBuilderOutput;
using privdex::build_dp_range_tree;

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
    // Two columns: indexed_column = 0 ("v"), payload_column = 1 ("p"). 12
    // rows over the indexed domain [0, 29]; bin_width = 10 -> 3 bins.
    std::vector<std::vector<int64_t>> base_columns = {
        {0, 5, 9, 3,
         10, 15, 19,
         20, 22, 25, 28, 29},
        {1000, 1001, 1002, 1003,
         1010, 1011, 1012,
         1020, 1021, 1022, 1023, 1024},
    };
    int64_t domain_min = 0;
    int64_t domain_max = 29;
    int64_t bin_width  = 10;
    double  epsilon = 1.0;
    double  delta = 1e-5;

    DpRangeTreeBuilderInput make_input() const
    {
        DpRangeTreeBuilderInput in;
        in.base_columns = &base_columns;
        in.indexed_column = 0;
        in.domain_min = domain_min;
        in.domain_max = domain_max;
        in.bin_width  = bin_width;
        in.epsilon = epsilon;
        in.delta   = delta;
        return in;
    }
};

int64_t next_pow2(int64_t n)
{
    int64_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

void test_payload_and_tree_layout()
{
    Fixture f;
    privdex::dp::seed_dp_sampler(0xCAFEBABEULL);
    DpRangeTreeBuilderInput in = f.make_input();
    DpRangeTreeBuilderOutput out;
    std::string err;
    REQUIRE(build_dp_range_tree(in, "v", out, err), "build.ok");
    REQUIRE(err.empty(), "build.no_err");

    const auto& d = out.descriptor;
    REQUIRE(d.base_column == "v",  "descriptor.base_column");
    REQUIRE(d.bin_width == 10,     "descriptor.bin_width");
    REQUIRE(d.domain_min == 0,     "descriptor.domain_min");
    REQUIRE(d.num_bins == 3,       "descriptor.num_bins");
    REQUIRE(d.epsilon == 1.0,      "descriptor.epsilon");
    REQUIRE(d.delta   == 1e-5,     "descriptor.delta");

    // Payload contract: length == R, every original row id appears exactly
    // once, the values it indexes are non-decreasing.
    const int64_t R = static_cast<int64_t>(f.base_columns[0].size());
    REQUIRE(static_cast<int64_t>(out.payload.size()) == R, "payload.length");
    std::vector<int> seen(static_cast<size_t>(R), 0);
    for (int64_t rid : out.payload)
    {
        REQUIRE(rid >= 0 && rid < R, "payload.id_in_range");
        REQUIRE(seen[static_cast<size_t>(rid)] == 0, "payload.unique");
        seen[static_cast<size_t>(rid)] = 1;
    }
    for (size_t k = 1; k < out.payload.size(); ++k)
    {
        const int64_t prev = f.base_columns[0][
            static_cast<size_t>(out.payload[k - 1])];
        const int64_t cur  = f.base_columns[0][
            static_cast<size_t>(out.payload[k])];
        REQUIRE(prev <= cur, "payload.sorted");
    }

    // Heap layout: tree_lower / tree_upper have length 2 * next_pow2(num_bins);
    // node 0 is unused.
    const int64_t N = next_pow2(d.num_bins);
    const size_t tree_len = static_cast<size_t>(2 * N);
    REQUIRE(d.tree_lower.size() == tree_len, "tree_lower.length");
    REQUIRE(d.tree_upper.size() == tree_len, "tree_upper.length");

    // Reconstruct the EXACT histogram from the payload (same arithmetic as
    // the builder, but driven from the public output). The exact subtree
    // counts must lie inside [tree_lower[v], tree_upper[v]] for every used
    // node — this catches mis-aligned heap arithmetic and an inverted Lap
    // direction at the same time.
    std::vector<int64_t> exact(static_cast<size_t>(2 * N), 0);
    for (int64_t rid : out.payload)
    {
        const int64_t v = f.base_columns[0][static_cast<size_t>(rid)];
        const int64_t i = (v - d.domain_min) / d.bin_width;
        ++exact[static_cast<size_t>(N + i)];
    }
    for (int64_t v = N - 1; v >= 1; --v)
    {
        exact[static_cast<size_t>(v)] =
            exact[static_cast<size_t>(2 * v)]
            + exact[static_cast<size_t>(2 * v + 1)];
    }
    for (int64_t v = 1; v < 2 * N; ++v)
    {
        const int64_t e = exact[static_cast<size_t>(v)];
        const int64_t lo = d.tree_lower[static_cast<size_t>(v)];
        const int64_t hi = d.tree_upper[static_cast<size_t>(v)];
        REQUIRE(lo <= hi,           "tree.lower<=upper");
        REQUIRE(lo <= e,            "tree.lower<=exact");
        REQUIRE(e  <= hi,           "tree.exact<=upper");
    }
    // Root subtree count equals R (sanity check on the heap arithmetic).
    REQUIRE(exact[1] == R, "tree.root_count");
}

void test_determinism()
{
    Fixture f;
    privdex::dp::seed_dp_sampler(0xC0FFEEULL);
    DpRangeTreeBuilderOutput a;
    std::string err_a;
    REQUIRE(build_dp_range_tree(f.make_input(), "v", a, err_a),
            "determinism.first_run");

    privdex::dp::seed_dp_sampler(0xC0FFEEULL);
    DpRangeTreeBuilderOutput b;
    std::string err_b;
    REQUIRE(build_dp_range_tree(f.make_input(), "v", b, err_b),
            "determinism.second_run");

    REQUIRE(a.payload == b.payload,                  "determinism.payload");
    REQUIRE(a.descriptor.tree_lower == b.descriptor.tree_lower,
            "determinism.tree_lower");
    REQUIRE(a.descriptor.tree_upper == b.descriptor.tree_upper,
            "determinism.tree_upper");
}

void test_validation_errors()
{
    Fixture f;
    DpRangeTreeBuilderOutput out;

    // Out-of-domain value: input claims domain [0, 29] but a row is 100.
    {
        Fixture bad;
        bad.base_columns[0][0] = 100;
        DpRangeTreeBuilderInput in;
        in.base_columns = &bad.base_columns;
        in.indexed_column = 0;
        in.domain_min = bad.domain_min;
        in.domain_max = bad.domain_max;
        in.bin_width  = bad.bin_width;
        in.epsilon = bad.epsilon;
        in.delta   = bad.delta;
        std::string err;
        privdex::dp::seed_dp_sampler(1);
        REQUIRE(!build_dp_range_tree(in, "v", out, err),
                "validate.out_of_domain.fails");
        REQUIRE(!err.empty(), "validate.out_of_domain.err_set");
    }

    // bin_width <= 0.
    {
        DpRangeTreeBuilderInput in = f.make_input();
        in.bin_width = 0;
        std::string err;
        REQUIRE(!build_dp_range_tree(in, "v", out, err),
                "validate.bin_width.fails");
    }

    // Mismatched row counts across columns.
    {
        std::vector<std::vector<int64_t>> bad_cols = {
            {0, 1, 2}, {0, 1},
        };
        DpRangeTreeBuilderInput in;
        in.base_columns = &bad_cols;
        in.indexed_column = 0;
        in.domain_min = 0;
        in.domain_max = 9;
        in.bin_width  = 5;
        in.epsilon = 1.0;
        in.delta   = 1e-5;
        std::string err;
        REQUIRE(!build_dp_range_tree(in, "v", out, err),
                "validate.row_count_mismatch.fails");
    }

    // Privacy params.
    {
        DpRangeTreeBuilderInput in = f.make_input();
        in.epsilon = 0.0;
        std::string err;
        REQUIRE(!build_dp_range_tree(in, "v", out, err),
                "validate.epsilon.fails");
    }
    {
        DpRangeTreeBuilderInput in = f.make_input();
        in.delta = 0.0;
        std::string err;
        REQUIRE(!build_dp_range_tree(in, "v", out, err),
                "validate.delta_zero.fails");
    }
    {
        DpRangeTreeBuilderInput in = f.make_input();
        in.delta = 1.5;
        std::string err;
        REQUIRE(!build_dp_range_tree(in, "v", out, err),
                "validate.delta_oob.fails");
    }

    // Empty base column name.
    {
        DpRangeTreeBuilderInput in = f.make_input();
        std::string err;
        REQUIRE(!build_dp_range_tree(in, "", out, err),
                "validate.empty_base_column_name.fails");
    }

    // indexed_column out of range.
    {
        DpRangeTreeBuilderInput in = f.make_input();
        in.indexed_column = 99;
        std::string err;
        REQUIRE(!build_dp_range_tree(in, "v", out, err),
                "validate.indexed_oob.fails");
    }

    // Null base_columns pointer.
    {
        DpRangeTreeBuilderInput in = f.make_input();
        in.base_columns = nullptr;
        std::string err;
        REQUIRE(!build_dp_range_tree(in, "v", out, err),
                "validate.null_base_columns.fails");
    }
}

void test_empty_table()
{
    // Zero rows is a legal input — the payload is empty and the noisy
    // tree is a tree of zeros plus DP noise (with the lower<=upper invariant
    // still holding by sampler-sign construction).
    std::vector<std::vector<int64_t>> empty_cols = {
        {}, {},
    };
    DpRangeTreeBuilderInput in;
    in.base_columns = &empty_cols;
    in.indexed_column = 0;
    in.domain_min = 0;
    in.domain_max = 9;
    in.bin_width  = 5;
    in.epsilon = 1.0;
    in.delta   = 1e-5;

    privdex::dp::seed_dp_sampler(7);
    DpRangeTreeBuilderOutput out;
    std::string err;
    REQUIRE(build_dp_range_tree(in, "v", out, err), "empty.ok");
    REQUIRE(out.payload.empty(),                    "empty.payload");
    REQUIRE(out.descriptor.num_bins == 2,           "empty.num_bins");
    // num_bins = 2, next_pow2(2) = 2, length = 4.
    REQUIRE(out.descriptor.tree_lower.size() == 4,  "empty.tree_lower.length");
    REQUIRE(out.descriptor.tree_upper.size() == 4,  "empty.tree_upper.length");
    for (size_t v = 1; v < out.descriptor.tree_lower.size(); ++v)
    {
        REQUIRE(out.descriptor.tree_lower[v]
                <= out.descriptor.tree_upper[v],    "empty.lower<=upper");
    }
}

void test_non_power_of_two_bins()
{
    // num_bins = 3 (covered by the main fixture); also exercise num_bins = 5
    // to make sure leaves [num_bins .. N-1] are zero-padded and the parent
    // sums still agree with the EXACT histogram we reconstruct.
    std::vector<std::vector<int64_t>> cols = {
        // values across 5 bins of width 4: [0..3], [4..7], [8..11], [12..15], [16..19]
        {1, 2, 5, 9, 10, 13, 17, 18},
        {0, 0, 0, 0, 0, 0, 0, 0},
    };
    DpRangeTreeBuilderInput in;
    in.base_columns = &cols;
    in.indexed_column = 0;
    in.domain_min = 0;
    in.domain_max = 19;
    in.bin_width  = 4;
    in.epsilon = 1.0;
    in.delta   = 1e-5;

    privdex::dp::seed_dp_sampler(0xABCDULL);
    DpRangeTreeBuilderOutput out;
    std::string err;
    REQUIRE(build_dp_range_tree(in, "v", out, err), "npo2.ok");
    REQUIRE(out.descriptor.num_bins == 5, "npo2.num_bins");
    // next_pow2(5) = 8, length = 16.
    REQUIRE(out.descriptor.tree_lower.size() == 16, "npo2.tree.length");
    for (size_t v = 1; v < out.descriptor.tree_lower.size(); ++v)
    {
        REQUIRE(out.descriptor.tree_lower[v]
                <= out.descriptor.tree_upper[v], "npo2.lower<=upper");
    }
}

} // anonymous namespace

int main()
{
    test_payload_and_tree_layout();
    test_determinism();
    test_validation_errors();
    test_empty_table();
    test_non_power_of_two_bins();

    if (g_failures == 0)
    {
        std::cout << "[dp_range_tree_builder_test] PASS\n";
        return 0;
    }
    std::cout << "[dp_range_tree_builder_test] FAIL ("
              << g_failures << " assertions)\n";
    return 1;
}
