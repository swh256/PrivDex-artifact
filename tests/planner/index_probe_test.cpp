// privdex_index_probe_test
//
// Verification of the public dp_range_tree and special_index probes. Drives each
// probe against a fabricated descriptor (no MPC, no snapshot I/O) and asserts:
//   - point predicates return the right single window or empty when the
//     literal is outside the descriptor's domain
//   - range predicates return a single canonical-decomposition window
//     (dp_range_tree) or the merged windows of the touched bins
//     (special_index), with both ends clamped to the descriptor's domain
//   - the CompareOp dispatcher lowers each comparison shape to the right
//     bin range, including INT64_MIN/INT64_MAX overflow guards
//   - kNotEqual cannot prune for either kind: dp_range_tree emits the full
//     canonical-prefix window, special_index the merged windows of all bins
//   - dp_range_tree clamps a noise-driven negative offset to 0 without
//     losing losslessness
//
// Exits 0 on success.

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <utility>
#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/frontend/bound_query.h"
#include "privdex/planner/index_probe_dp_range_tree.h"
#include "privdex/planner/index_probe_special_index.h"

using privdex::CompareOp;
using privdex::DpRangeTreeDescriptor;
using privdex::IndexWindow;
using privdex::probe_dp_range_tree;
using privdex::probe_dp_range_tree_point;
using privdex::probe_dp_range_tree_range;
using privdex::probe_special_index;
using privdex::probe_special_index_point;
using privdex::probe_special_index_range;
using privdex::SpecialIndexDescriptor;

namespace
{

int g_failures = 0;

// Note: REQUIRE is defined as a 2-argument macro; the C preprocessor does not
// recognize {} as comma-protecting, so any std::vector{...} literal passed in
// must be wrapped in parens. The local `eq_windows` helper avoids that
// boilerplate at every call site.
#define REQUIRE(cond, label) \
    do { \
        if (!(cond)) { \
            std::cerr << "FAIL [" << (label) << "] at " << __FILE__ \
                      << ":" << __LINE__ << ": " #cond "\n"; \
            ++g_failures; \
        } \
    } while (0)

bool eq_windows(const std::vector<IndexWindow>& got,
                std::initializer_list<IndexWindow> expected)
{
    if (got.size() != expected.size()) return false;
    auto it = expected.begin();
    for (size_t i = 0; i < got.size(); ++i, ++it)
    {
        if (got[i] != *it) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// dp_range_tree probe
// ---------------------------------------------------------------------------

/// Fabricate a 4-bin dp_range_tree descriptor over the domain [0, 39] with
/// bin_width = 10. Exact bin counts are [3, 5, 2, 4] (R = 14). The two noisy
/// trees are constructed without noise on `tree_lower` and with +1 noise on
/// every node of `tree_upper`. Heap layout (N = next_pow2(4) = 4, length 8):
///
///   index   1   2   3   4   5   6   7
///   exact  14   8   6   3   5   2   4
///   lower  14   8   6   3   5   2   4
///   upper  15   9   7   4   6   3   5
///
/// This makes every prefix sum easy to compute by hand, which keeps the
/// expected windows in the assertions readable.
DpRangeTreeDescriptor make_rt_descriptor()
{
    DpRangeTreeDescriptor d;
    d.base_column = "v";
    d.bin_width = 10;
    d.domain_min = 0;
    d.num_bins = 4;
    // Index 0 is unused per the manifest contract.
    d.tree_lower = {0, 14, 8, 6, 3, 5, 2, 4};
    d.tree_upper = {0, 15, 9, 7, 4, 6, 3, 5};
    d.epsilon = 1.0;
    d.delta = 1e-5;
    return d;
}

void test_rt_point()
{
    auto d = make_rt_descriptor();

    // Bin 0 (values 0..9): prefix_lo=0, prefix_hi=upper[4]=4 -> (0, 4).
    REQUIRE(eq_windows(probe_dp_range_tree_point(d, 0),  {{0, 4}}),
            "rt.point.bin0_low");
    REQUIRE(eq_windows(probe_dp_range_tree_point(d, 9),  {{0, 4}}),
            "rt.point.bin0_high");

    // Bin 1 (10..19): prefix_lo=lower[4]=3; prefix_hi=upper[2]=9 -> (3, 6).
    REQUIRE(eq_windows(probe_dp_range_tree_point(d, 15), {{3, 6}}),
            "rt.point.bin1");

    // Bin 2 (20..29): prefix_lo=lower[2]=8; prefix_hi=lower[2]+upper[6]=
    //   = 8 (left subtree) + 3 (leaf node 6)
    //   prefix_hi over [0, 3): walk v=N+3=7 (odd)->res+=upper[6]=3, v=3 (odd)
    //                          ->res+=upper[2]=9 -> 12. window (8, 4).
    REQUIRE(eq_windows(probe_dp_range_tree_point(d, 25), {{8, 4}}),
            "rt.point.bin2");

    // Bin 3 (30..39): prefix_lo over [0, 3) using tree_lower
    //   v=7 (odd)->res+=lower[6]=2, v=3 (odd)->res+=lower[2]=8 -> 10
    //   prefix_hi over [0, 4): k>=N -> root upper[1]=15. window (10, 5).
    REQUIRE(eq_windows(probe_dp_range_tree_point(d, 35), {{10, 5}}),
            "rt.point.bin3");

    // Outside the descriptor's domain -> empty.
    REQUIRE(probe_dp_range_tree_point(d, -1).empty(),  "rt.point.below");
    REQUIRE(probe_dp_range_tree_point(d, 40).empty(),  "rt.point.above");
    REQUIRE(probe_dp_range_tree_point(d, std::numeric_limits<int64_t>::min())
                .empty(), "rt.point.int_min");
    REQUIRE(probe_dp_range_tree_point(d, std::numeric_limits<int64_t>::max())
                .empty(), "rt.point.int_max");
}

void test_rt_range()
{
    auto d = make_rt_descriptor();

    // Range fully within bin 0.
    REQUIRE(eq_windows(probe_dp_range_tree_range(d, 2, 7),  {{0, 4}}),
            "rt.range.single_bin0");

    // Range crossing bins 0 and 1: i_lo=0, i_hi=1.
    //   prefix_lo over [0, 0) = 0
    //   prefix_hi over [0, 2): v=N+2=6 (even)->v=3 (odd)->res+=upper[2]=9 -> 9
    //   window (0, 9)
    REQUIRE(eq_windows(probe_dp_range_tree_range(d, 5, 15), {{0, 9}}),
            "rt.range.crosses_bins_0_1");

    // Range covering all bins -> full prefix window (0, root upper) = (0, 15).
    REQUIRE(eq_windows(probe_dp_range_tree_range(d, 0, 39), {{0, 15}}),
            "rt.range.full_domain");

    // Range below domain -> empty.
    REQUIRE(probe_dp_range_tree_range(d, -10, -1).empty(),  "rt.range.below");

    // Range above domain -> empty.
    REQUIRE(probe_dp_range_tree_range(d, 100, 200).empty(), "rt.range.above");

    // lo > hi -> empty.
    REQUIRE(probe_dp_range_tree_range(d, 30, 10).empty(),   "rt.range.lo_gt_hi");

    // Clamping low end: lo=-50, hi=15 -> bins [0, 1] -> (0, 9).
    REQUIRE(eq_windows(probe_dp_range_tree_range(d, -50, 15), {{0, 9}}),
            "rt.range.clamp_low");

    // Clamping high end: lo=25, hi=200 -> bins [2, 3].
    //   prefix_lo over [0, 2) using lower: v=6 even, v=3 odd
    //     -> res+=lower[2]=8 -> 8
    //   prefix_hi over [0, 4): root upper[1]=15
    //   window (8, 7)
    REQUIRE(eq_windows(probe_dp_range_tree_range(d, 25, 200), {{8, 7}}),
            "rt.range.clamp_high");

    // Both ends saturated -> full prefix window.
    REQUIRE(eq_windows(
                probe_dp_range_tree_range(d,
                                          std::numeric_limits<int64_t>::min(),
                                          std::numeric_limits<int64_t>::max()),
                {{0, 15}}),
            "rt.range.full_extent_clamps");
}

void test_rt_dispatcher()
{
    auto d = make_rt_descriptor();

    REQUIRE(eq_windows(probe_dp_range_tree(d, CompareOp::kEqual, 15),
                       {{3, 6}}),
            "rt.dispatch.equal");

    // < 20 -> [0, 19] -> bins 0, 1 -> (0, 9).
    REQUIRE(eq_windows(probe_dp_range_tree(d, CompareOp::kLess, 20),
                       {{0, 9}}),
            "rt.dispatch.less");

    // <= 19 -> bins 0, 1 -> (0, 9).
    REQUIRE(eq_windows(probe_dp_range_tree(d, CompareOp::kLessEqual, 19),
                       {{0, 9}}),
            "rt.dispatch.less_equal");

    // > 19 -> [20, 39] -> bins 2, 3 -> (8, 7).
    REQUIRE(eq_windows(probe_dp_range_tree(d, CompareOp::kGreater, 19),
                       {{8, 7}}),
            "rt.dispatch.greater");

    // >= 20 -> bins 2, 3 -> (8, 7).
    REQUIRE(eq_windows(probe_dp_range_tree(d, CompareOp::kGreaterEqual, 20),
                       {{8, 7}}),
            "rt.dispatch.greater_equal");

    // != 15 cannot prune; expect the full prefix window.
    REQUIRE(eq_windows(probe_dp_range_tree(d, CompareOp::kNotEqual, 15),
                       {{0, 15}}),
            "rt.dispatch.not_equal_full");

    // Overflow guards: < INT64_MIN, > INT64_MAX -> empty.
    REQUIRE(probe_dp_range_tree(d, CompareOp::kLess,
                                std::numeric_limits<int64_t>::min()).empty(),
            "rt.dispatch.less_int_min");
    REQUIRE(probe_dp_range_tree(d, CompareOp::kGreater,
                                std::numeric_limits<int64_t>::max()).empty(),
            "rt.dispatch.greater_int_max");

    // <= INT64_MAX clamps to dom_max -> full prefix.
    REQUIRE(eq_windows(
                probe_dp_range_tree(d, CompareOp::kLessEqual,
                                    std::numeric_limits<int64_t>::max()),
                {{0, 15}}),
            "rt.dispatch.less_equal_max_clamp");
    // >= INT64_MIN clamps to dom_min -> full prefix.
    REQUIRE(eq_windows(
                probe_dp_range_tree(d, CompareOp::kGreaterEqual,
                                    std::numeric_limits<int64_t>::min()),
                {{0, 15}}),
            "rt.dispatch.greater_equal_min_clamp");

    // Equal with literal outside domain -> empty.
    REQUIRE(probe_dp_range_tree(d, CompareOp::kEqual, 100).empty(),
            "rt.dispatch.equal_oob");
}

void test_rt_negative_prefix_clamp()
{
    // A descriptor where Lap- noise pushed a leaf-prefix lower bound below
    // zero. The probe must clamp the emitted offset to 0 — payload indices
    // are non-negative — without inflating size beyond `prefix_hi`.
    //
    // Construct: 2 bins, exact counts [3, 5]. A -10 noise sample on the leaf of
    // bin 0 leaves a negative prefix at bin 1.
    DpRangeTreeDescriptor d;
    d.base_column = "v";
    d.bin_width = 10;
    d.domain_min = 0;
    d.num_bins = 2;
    // N=2, length=4. Leaves at indices 2, 3. Root at 1. Index 0 unused.
    // exact = [_, 8, 3, 5]. tree_lower with -10 noise on leaf 2:
    d.tree_lower = {0, /*root*/ -2, /*leaf bin0*/ -7, /*leaf bin1*/ 5};
    // tree_upper unmodified (still satisfies lower <= upper):
    d.tree_upper = {0, 8, 3, 5};
    d.epsilon = 1.0;
    d.delta = 1e-5;

    // Point in bin 1: prefix_lo over [0, 1) = tree_lower[2] = -7
    //                 -> offset clamped to 0
    //                 prefix_hi over [0, 2) = root upper = 8
    //                 size = 8 - 0 = 8.
    REQUIRE(eq_windows(probe_dp_range_tree_point(d, 15), {{0, 8}}),
            "rt.neg_prefix.bin1_clamps_to_zero");
    // Point in bin 0: prefix_lo over [0, 0) = 0
    //                 prefix_hi over [0, 1) = tree_upper[2] = 3 -> (0, 3).
    REQUIRE(eq_windows(probe_dp_range_tree_point(d, 5), {{0, 3}}),
            "rt.neg_prefix.bin0_unaffected");
}

void test_rt_non_power_of_two_bins()
{
    // num_bins = 3, N = next_pow2(3) = 4. Leaf 7 is the unused zero-padded
    // slot. Exact bin counts [2, 0, 4] (with 0 to exercise an empty leaf).
    //
    //   index   1   2   3   4   5   6   7
    //   exact   6   2   4   2   0   4   0
    //   lower   6   2   4   2   0   4   0
    //   upper   7   3   5   3   1   5   1
    DpRangeTreeDescriptor d;
    d.base_column = "v";
    d.bin_width = 10;
    d.domain_min = 0;
    d.num_bins = 3;
    d.tree_lower = {0, 6, 2, 4, 2, 0, 4, 0};
    d.tree_upper = {0, 7, 3, 5, 3, 1, 5, 1};
    d.epsilon = 1.0;
    d.delta = 1e-5;

    // Bin 0: (0, upper[4]=3).
    REQUIRE(eq_windows(probe_dp_range_tree_point(d, 5),  {{0, 3}}),
            "rt.npo2.bin0");
    // Bin 1 (empty leaf): prefix_lo=lower[4]=2; prefix_hi over [0, 2) =
    //   v=6 even, v=3 odd -> upper[2]=3. window (2, 1).
    REQUIRE(eq_windows(probe_dp_range_tree_point(d, 15), {{2, 1}}),
            "rt.npo2.bin1_empty");
    // Bin 2: prefix_lo over [0, 2) = lower[2]=2; prefix_hi over [0, 3) =
    //   v=7 odd -> upper[6]=5; v=3 odd -> upper[2]=3 -> 8. window (2, 6).
    REQUIRE(eq_windows(probe_dp_range_tree_point(d, 25), {{2, 6}}),
            "rt.npo2.bin2");
    // The implied bin 3 (the zero-padded leaf 7) lives only in the heap, not
    // in the descriptor's bin domain: effective_domain_max = 0 + 3*10 - 1 = 29.
    // A value of 35 is therefore outside the probe's domain and yields an
    // empty window — the implied padded leaf exists purely so the heap
    // arithmetic is closed and is never queried by a real predicate.
    REQUIRE(probe_dp_range_tree_point(d, 35).empty(),
            "rt.npo2.padded_leaf_unreachable");

    // Range covering all real bins (0..29) -> full prefix window.
    //   prefix_lo over [0, 0) = 0
    //   prefix_hi over [0, 3): v=7 odd -> upper[6]=5; v=3 odd -> upper[2]=3
    //                          -> 8. window (0, 8).
    REQUIRE(eq_windows(probe_dp_range_tree_range(d, 0, 29), {{0, 8}}),
            "rt.npo2.full_real_domain");
}

void test_rt_malformed_descriptor()
{
    // Empty / malformed descriptors must short-circuit to the empty result.
    DpRangeTreeDescriptor empty;
    REQUIRE(probe_dp_range_tree_point(empty, 0).empty(),       "rt.bad.empty");
    REQUIRE(probe_dp_range_tree_range(empty, 0, 100).empty(),  "rt.bad.range");
    REQUIRE(probe_dp_range_tree(empty, CompareOp::kEqual, 0).empty(),
            "rt.bad.dispatch");

    // Mismatched tree lengths.
    DpRangeTreeDescriptor mismatched = make_rt_descriptor();
    mismatched.tree_upper.pop_back();
    REQUIRE(probe_dp_range_tree_point(mismatched, 5).empty(),
            "rt.bad.length_mismatch");
}

// ---------------------------------------------------------------------------
// special_index probe
// ---------------------------------------------------------------------------

SpecialIndexDescriptor make_ss_descriptor()
{
    SpecialIndexDescriptor d;
    d.base_column = "v";
    d.bin_width = 10;
    d.domain_min = 0;
    d.num_bins = 4;
    // SPECIAL noisy-CDF windows can overlap. Bins 0 and 1 overlap at [3, 5),
    // bins 1 and 2 overlap at [8, 10), and bin 3 starts later.
    d.bucket_offset = {0, 3, 8, 14};
    d.bucket_size   = {5, 7, 4, 3};
    d.epsilon = 1.0;
    d.delta = 1e-5;
    return d;
}

void test_ss_point()
{
    auto d = make_ss_descriptor();
    REQUIRE(eq_windows(probe_special_index_point(d, 0),  {{0, 5}}),
            "ss.point.bin0_low");
    REQUIRE(eq_windows(probe_special_index_point(d, 19), {{3, 7}}),
            "ss.point.bin1_high");
    REQUIRE(eq_windows(probe_special_index_point(d, 25), {{8, 4}}),
            "ss.point.bin2");
    REQUIRE(probe_special_index_point(d, -1).empty(), "ss.point.below");
    REQUIRE(probe_special_index_point(d, 40).empty(), "ss.point.above");
}

void test_ss_range_merges_overlaps()
{
    auto d = make_ss_descriptor();

    // Bins 0..2 produce [0,5), [3,10), [8,12), which merge to [0,12).
    REQUIRE(eq_windows(probe_special_index_range(d, 0, 29), {{0, 12}}),
            "ss.range.merge_overlap");

    // Bins 2..3 produce disjoint [8,12), [14,17).
    REQUIRE(eq_windows(probe_special_index_range(d, 20, 39),
                       {{8, 4}, {14, 3}}),
            "ss.range.disjoint");

    // Both ends are clamped to the domain [0, 39].
    REQUIRE(eq_windows(probe_special_index_range(d, -50, 15), {{0, 10}}),
            "ss.range.clamp_low");
    REQUIRE(eq_windows(probe_special_index_range(d, 25, 200),
                       {{8, 4}, {14, 3}}),
            "ss.range.clamp_high");

    REQUIRE(probe_special_index_range(d, 100, 200).empty(),
            "ss.range.above");
    REQUIRE(probe_special_index_range(d, 30, 10).empty(),
            "ss.range.lo_gt_hi");
}

void test_ss_dispatcher()
{
    auto d = make_ss_descriptor();
    REQUIRE(eq_windows(probe_special_index(d, CompareOp::kEqual, 25),
                       {{8, 4}}),
            "ss.dispatch.equal");
    REQUIRE(eq_windows(probe_special_index(d, CompareOp::kLess, 20),
                       {{0, 10}}),
            "ss.dispatch.less");
    REQUIRE(eq_windows(probe_special_index(d, CompareOp::kGreaterEqual, 20),
                       {{8, 4}, {14, 3}}),
            "ss.dispatch.greater_equal");
    REQUIRE(eq_windows(probe_special_index(d, CompareOp::kNotEqual, 20),
                       {{0, 12}, {14, 3}}),
            "ss.dispatch.not_equal");
    REQUIRE(eq_windows(probe_special_index(d, CompareOp::kLessEqual, 19),
                       {{0, 10}}),
            "ss.dispatch.less_equal");
    REQUIRE(eq_windows(probe_special_index(d, CompareOp::kGreater, 19),
                       {{8, 4}, {14, 3}}),
            "ss.dispatch.greater");

    // Overflow guards: < INT64_MIN, > INT64_MAX -> empty.
    REQUIRE(probe_special_index(d, CompareOp::kLess,
                                std::numeric_limits<int64_t>::min()).empty(),
            "ss.dispatch.less_int_min");
    REQUIRE(probe_special_index(d, CompareOp::kGreater,
                                std::numeric_limits<int64_t>::max()).empty(),
            "ss.dispatch.greater_int_max");
}

// What-if (expectation-mode) flat descriptor: per-bin offsets L_i and sizes
// U_i - L_i, unclamped, as build_special_index writes them for counts
// {1, 9, 2, 20} with pad 4 (bin_width 1). A range probe returns ONE window
// [max(L_a, 0), U_b - L_a): its size is the bin-set count plus the public pad
// (a + b + 1) * 4, whatever the counts outside [a, b] -- the locality the
// selection sensitivity relies on. No merge, no clamp of the size.
void test_ss_expectation_mode()
{
    SpecialIndexDescriptor d;
    d.base_column = "v";
    d.bin_width = 1;
    d.domain_min = 0;
    d.num_bins = 4;
    d.bucket_offset = {0, -3, 2, 0};
    d.bucket_size = {5, 21, 22, 48};
    d.expectation_mode = true;

    REQUIRE(eq_windows(probe_special_index_range(d, 1, 2), {{0, 27}}),
            "ss.expect.range_size_is_count_plus_pad");
    REQUIRE(eq_windows(probe_special_index_range(d, 2, 3), {{2, 46}}),
            "ss.expect.range_upper");
    REQUIRE(eq_windows(probe_special_index_point(d, 1), {{0, 21}}),
            "ss.expect.point_negative_offset_floored");
    REQUIRE(eq_windows(probe_special_index(d, CompareOp::kLess, 3), {{0, 24}}),
            "ss.expect.dispatch_less");
}

// Sensitivity hook: a forced descriptor returns [0, forced_window_rows) for
// every predicate, like the IDX1/IDX2 hooks; -1 (the default) is inert.
void test_ss_forced_window()
{
    auto d = make_ss_descriptor();
    REQUIRE(d.forced_window_rows == -1, "ss.forced.default_inert");
    d.forced_window_rows = 7;
    REQUIRE(eq_windows(probe_special_index_point(d, 25), {{0, 7}}), "ss.forced.point");
    REQUIRE(eq_windows(probe_special_index_range(d, 20, 39), {{0, 7}}), "ss.forced.range");
    REQUIRE(eq_windows(probe_special_index(d, CompareOp::kNotEqual, 20), {{0, 7}}),
            "ss.forced.dispatch");
}

} // anonymous namespace

int main()
{
    test_rt_point();
    test_rt_range();
    test_rt_dispatcher();
    test_rt_negative_prefix_clamp();
    test_rt_non_power_of_two_bins();
    test_rt_malformed_descriptor();
    test_ss_point();
    test_ss_range_merges_overlaps();
    test_ss_dispatcher();
    test_ss_expectation_mode();
    test_ss_forced_window();

    if (g_failures == 0)
    {
        std::cout << "[index_probe_test] PASS\n";
        return 0;
    }
    std::cout << "[index_probe_test] FAIL ("
              << g_failures << " assertions)\n";
    return 1;
}
