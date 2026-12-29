// privdex_index_probe_hilbert_test
//
// Verification of the hilbert probe / scan planner. Builds a real descriptor
// with the owner-side builder, then checks that probe_hilbert returns a
// lossless superset of the matching rows for several box predicates (point,
// multi-interval box, one-sided strip, full-table) under every scan-planner
// policy, and that the policies order as snap <= endpoint <= merge_all in rows
// read, with split_all's duplicate-counting sum >= endpoint.
//
// Exits 0 on success.

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "privdex/dp/laplace.h"
#include "privdex/snapshot/hilbert_builder.h"
#include "privdex/planner/index_probe_hilbert.h"

using privdex::build_hilbert;
using privdex::HilbertBuilderInput;
using privdex::HilbertBuilderOutput;
using privdex::HilbertColumnRange;
using privdex::IndexWindow;
using privdex::probe_hilbert;
using privdex::ScanPlannerPolicy;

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
    // Default: x, y in [0, 3] with bin_width 1 -> 4 bins/dim, p = 2,
    // cells = 16. 32 rows: every (x, y) combination twice. On this small grid all
    // policies read the same window.
    HilbertBuilderInput in;
    HilbertBuilderOutput out;
    std::vector<int64_t> x, y;

    explicit Fixture(privdex::HilbertLinearization lin =
                         privdex::HilbertLinearization::kHilbert)
        : Fixture(lin, 4, 2, 1.0, false, false)
    {
    }

    // `side` bins per dim, `per_cell` rows in each cell. `empty_even_top`
    // empties the cells with y >= 12 of every even x, `empty_odd_bottom` those
    // with y <= 1 of every odd x; with both, on lex the gap after each even x
    // holds no row at all.
    Fixture(privdex::HilbertLinearization lin, int64_t side, int64_t per_cell,
            double epsilon, bool empty_even_top, bool empty_odd_bottom)
    {
        for (int64_t rep = 0; rep < per_cell; ++rep)
            for (int64_t xx = 0; xx < side; ++xx)
                for (int64_t yy = 0; yy < side; ++yy)
                {
                    if (empty_even_top && yy >= 12 && xx % 2 == 0) continue;
                    if (empty_odd_bottom && yy <= 1 && xx % 2 == 1) continue;
                    x.push_back(xx);
                    y.push_back(yy);
                }
        in.ordered_values = {x, y};
        in.ordered_domain_min = {0, 0};
        in.ordered_domain_max = {side - 1, side - 1};
        in.ordered_bin_widths = {1, 1};
        in.linearization = lin;
        in.epsilon = epsilon;
        in.delta = 1e-5;

        privdex::dp::seed_dp_sampler(123);
        std::string err;
        if (!build_hilbert(in, {"x", "y"}, out, err))
        {
            std::cerr << "fixture build failed: " << err << "\n";
            ++g_failures;
        }
    }

    // Compact rows that genuinely match the predicate.
    std::set<int64_t> expected(int64_t xlo, int64_t xhi,
                               int64_t ylo, int64_t yhi) const
    {
        std::set<int64_t> s;
        for (size_t r = 0; r < x.size(); ++r)
        {
            if (x[r] < xlo || x[r] > xhi) continue;
            if (y[r] < ylo || y[r] > yhi) continue;
            s.insert(static_cast<int64_t>(r));
        }
        return s;
    }

    // Compact ids covered by a window set, with in-bounds checking.
    std::set<int64_t> gather(const std::vector<IndexWindow>& windows,
                             int64_t& total, bool& in_bounds) const
    {
        std::set<int64_t> s;
        total = 0;
        in_bounds = true;
        const int64_t R = static_cast<int64_t>(out.payload.size());
        for (const auto& [off, sz] : windows)
        {
            total += sz;
            if (off < 0 || sz < 0 || off + sz > R) in_bounds = false;
            for (int64_t k = off; k < off + sz; ++k)
            {
                if (k >= 0 && k < R)
                {
                    s.insert(out.payload[static_cast<size_t>(k)]);
                }
            }
        }
        return s;
    }
};

void check_query(const Fixture& fx, const std::string& label,
                 int64_t xlo, int64_t xhi, int64_t ylo, int64_t yhi)
{
    std::vector<HilbertColumnRange> ord(2);
    ord[0] = {true, xlo, xhi};
    ord[1] = {true, ylo, yhi};

    const auto exp = fx.expected(xlo, xhi, ylo, yhi);

    std::map<ScanPlannerPolicy, int64_t> rows;
    std::map<ScanPlannerPolicy, int64_t> intervals;
    for (ScanPlannerPolicy policy :
         {ScanPlannerPolicy::kSnap, ScanPlannerPolicy::kEndpoint,
          ScanPlannerPolicy::kMergeAll, ScanPlannerPolicy::kSplitAll})
    {
        const std::string tag =
            label + " (" + privdex::scan_planner_policy_name(policy) + ")";
        int64_t n_intervals = -1;
        const auto w =
            probe_hilbert(fx.out.descriptor, ord, policy, &n_intervals);
        int64_t total = 0;
        bool in_bounds = false;
        const auto got = fx.gather(w, total, in_bounds);
        REQUIRE(in_bounds, tag + " windows in bounds");
        // Losslessness: every genuinely-matching row is covered.
        bool superset = true;
        for (int64_t r : exp)
        {
            if (got.find(r) == got.end()) superset = false;
        }
        REQUIRE(superset, tag + " lossless");
        REQUIRE(n_intervals >= 1, tag + " logical intervals reported");
        REQUIRE(static_cast<int64_t>(w.size()) <= n_intervals,
                tag + " at most one window per logical interval");
        if (policy == ScanPlannerPolicy::kMergeAll)
        {
            REQUIRE(w.size() <= 1, tag + " one window");
        }
        if (policy != ScanPlannerPolicy::kSplitAll)
        {
            // Only split_all may overlap; the executed policies return
            // disjoint windows in ascending offset order.
            for (size_t k = 1; k < w.size(); ++k)
            {
                REQUIRE(w[k - 1].first + w[k - 1].second <= w[k].first,
                        tag + " disjoint ascending windows");
            }
        }
        rows[policy] = total;
        intervals[policy] = n_intervals;
    }

    // Every policy plans over the same logical intervals; the rows read order
    // as snapping <= endpoint cuts <= no cuts, and cutting every gap with its
    // endpoints (split_all, duplicates counted) never beats the endpoint rule.
    REQUIRE(intervals[ScanPlannerPolicy::kSnap]
                    == intervals[ScanPlannerPolicy::kEndpoint]
                && intervals[ScanPlannerPolicy::kSnap]
                       == intervals[ScanPlannerPolicy::kMergeAll]
                && intervals[ScanPlannerPolicy::kSnap]
                       == intervals[ScanPlannerPolicy::kSplitAll],
            label + " same logical intervals under every policy");
    REQUIRE(rows[ScanPlannerPolicy::kSnap]
                <= rows[ScanPlannerPolicy::kEndpoint],
            label + " snap <= endpoint rows");
    REQUIRE(rows[ScanPlannerPolicy::kEndpoint]
                <= rows[ScanPlannerPolicy::kMergeAll],
            label + " endpoint <= merge_all rows");
    REQUIRE(rows[ScanPlannerPolicy::kEndpoint]
                <= rows[ScanPlannerPolicy::kSplitAll],
            label + " endpoint <= split_all rows (duplicates counted)");
}

void test_queries()
{
    Fixture fx;
    check_query(fx, "point", 0, 0, 0, 0);
    check_query(fx, "xstrip", 0, 1, 0, 3);
    check_query(fx, "innerbox", 1, 2, 1, 2);
    check_query(fx, "full_table", 0, 3, 0, 3);

    // One unconstrained dimension.
    std::vector<HilbertColumnRange> ord(2);
    ord[0] = {true, 2, 2};
    ord[1] = {false, 0, 0};
    const auto exp = fx.expected(2, 2, 0, 3);
    const auto w = probe_hilbert(fx.out.descriptor, ord, ScanPlannerPolicy::kSnap);
    int64_t total = 0;
    bool in_bounds = false;
    const auto got = fx.gather(w, total, in_bounds);
    REQUIRE(in_bounds, "uncon_dim windows in bounds");
    bool superset = true;
    for (int64_t r : exp)
    {
        if (got.find(r) == got.end()) superset = false;
    }
    REQUIRE(superset, "uncon_dim lossless");
}

void test_empty_selections()
{
    Fixture fx;
    // Ordered box entirely outside the domain -> no windows.
    std::vector<HilbertColumnRange> ord(2);
    ord[0] = {true, 100, 200};
    ord[1] = {true, 0, 3};
    const auto w = probe_hilbert(fx.out.descriptor, ord, ScanPlannerPolicy::kSnap);
    REQUIRE(w.empty(), "out-of-domain box yields no windows");
}

// Same lossless battery on the lex linearization: probe_hilbert only changes
// its cell -> key encoding, everything downstream must keep the superset
// guarantee.
void test_lex_queries()
{
    Fixture fx(privdex::HilbertLinearization::kLex);
    REQUIRE(fx.out.descriptor.linearization
                == privdex::HilbertLinearization::kLex,
            "lex descriptor tag");
    check_query(fx, "lex_point", 0, 0, 0, 0);
    check_query(fx, "lex_xstrip", 0, 1, 0, 3);
    check_query(fx, "lex_innerbox", 1, 2, 1, 2);
    check_query(fx, "lex_full_table", 0, 3, 0, 3);
}

// The lex payoff: any leading-column range is ONE contiguous key run, so the
// probe must plan exactly one window regardless of the trailing dimension —
// the bucketed-join access shape.
void test_lex_leading_contiguity()
{
    Fixture fx(privdex::HilbertLinearization::kLex);
    for (auto [xlo, xhi] : {std::pair<int64_t, int64_t>{2, 2},
                            std::pair<int64_t, int64_t>{1, 2},
                            std::pair<int64_t, int64_t>{0, 3}})
    {
        std::vector<HilbertColumnRange> ord(2);
        ord[0] = {true, xlo, xhi};
        ord[1] = {false, 0, 0};
        const auto w = probe_hilbert(fx.out.descriptor, ord, ScanPlannerPolicy::kSnap);
        REQUIRE(w.size() == 1, "lex leading range is one window");
        int64_t total = 0;
        bool in_bounds = false;
        const auto got = fx.gather(w, total, in_bounds);
        REQUIRE(in_bounds, "lex leading windows in bounds");
        const auto exp = fx.expected(xlo, xhi, 0, 3);
        bool superset = true;
        for (int64_t r : exp)
        {
            if (got.find(r) == got.end()) superset = false;
        }
        REQUIRE(superset, "lex leading lossless");
    }
}

// A predicate on the trailing column alone gives one interval per leading bin on
// lex; the result is a lossless superset.
void test_lex_trailing_fragments()
{
    Fixture fx(privdex::HilbertLinearization::kLex);
    std::vector<HilbertColumnRange> ord(2);
    ord[0] = {false, 0, 0};
    ord[1] = {true, 1, 1};
    const auto w = probe_hilbert(fx.out.descriptor, ord, ScanPlannerPolicy::kSnap);
    int64_t total = 0;
    bool in_bounds = false;
    const auto got = fx.gather(w, total, in_bounds);
    REQUIRE(in_bounds, "lex trailing windows in bounds");
    const auto exp = fx.expected(0, 3, 1, 1);
    bool superset = true;
    for (int64_t r : exp)
    {
        if (got.find(r) == got.end()) superset = false;
    }
    REQUIRE(superset, "lex trailing lossless");
}

// PRIVDEX_SCAN_PLANNER values go through parse_scan_planner_policy: every
// name round-trips and near-misses are refused, so a typo cannot silently
// select the default.
void test_policy_names()
{
    for (ScanPlannerPolicy policy :
         {ScanPlannerPolicy::kSnap, ScanPlannerPolicy::kEndpoint,
          ScanPlannerPolicy::kMergeAll, ScanPlannerPolicy::kSplitAll})
    {
        const auto parsed = privdex::parse_scan_planner_policy(
            privdex::scan_planner_policy_name(policy));
        REQUIRE(parsed.has_value() && *parsed == policy, "policy name round-trips");
    }
    for (const char* bad : {"", "Snap", "merge-all", "split", "endpoints"})
    {
        REQUIRE(!privdex::parse_scan_planner_policy(bad).has_value(),
                std::string("policy name refused: '") + bad + "'");
    }
}

// Logical intervals on lex are the runs of consecutive (x << 2 | y) keys, so
// their count is known in closed form; the policies differ only in how many
// physical windows they cut them into.
void test_lex_logical_intervals()
{
    Fixture fx(privdex::HilbertLinearization::kLex);
    struct Case
    {
        const char* label;
        int64_t xlo, xhi, ylo, yhi;
        int64_t intervals;
    };
    for (const Case& c : {Case{"lex_xstrip", 0, 1, 0, 3, 1},
                          Case{"lex_innerbox", 1, 2, 1, 2, 2},
                          Case{"lex_trailing", 0, 3, 1, 1, 4}})
    {
        check_query(fx, std::string(c.label) + " policies", c.xlo, c.xhi, c.ylo, c.yhi);
        std::vector<HilbertColumnRange> ord(2);
        ord[0] = {true, c.xlo, c.xhi};
        ord[1] = {true, c.ylo, c.yhi};
        int64_t n = -1;
        const auto merged =
            probe_hilbert(fx.out.descriptor, ord, ScanPlannerPolicy::kMergeAll, &n);
        REQUIRE(n == c.intervals, std::string(c.label) + " logical interval count");
        REQUIRE(merged.size() == 1, std::string(c.label) + " merge_all is one window");
    }

    // Early returns report zero intervals.
    std::vector<HilbertColumnRange> ord(2);
    ord[0] = {true, 100, 200};
    ord[1] = {true, 0, 3};
    int64_t n = -1;
    const auto w = probe_hilbert(fx.out.descriptor, ord, ScanPlannerPolicy::kSnap, &n);
    REQUIRE(w.empty() && n == 0, "empty box reports zero logical intervals");
}

// On a dense 16 x 16 grid with a small bound slack the planner cuts, so here the
// policies must differ. A cut pays only where a gap holds more rows than the slack, and split_all
// overlaps only where a gap holds fewer, so the two data shapes cover one
// each (snapping wins on the first, split_all overlaps on the second).
void test_policies_differ()
{
    struct Shape
    {
        privdex::HilbertLinearization lin;
        bool empty_odd_bottom;
    };
    bool snap_beats_endpoint = false;
    bool split_overlaps = false;
    for (const Shape& sh : {Shape{privdex::HilbertLinearization::kHilbert, false},
                            Shape{privdex::HilbertLinearization::kLex, false},
                            Shape{privdex::HilbertLinearization::kHilbert, true},
                            Shape{privdex::HilbertLinearization::kLex, true}})
    {
        const Fixture fx(sh.lin, 16, 40, 64.0, true, sh.empty_odd_bottom);
        const std::string kind =
            std::string(sh.lin == privdex::HilbertLinearization::kLex ? "dense lex"
                                                                      : "dense hilbert")
            + (sh.empty_odd_bottom ? " (empty gaps)" : "");
        check_query(fx, kind, 3, 9, 2, 11);
        std::vector<HilbertColumnRange> ord(2);
        ord[0] = {true, 3, 9};
        ord[1] = {true, 2, 11};
        std::map<ScanPlannerPolicy, std::vector<IndexWindow>> w;
        std::map<ScanPlannerPolicy, int64_t> rows;
        for (ScanPlannerPolicy policy :
             {ScanPlannerPolicy::kSnap, ScanPlannerPolicy::kEndpoint,
              ScanPlannerPolicy::kMergeAll, ScanPlannerPolicy::kSplitAll})
        {
            w[policy] = probe_hilbert(fx.out.descriptor, ord, policy);
            bool in_bounds = false;
            fx.gather(w[policy], rows[policy], in_bounds);
        }
        REQUIRE(w[ScanPlannerPolicy::kSnap].size() > 1, kind + " snap cuts");
        REQUIRE(w[ScanPlannerPolicy::kMergeAll].size() == 1, kind + " merge_all one window");
        REQUIRE(rows[ScanPlannerPolicy::kMergeAll] > rows[ScanPlannerPolicy::kSnap],
                kind + " merge_all reads more than snap");
        snap_beats_endpoint = snap_beats_endpoint
            || rows[ScanPlannerPolicy::kSnap] < rows[ScanPlannerPolicy::kEndpoint];
        // Union over payload positions: a position covered twice is a row the
        // gather would return twice.
        std::set<int64_t> covered;
        for (const auto& [off, sz] : w[ScanPlannerPolicy::kSplitAll])
        {
            for (int64_t k = off; k < off + sz; ++k) covered.insert(k);
        }
        split_overlaps = split_overlaps
            || rows[ScanPlannerPolicy::kSplitAll] > static_cast<int64_t>(covered.size());
    }
    REQUIRE(snap_beats_endpoint, "snapping beats endpoint cuts on some dense fixture");
    REQUIRE(split_overlaps, "split_all windows overlap on some dense fixture");
}

} // namespace

int main()
{
    test_queries();
    test_empty_selections();
    test_lex_queries();
    test_lex_leading_contiguity();
    test_lex_trailing_fragments();
    test_policy_names();
    test_lex_logical_intervals();
    test_policies_differ();
    if (g_failures == 0)
    {
        std::cout << "index_probe_hilbert_test: all checks passed\n";
        return 0;
    }
    std::cerr << "index_probe_hilbert_test: " << g_failures
              << " failure(s)\n";
    return 1;
}
