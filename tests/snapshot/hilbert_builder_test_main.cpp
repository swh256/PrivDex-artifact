// privdex_hilbert_builder_test
//
// Verification of the hilbert owner-side builder. Exercises:
//   - layout invariants (payload is a Hilbert-ordered permutation,
//     tree_lower <= tree_upper, tree_len = 2 * 2^(bits*d), row_count)
//   - determinism under a fixed DP-sampler seed
//   - streaming sink parity with the in-memory build
//   - input validation (no ordered columns, bad bin width, out-of-domain
//     value, mismatched row counts, invalid epsilon/delta, cell cap)
//
// Exits 0 on success.

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "privdex/dp/laplace.h"
#include "privdex/index/hilbert_curve.h"
#include "privdex/snapshot/hilbert_builder.h"

using privdex::build_hilbert;
using privdex::HilbertBuilderInput;
using privdex::HilbertBuilderOutput;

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

// Compact real-row fixture: 2 ordered dims (x, y) with bin_width 10 over
// [0, 19] -> 2 bins per dim -> p = 1, cells = 4.
HilbertBuilderInput make_input()
{
    HilbertBuilderInput in;
    in.ordered_values = {
        // x
        {1, 12, 4, 9, 18, 11},
        // y
        {0, 5, 9, 19, 18, 11},
    };
    in.ordered_domain_min = {0, 0};
    in.ordered_domain_max = {19, 19};
    in.ordered_bin_widths = {10, 10};
    in.epsilon = 1.0;
    in.delta = 1e-5;
    return in;
}

uint64_t hkey(const HilbertBuilderInput& in, int p, size_t row)
{
    std::vector<uint64_t> coords(in.ordered_values.size());
    for (size_t j = 0; j < in.ordered_values.size(); ++j)
    {
        coords[j] = static_cast<uint64_t>(
            (in.ordered_values[j][row] - in.ordered_domain_min[j])
            / in.ordered_bin_widths[j]);
    }
    return privdex::hilbert_encode(p, coords);
}

void test_layout_and_order()
{
    const auto in = make_input();
    privdex::dp::seed_dp_sampler(42);
    HilbertBuilderOutput out;
    std::string err;
    REQUIRE(build_hilbert(in, {"x", "y"}, out, err), "build succeeds");
    if (!err.empty()) std::cerr << "  err: " << err << "\n";

    const auto& dsc = out.descriptor;
    const int64_t R = 6;
    REQUIRE(dsc.hilbert_bits == 1, "p == 1");
    REQUIRE(dsc.tree_len == 2 * 4, "tree_len == 2 * cells");
    REQUIRE(dsc.row_count == R, "row_count");
    REQUIRE(static_cast<int64_t>(dsc.tree_lower.size()) == dsc.tree_len,
            "tree array length");

    // payload is a permutation of [0, R).
    REQUIRE(static_cast<int64_t>(out.payload.size()) == R, "payload size");
    std::set<int64_t> seen(out.payload.begin(), out.payload.end());
    REQUIRE(static_cast<int64_t>(seen.size()) == R, "payload is a permutation");

    // The payload is non-decreasing in Hilbert key.
    uint64_t prev = 0;
    for (int64_t k = 0; k < R; ++k)
    {
        const uint64_t key = hkey(in, static_cast<int>(dsc.hilbert_bits),
                                  static_cast<size_t>(out.payload[k]));
        if (k > 0)
        {
            REQUIRE(key >= prev, "Hilbert order");
        }
        prev = key;
    }

    // tree_lower <= tree_upper everywhere.
    bool inv = true;
    for (size_t k = 0; k < dsc.tree_lower.size(); ++k)
    {
        if (dsc.tree_lower[k] > dsc.tree_upper[k]) inv = false;
    }
    REQUIRE(inv, "tree_lower <= tree_upper");
}

void test_determinism()
{
    const auto in = make_input();
    privdex::dp::seed_dp_sampler(7);
    HilbertBuilderOutput a;
    std::string err;
    REQUIRE(build_hilbert(in, {"x", "y"}, a, err), "build a");
    privdex::dp::seed_dp_sampler(7);
    HilbertBuilderOutput b;
    REQUIRE(build_hilbert(in, {"x", "y"}, b, err), "build b");
    REQUIRE(a.payload == b.payload, "payload deterministic");
    REQUIRE(a.descriptor.tree_lower == b.descriptor.tree_lower,
            "tree_lower deterministic");
    REQUIRE(a.descriptor.tree_upper == b.descriptor.tree_upper,
            "tree_upper deterministic");
}

void test_streaming_sink_matches_in_memory()
{
    // Under the same sampler seed, the streaming sink must observe exactly
    // the tree the in-memory build stores, and the output descriptor must
    // stay empty of tree arrays (that is the memory saving).
    const auto in = make_input();
    privdex::dp::seed_dp_sampler(11);
    HilbertBuilderOutput dense;
    std::string err;
    REQUIRE(build_hilbert(in, {"x", "y"}, dense, err), "dense build");

    std::vector<int64_t> streamed_lower;
    std::vector<int64_t> streamed_upper;
    int64_t leaves_seen = 0;
    HilbertBuilderInput sin = make_input();
    sin.leaf_tree_sink = [&](int64_t leaf, const int64_t* lower,
                             const int64_t* upper, int64_t tree_len,
                             std::string&) -> bool
    {
        REQUIRE(leaf == 0, "single tree arrives as leaf 0");
        ++leaves_seen;
        streamed_lower.insert(streamed_lower.end(), lower, lower + tree_len);
        streamed_upper.insert(streamed_upper.end(), upper, upper + tree_len);
        return true;
    };
    privdex::dp::seed_dp_sampler(11);
    HilbertBuilderOutput streamed;
    REQUIRE(build_hilbert(sin, {"x", "y"}, streamed, err), "streaming build");

    REQUIRE(leaves_seen == 1, "sink called exactly once");
    REQUIRE(streamed.descriptor.tree_lower.empty()
                && streamed.descriptor.tree_upper.empty(),
            "streaming build keeps no dense tree arrays");
    REQUIRE(streamed.payload == dense.payload, "streaming payload matches");
    REQUIRE(streamed_lower == dense.descriptor.tree_lower,
            "streamed lower tree matches dense build");
    REQUIRE(streamed_upper == dense.descriptor.tree_upper,
            "streamed upper tree matches dense build");

    // A sink refusal aborts the build with its error.
    HilbertBuilderInput fin = make_input();
    fin.leaf_tree_sink = [](int64_t, const int64_t*, const int64_t*, int64_t,
                            std::string& e) -> bool
    {
        e = "sink refused";
        return false;
    };
    privdex::dp::seed_dp_sampler(11);
    HilbertBuilderOutput failed;
    REQUIRE(!build_hilbert(fin, {"x", "y"}, failed, err)
                && err.find("sink refused") != std::string::npos,
            "sink failure aborts the build");
}

void test_validation()
{
    std::string err;
    HilbertBuilderOutput out;

    {
        HilbertBuilderInput in = make_input();
        in.ordered_values.clear();
        in.ordered_domain_min.clear();
        in.ordered_domain_max.clear();
        in.ordered_bin_widths.clear();
        REQUIRE(!build_hilbert(in, {}, out, err),
                "rejects no ordered columns");
    }
    {
        HilbertBuilderInput in = make_input();
        in.ordered_bin_widths[0] = 0;
        REQUIRE(!build_hilbert(in, {"x", "y"}, out, err),
                "rejects bin_width <= 0");
    }
    {
        HilbertBuilderInput in = make_input();
        in.ordered_values[0][0] = 99;  // outside [0, 19]
        REQUIRE(!build_hilbert(in, {"x", "y"}, out, err),
                "rejects out-of-domain ordered value");
    }
    {
        HilbertBuilderInput in = make_input();
        in.ordered_values[0].pop_back();  // row-count mismatch
        REQUIRE(!build_hilbert(in, {"x", "y"}, out, err),
                "rejects row-count mismatch");
    }
    {
        HilbertBuilderInput in = make_input();
        in.epsilon = 0.0;
        REQUIRE(!build_hilbert(in, {"x", "y"}, out, err),
                "rejects epsilon <= 0");
    }
    {
        HilbertBuilderInput in = make_input();
        in.max_hilbert_cells = 1;  // cells = 4 > 1
        REQUIRE(!build_hilbert(in, {"x", "y"}, out, err),
                "rejects exceeding max_hilbert_cells");
    }
}

// kLex on the make_input() fixture: bins (x/10, y/10), key = (x_bin << 1) |
// y_bin. Row keys are r0:0 r1:2 r2:0 r3:1 r4:3 r5:3, so the payload sorted by
// (key, rid) is fully determined.
void test_lex_key_order()
{
    HilbertBuilderInput in = make_input();
    in.linearization = privdex::HilbertLinearization::kLex;
    privdex::dp::seed_dp_sampler(42);
    HilbertBuilderOutput out;
    std::string err;
    REQUIRE(build_hilbert(in, {"x", "y"}, out, err), "lex build succeeds");
    if (!err.empty()) std::cerr << "  err: " << err << "\n";

    REQUIRE(out.descriptor.linearization
                == privdex::HilbertLinearization::kLex,
            "lex descriptor tag");
    REQUIRE(out.descriptor.hilbert_bits == 1, "lex p == 1");
    REQUIRE(out.descriptor.tree_len == 2 * 4, "lex tree_len == 2 * cells");

    const std::vector<int64_t> expected = {0, 2, 3, 1, 4, 5};
    REQUIRE(out.payload == expected, "lex payload is the lexicographic order");
}

// Release schedule and budget: lex releases EVERY binary depth with
// h = p * d, hilbert only every d-th with h = p. Deterministic expectation
// makes both observable: a released node is exact + mu(h), a derived node is
// the sum of its children (so it carries the children's mu twice).
void test_lex_release_schedule_and_budget()
{
    // Exact fixture counts: leaves (cells 0..3) = {2, 1, 1, 2}; binary
    // depth-1 nodes = {3, 3}; root = 6.
    const std::vector<int64_t> leaf_counts = {2, 1, 1, 2};

    HilbertBuilderInput in = make_input();
    in.linearization = privdex::HilbertLinearization::kLex;
    in.deterministic_expectation = true;
    HilbertBuilderOutput out;
    std::string err;
    REQUIRE(build_hilbert(in, {"x", "y"}, out, err), "lex what-if build");

    // lex: total_bits = p * d = 2 -> node budget eps/(4*2), delta/(4*2).
    const int64_t mu_neg = privdex::dp::lap_neg_mu(1.0 / 8.0, 1e-5 / 8.0);
    const int64_t mu_pos = privdex::dp::lap_pos_mu(1.0 / 8.0, 1e-5 / 8.0);
    const auto& lo = out.descriptor.tree_lower;
    const auto& up = out.descriptor.tree_upper;
    for (size_t k = 0; k < 4; ++k)
    {
        REQUIRE(lo[4 + k] == leaf_counts[k] + mu_neg, "lex leaf lower");
        REQUIRE(up[4 + k] == leaf_counts[k] + mu_pos, "lex leaf upper");
    }
    // Depth 1 is RELEASED under lex: one fresh mu, not a children sum.
    REQUIRE(lo[2] == 3 + mu_neg && lo[3] == 3 + mu_neg,
            "lex depth-1 released lower");
    REQUIRE(up[2] == 3 + mu_pos && up[3] == 3 + mu_pos,
            "lex depth-1 released upper");
    // The root is never released: derived as the children sum.
    REQUIRE(lo[1] == lo[2] + lo[3] && up[1] == up[2] + up[3],
            "lex root derived as children sum");

    // hilbert on the same fixture: depth 1 is NOT released
    // (1 % d != 0) and must equal the children sum, with h = p -> eps/4.
    HilbertBuilderInput hin = make_input();
    hin.deterministic_expectation = true;
    HilbertBuilderOutput hout;
    REQUIRE(build_hilbert(hin, {"x", "y"}, hout, err), "hilbert what-if build");
    const int64_t hmu_pos = privdex::dp::lap_pos_mu(1.0 / 4.0, 1e-5 / 4.0);
    const auto& hup = hout.descriptor.tree_upper;
    REQUIRE(hup[2] == hup[4] + hup[5] && hup[3] == hup[6] + hup[7],
            "hilbert depth-1 derived as children sum");
    // Same leaf counts as lex up to the Hilbert cell permutation; each leaf
    // must carry exactly one eps/4 mu.
    std::multiset<int64_t> hleaf = {hup[4] - hmu_pos, hup[5] - hmu_pos,
                                    hup[6] - hmu_pos, hup[7] - hmu_pos};
    REQUIRE((hleaf == std::multiset<int64_t>{1, 1, 2, 2}),
            "hilbert leaves carry eps/4 mu over the exact counts");
}

// A leading bin with no tuples at all: its released nodes are 0 + noise (the
// empty region is protected, not special-cased) and the payload stays a
// permutation of the rows.
void test_lex_empty_leading_bin()
{
    HilbertBuilderInput in;
    in.ordered_values = {
        {1, 4, 9},   // x: all in bin 0 -> leading bin 1 is empty
        {0, 19, 11}, // y bins: 0, 1, 1
    };
    in.ordered_domain_min = {0, 0};
    in.ordered_domain_max = {19, 19};
    in.ordered_bin_widths = {10, 10};
    in.linearization = privdex::HilbertLinearization::kLex;
    in.deterministic_expectation = true;
    in.epsilon = 1.0;
    in.delta = 1e-5;
    HilbertBuilderOutput out;
    std::string err;
    REQUIRE(build_hilbert(in, {"x", "y"}, out, err), "empty-bin build");

    const int64_t mu_neg = privdex::dp::lap_neg_mu(1.0 / 8.0, 1e-5 / 8.0);
    const int64_t mu_pos = privdex::dp::lap_pos_mu(1.0 / 8.0, 1e-5 / 8.0);
    const auto& lo = out.descriptor.tree_lower;
    const auto& up = out.descriptor.tree_upper;
    // Cells 2 and 3 (leading bin 1) are empty; so is their depth-1 parent.
    REQUIRE(lo[6] == mu_neg && up[6] == mu_pos, "empty cell 2 is 0 + noise");
    REQUIRE(lo[7] == mu_neg && up[7] == mu_pos, "empty cell 3 is 0 + noise");
    REQUIRE(lo[3] == mu_neg && up[3] == mu_pos,
            "empty leading bin released as 0 + noise");
    REQUIRE(out.payload.size() == 3, "payload holds every row once");
}

} // namespace

int main()
{
    test_layout_and_order();
    test_determinism();
    test_streaming_sink_matches_in_memory();
    test_validation();
    test_lex_key_order();
    test_lex_release_schedule_and_budget();
    test_lex_empty_leading_bin();
    if (g_failures == 0)
    {
        std::cout << "hilbert_builder_test: all checks passed\n";
        return 0;
    }
    std::cerr << "hilbert_builder_test: " << g_failures << " failure(s)\n";
    return 1;
}
