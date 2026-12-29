// privdex_bucket_gate_test
//
// The bucket-join gate and its K sweep must pick the cheapest member of the
// bucket-join plan family as priced by price_plan, so that the what-if cost of
// a query is a minimum of priced plans (the paper's property (ii), cost-based
// plan choice) and a one-row neighbour can move a score by no more than the
// steepest branch's own step. The labels below prefix the check names and the
// printed lines.
//
//   F3    plan level: the emitted plan is the price minimum of the family
//         {plain, bucketed K = 1, 2, 4, ..., 32} at every sweep point, for
//         shapes where a price of the join alone and the full-plan price
//         disagree (downstream work, non-flat WHERE, two-step atoms, ...).
//         F2 asserts the same for the K choice alone.
//   F1    score level: along a one-row-substitution walk D_m -> D_{m+1}, at
//         every transition of the gate or of the family minimum, the priced
//         query cost moves no more than the largest per-member move, every
//         what-if gain moves no more than delta_bound, and no gain whose
//         design side keeps the plain plan available goes negative.
//   F4    guard: each pinned family member's own gain step stays within
//         delta_bound (the bound must cover every branch the gate can take).
//   ISO   two WhatIf objects with different cost models give independent
//         prices.
//   F5    delta_bound covers every family member: 4 x each pinned member's own
//         endpoint step at forced (public upper-bound) windows, computed here
//         independently of delta_bound, stays within delta_bound.
//   PIN   a pinned member (plain, 8 buckets) is lowered as asked, and the
//         bucket_join reason of an unpinned plan states the family summary, the
//         plain price and (when applied) the emitted bucket count.
//   TWO   a query with two bucket-join sites takes the minimum of the 7 x 7
//         product family.
//   H     a one-row neighbour changes the bucket windows' sizes by at most
//         2 x nu in total, where nu is the bin multiplicity of the bucket grid
//         the forced probe step assumes.
//   TEQ   a flat (special_index) side has the same delta_bound as an IDX1 side.
//
// Fixture: dimension bgd (4,096 rows, id PK) joined with fact bgf (2^17 rows),
// deployed constants (eps_total 3, select_fraction 1/3, delta 1e-8,
// c_q 2.889, c_compact 4.85, c_pair 0.4329, rows_per_bin 256, IDX3 p 6).
// D_m sets the first m bgf rows to did = 0; D_m and D_{m+1} differ in one row
// with the row count fixed (bounded DP substitution).
//
// Every measurement is printed as a "GATE ..." line with a fixed format so two
// runs can be diffed. Exits 1 on any failure.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <set>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

#include "privdex/advisor/hypothetical.h"
#include "privdex/advisor/whatif.h"
#include "privdex/frontend/sql_frontend.h"
#include "privdex/planner/lowering.h"
#include "privdex/planner/secure_ir.h"

using namespace privdex;
using namespace privdex::advisor;

namespace
{

int g_failures = 0;

#define REQUIRE(cond, label)                                                   \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::cerr << "FAIL [" << (label) << "] at " << __FILE__ << ":"     \
                      << __LINE__ << "\n";                                     \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

constexpr int64_t kDimRows = 4096;
constexpr int64_t kFactRows = int64_t{1} << 17;
constexpr int64_t kValDomain = int64_t{1} << 20;
constexpr int64_t kSweepStride = 2048;
constexpr int64_t kCoarseStride = 8192;
constexpr double kRelTol = 1e-9;

const char* const kGuardedEnv[] = {
    "PRIVDEX_SORT_COST_RATIO",
    "PRIVDEX_COMPACT_COST_RATIO",
    "PRIVDEX_WHATIF_TRACE",
};

AdvisorParams deployed_params()
{
    AdvisorParams p;
    p.epsilon_total = 3.0;
    p.select_fraction = 0.3333333333;
    p.eps_sel = p.select_fraction * p.epsilon_total;
    p.eps_idx = p.epsilon_total - p.eps_sel;
    p.delta_total = 1e-8;
    p.c_pair = 0.4329;
    p.c_row = 1.0;
    p.c_q = 2.889;
    p.c_compact = 4.85;
    p.rows_per_bin = 256;
    p.hilbert_bits = 10;
    p.idx6_hilbert_bits = 6;
    p.sensitivity_margin = 10.0;
    p.clip_bound = 1e18;
    return p;
}

/// Public schema, candidates and data generator of the fixture.
struct Fixture
{
    SchemaView view;
    AdvisorParams params = deployed_params();
    Candidate pk{IndexType::kIdx1, "bgd", {"id"}};
    Candidate fk_idx1{IndexType::kIdx1, "bgf", {"did"}};
    Candidate fk_lex_val{IndexType::kIdx6, "bgf", {"did", "val"}};
    Candidate fk_lex_flag{IndexType::kIdx6, "bgf", {"did", "flag"}};
    Candidate fk_hilbert{IndexType::kIdx2, "bgf", {"did", "val"}};
    Candidate fk_flat{IndexType::kFlat, "bgf", {"did"}};
    /// Prefix of every printed kind tag: empty for the IDX1 PK side, "pkflat-"
    /// for the copy whose PK side is a flat index.
    std::string pk_tag;
    DataStats::Table dim_data;

    Fixture()
    {
        SqlFrontend::instance().register_table(
            "bgd", {{"id", "int32"}, {"cat", "int32"}}, "dimension");
        SqlFrontend::instance().register_table(
            "bgf", {{"did", "int32"}, {"val", "int32"}, {"flag", "int32"}}, "fact");

        TableSchema d;
        d.name = "bgd";
        d.role = "dimension";
        d.row_count = kDimRows;
        ColumnInfo id{"id"};
        id.domain_min = 0;
        id.domain_max = kDimRows - 1;
        id.is_primary_key = true;
        ColumnInfo cat{"cat"};
        cat.domain_min = 0;
        cat.domain_max = 3;
        d.columns = {id, cat};
        view.tables.push_back(d);

        TableSchema f;
        f.name = "bgf";
        f.role = "fact";
        f.row_count = kFactRows;
        ColumnInfo did{"did"};
        did.domain_min = 0;
        did.domain_max = kDimRows - 1;
        ColumnInfo val{"val"};
        val.domain_min = 0;
        val.domain_max = kValDomain - 1;
        ColumnInfo flag{"flag"};
        flag.domain_min = 0;
        flag.domain_max = 15;
        f.columns = {did, val, flag};
        view.tables.push_back(f);

        for (const auto& ts : view.tables)
        {
            Catalog::instance().register_table(make_hypothetical_table(ts));
        }

        dim_data.row_count = kDimRows;
        std::vector<int64_t> ids(kDimRows), cats(kDimRows);
        for (int64_t i = 0; i < kDimRows; ++i)
        {
            ids[static_cast<size_t>(i)] = i;
            cats[static_cast<size_t>(i)] = i % 4;
        }
        dim_data.columns["id"] = ids;
        dim_data.columns["cat"] = cats;
    }

    /// D_m: the first m fact rows carry join key 0, the rest are uniform.
    [[nodiscard]] DataStats stats_at(int64_t m) const
    {
        DataStats s;
        s.tables.emplace("bgd", dim_data);
        DataStats::Table f;
        f.row_count = kFactRows;
        std::vector<int64_t> did(kFactRows), val(kFactRows), flag(kFactRows);
        for (int64_t i = 0; i < kFactRows; ++i)
        {
            did[static_cast<size_t>(i)] = i < m ? 0 : i % kDimRows;
            val[static_cast<size_t>(i)] = (i * 37) % kValDomain;
            flag[static_cast<size_t>(i)] = i % 16;
        }
        f.columns["did"] = std::move(did);
        f.columns["val"] = std::move(val);
        f.columns["flag"] = std::move(flag);
        s.tables.emplace("bgf", std::move(f));
        return s;
    }

    [[nodiscard]] const TableSchema& schema_of(const std::string& table) const
    {
        return *view.find(table);
    }
};

/// The deployed cost ratios must be the ones the gate and price_plan share.
void set_deployed_ratios(const AdvisorParams& p)
{
    set_bucket_join_sort_cost_ratio(p.c_q / p.c_row);
    set_degree_compact_cost_ratio(p.c_compact / p.c_row);
}

bool lower_orq(const std::string& sql, LoweredPlan& plan, std::string& err)
{
    BoundQuery bq = SqlFrontend::instance().bind(sql);
    if (!bq.valid)
    {
        err = "bind: " + bq.error;
        return false;
    }
    auto ir = build_ir(bq, &Catalog::instance(), err);
    if (!ir) return false;
    err.clear();
    plan = lower_ir(*ir, &Catalog::instance(), ExecutionRoute::kOrq, err);
    return err.empty();
}

/// Plan shape read structurally (not from the reason string): the bucket_join
/// rewrite entry and the number of emitted buckets (distinct bucket ids on
/// kOrqJoin steps).
struct Shape
{
    int entries = 0;
    bool applied = false;
    int64_t buckets = 0;
};

Shape shape_of(const LoweredPlan& plan)
{
    Shape s;
    for (const auto& rw : plan.auxiliary_rewrites)
    {
        if (rw.kind == "bucket_join")
        {
            ++s.entries;
            s.applied = rw.applied;
        }
    }
    std::set<int> groups;
    for (const auto& step : plan.steps)
    {
        if (step.op == PhysicalOp::kOrqJoin && step.bucket >= 0)
        {
            groups.insert(step.bucket);
        }
    }
    s.buckets = s.applied ? static_cast<int64_t>(groups.size()) : 0;
    return s;
}

std::string shape_label(const Shape& s)
{
    return s.applied ? "B" + std::to_string(s.buckets) : "plain";
}

struct Member
{
    std::string label;
    int64_t k = 0; // 0 = plain member
    bool feasible = false;
    Shape shape;
    double price = 0.0;
};

/// The gate's own choice plus every member of the plan family, all priced
/// with the same price_plan, on one database instance.
struct FamilyEval
{
    bool lowered = false;
    std::string error;
    Shape gated;
    double gated_price = 0.0;
    std::vector<Member> members;

    [[nodiscard]] double best_price(bool bucketed_only) const
    {
        double best = std::numeric_limits<double>::infinity();
        for (const auto& m : members)
        {
            if (!m.feasible || (bucketed_only && !m.shape.applied)) continue;
            best = std::min(best, m.price);
        }
        return best;
    }

    [[nodiscard]] std::string argmin_label() const
    {
        double best = std::numeric_limits<double>::infinity();
        std::string label = "none";
        for (const auto& m : members)
        {
            // Strict < keeps the first member on exact ties (plain, then
            // ascending K): the same tie order the gate uses.
            if (m.feasible && m.price < best)
            {
                best = m.price;
                label = m.label;
            }
        }
        return label;
    }

    [[nodiscard]] int feasible_count() const
    {
        int n = 0;
        for (const auto& m : members) n += m.feasible ? 1 : 0;
        return n;
    }

    [[nodiscard]] bool gated_is_member() const
    {
        for (const auto& m : members)
        {
            if (!m.feasible) continue;
            const double scale = std::max(1.0, std::abs(m.price));
            if (m.shape.applied == gated.applied && m.shape.buckets == gated.buckets
                && std::abs(m.price - gated_price) <= kRelTol * scale)
            {
                return true;
            }
        }
        return false;
    }
};

const int64_t kFamilyK[] = {1, 2, 4, 8, 16, 32};

/// Family restriction: a bucketed member runs only when its buckets
/// are at least one leading bin wide on both sides, so one bin lies in at most
/// two bucket windows. On this fixture the key span is 4,096 and the coarsest
/// leading bins are the PK side's (16 bins of 256), so K = 32 (width 128) is
/// out of the family for every fact index.
bool member_pruned_on_fixture(int64_t k)
{
    constexpr int64_t kCoarsestLeadingBin = 256;
    const int64_t width = (kDimRows + k - 1) / k;
    return k > 1 && width < kCoarsestLeadingBin;
}

/// Lowers `sql` with the PK index and `fk_cand` built over D_m, once through
/// the gate and once per family member, and prices every plan.
/// Runtime-mode copy: probes clamp like the released noisy descriptors and
/// lowering clips windows and drops empty buckets, as in the service.
void set_runtime_mode(AuxEntry& aux)
{
    std::visit(
        [](auto& d)
        {
            using T = std::decay_t<decltype(d)>;
            if constexpr (std::is_same_v<T, DpRangeTreeDescriptor>
                          || std::is_same_v<T, HilbertDescriptor>)
            {
                d.expectation_mode = false;
            }
        },
        aux.descriptor);
}

FamilyEval eval_family(const Fixture& fx, const std::string& sql,
                       const Candidate& fk_cand, int64_t m, bool runtime_mode = false)
{
    FamilyEval out;
    const DataStats stats = fx.stats_at(m);
    AuxEntry pk_aux;
    AuxEntry fk_aux;
    std::string err;
    if (!make_hypothetical_aux(fx.pk, fx.schema_of("bgd"), stats.tables.at("bgd"),
                               fx.params, pk_aux, err)
        || !make_hypothetical_aux(fk_cand, fx.schema_of("bgf"), stats.tables.at("bgf"),
                                  fx.params, fk_aux, err))
    {
        out.error = "aux build: " + err;
        return out;
    }
    if (runtime_mode)
    {
        set_runtime_mode(pk_aux);
        set_runtime_mode(fk_aux);
    }
    const std::string pk_name = pk_aux.name;
    const std::string fk_name = fk_aux.name;
    auto& catalog = Catalog::instance();
    catalog.register_auxiliary(std::move(pk_aux));
    catalog.register_auxiliary(std::move(fk_aux));
    set_deployed_ratios(fx.params);

    LoweredPlan plan;
    out.lowered = lower_orq(sql, plan, err);
    if (out.lowered)
    {
        out.gated = shape_of(plan);
        out.gated_price = price_plan(plan, catalog, fx.params);
    }
    else
    {
        out.error = err;
    }

    {
        const BucketFamilyMemberScope pin({0});
        Member plain;
        plain.label = "plain";
        LoweredPlan p;
        plain.feasible = lower_orq(sql, p, err);
        if (plain.feasible)
        {
            plain.shape = shape_of(p);
            plain.feasible = !plain.shape.applied;
            plain.price = price_plan(p, catalog, fx.params);
        }
        out.members.push_back(plain);
    }
    for (const int64_t k : kFamilyK)
    {
        const BucketFamilyMemberScope pin({k});
        Member mem;
        mem.label = "K" + std::to_string(k);
        mem.k = k;
        LoweredPlan p;
        if (lower_orq(sql, p, err))
        {
            mem.shape = shape_of(p);
            // A K with an empty grid lowers to the plain join: it has no
            // runnable bucketed plan and is not a family member.
            mem.feasible = mem.shape.applied;
            mem.price = price_plan(p, catalog, fx.params);
        }
        out.members.push_back(mem);
    }

    catalog.unregister_auxiliary(pk_name);
    catalog.unregister_auxiliary(fk_name);
    return out;
}

std::string family_str(const FamilyEval& e)
{
    std::string s;
    for (const auto& m : e.members)
    {
        if (!s.empty()) s += ",";
        s += m.label + "=" + (m.feasible ? std::to_string(std::llround(m.price)) : "x");
    }
    return s;
}

// ---------------------------------------------------------------------------
// F3 (+ F2): the emitted plan is the family price minimum.
// ---------------------------------------------------------------------------

struct GateShapeCase
{
    std::string id;
    std::string why;
    const Candidate* fk;
    std::string sql;
    int64_t stride;
    bool optional_entry;  // projection shape: may not reach the gate at all
    bool runtime_mode = false; // clamped, clipped windows as in the service
};

void test_bucket_gate_is_family_price_min(const Fixture& fx)
{
    const std::string join = " from bgf join bgd on did = id";
    const std::vector<GateShapeCase> cases = {
        {"S1", "downstream group sort on the join output", &fx.fk_idx1,
         "select cat, sum(val)" + join + " where flag < 4 group by cat", kSweepStride, false},
        {"S2", "non-flat WHERE: the plain side is a full scan", &fx.fk_idx1,
         "select cat, sum(val)" + join + " where did < 1024 and (cat = 1 or cat = 2) group by cat",
         kSweepStride, false},
        {"S3", "non-flat WHERE with a lex(did, flag) fact index", &fx.fk_lex_flag,
         "select cat, sum(val)" + join + " where did < 1024 and (cat = 1 or cat = 2) group by cat",
         kCoarseStride, false},
        {"S4", "two-step atoms, extra mask ANDs, PK-side filter", &fx.fk_idx1,
         "select cat, sum(val)" + join
             + " where flag >= 4 and val < 500000 and cat >= 1 group by cat",
         kCoarseStride, false},
        {"S5", "!= atom (two steps)", &fx.fk_idx1,
         "select cat, sum(val)" + join + " where flag != 3 group by cat", kCoarseStride, false},
        {"S6", "projection-only downstream", &fx.fk_idx1,
         "select val, cat" + join + " where flag < 4", kCoarseStride, true},
        {"S7", "no WHERE, lex(did, val): downstream pads under key skew", &fx.fk_lex_val,
         "select cat, sum(val)" + join + " group by cat", kSweepStride, false},
        {"S8", "heavier per-row downstream (several sums and arithmetic)", &fx.fk_idx1,
         "select cat, sum(val), count(*), sum(val + val)" + join + " where flag < 4 group by cat",
         kCoarseStride, false},
        {"S9", "Hilbert (IDX2) fact index on (did, val)", &fx.fk_hilbert,
         "select cat, sum(val)" + join + " group by cat", kCoarseStride, false},
        {"S1rt", "S1 with runtime-mode windows (clamped, clipped, empty buckets dropped)",
         &fx.fk_idx1, "select cat, sum(val)" + join + " where flag < 4 group by cat",
         kCoarseStride, false, true},
        {"S7rt", "S7 with runtime-mode windows", &fx.fk_lex_val,
         "select cat, sum(val)" + join + " group by cat", kCoarseStride, false, true},
    };

    bool decision_matters = false;
    for (const auto& c : cases)
    {
        int points = 0;
        int min_violations = 0;
        int k_violations = 0;
        int member_violations = 0;
        int entry_violations = 0;
        int vacuous_points = 0;
        int k_bucket_violations = 0;
        int pruned_violations = 0;
        double max_excess = 0.0;
        double max_k_excess = 0.0;
        int64_t worst_m = -1;
        std::string worst_detail;
        bool reached_gate = true;
        for (int64_t m = 0; m <= kFactRows; m += c.stride)
        {
            const FamilyEval e = eval_family(fx, c.sql, *c.fk, m, c.runtime_mode);
            if (!e.lowered)
            {
                REQUIRE(false, "F3." + c.id + " lowers (m=" + std::to_string(m) + "): "
                                   + e.error);
                break;
            }
            if (e.gated.entries == 0 && c.optional_entry)
            {
                reached_gate = false;
                break;
            }
            ++points;
            if (e.gated.entries != 1) ++entry_violations;
            if (e.feasible_count() < 2)
            {
                ++vacuous_points;
                continue;
            }
            const double best = e.best_price(false);
            double worst = 0.0;
            for (const auto& mem : e.members)
            {
                if (mem.feasible) worst = std::max(worst, mem.price);
            }
            if (worst > best * 1.001) decision_matters = true;

            const double excess = e.gated_price - best;
            if (excess > kRelTol * std::max(1.0, best))
            {
                ++min_violations;
                if (excess > max_excess)
                {
                    max_excess = excess;
                    worst_m = m;
                    worst_detail = "gate=" + shape_label(e.gated) + " price="
                                   + std::to_string(std::llround(e.gated_price)) + " min="
                                   + e.argmin_label() + " " + family_str(e);
                }
            }
            if (!e.gated_is_member()) ++member_violations;
            // A pinned K member must be the K-bucket grid itself: on this
            // fixture's 4,096-value key domain every K <= 32 has K non-empty
            // buckets in expectation mode (runtime mode may drop empty ones).
            for (const auto& mem : e.members)
            {
                if (!c.runtime_mode && mem.feasible && mem.k > 0 && mem.shape.buckets != mem.k)
                {
                    ++k_bucket_violations;
                }
                if (mem.feasible && mem.k > 0 && member_pruned_on_fixture(mem.k))
                {
                    ++pruned_violations;
                }
            }
            if (e.gated.applied)
            {
                const double best_b = e.best_price(true);
                const double k_excess = e.gated_price - best_b;
                if (k_excess > kRelTol * std::max(1.0, best_b))
                {
                    ++k_violations;
                    max_k_excess = std::max(max_k_excess, k_excess);
                }
            }
        }
        if (!reached_gate)
        {
            std::cout << "GATE F3 " << c.id << " SKIP (no bucket_join entry: shape does not "
                      << "reach the gate) why=\"" << c.why << "\"\n";
            continue;
        }
        std::cout << "GATE F3 " << c.id << " fk=" << c.fk->attrs.size() << "attr points="
                  << points << " not_min=" << min_violations << " max_excess="
                  << std::llround(max_excess) << " k_not_min=" << k_violations
                  << " max_k_excess=" << std::llround(max_k_excess) << " not_member="
                  << member_violations << " vacuous=" << vacuous_points << " why=\"" << c.why
                  << "\"\n";
        if (worst_m >= 0)
        {
            std::cout << "GATE F3 " << c.id << " worst m=" << worst_m << " " << worst_detail
                      << "\n";
        }
        REQUIRE(entry_violations == 0, "F3." + c.id + " exactly one bucket_join entry");
        REQUIRE(vacuous_points < points, "F3." + c.id + " family has >= 2 priced members");
        REQUIRE(min_violations == 0, "F3." + c.id + " emitted plan is the family price min");
        REQUIRE(member_violations == 0, "F3." + c.id + " emitted plan is a family member");
        REQUIRE(k_violations == 0, "F2." + c.id + " bucketed K is the bucketed price min");
        REQUIRE(k_bucket_violations == 0, "F3." + c.id + " a pinned K member emits K buckets");
        REQUIRE(pruned_violations == 0,
                "F3." + c.id + " no member finer than a leading bin is in the family");
    }
    REQUIRE(decision_matters, "F3 some family spreads > 0.1% in price (non-vacuous)");
}

// ---------------------------------------------------------------------------
// F1 / F4: one-row walk across gate and family-minimum transitions.
// ---------------------------------------------------------------------------

const std::string kWalkSql =
    "select cat, sum(val) from bgf join bgd on did = id group by cat";

Workload walk_workload()
{
    Workload wl;
    BoundQuery q = SqlFrontend::instance().bind(kWalkSql);
    if (!q.valid)
    {
        std::cerr << "walk query does not bind: " << q.error << "\n";
        std::exit(2);
    }
    wl.push_back(WorkloadQuery{std::move(q), 1.0});
    return wl;
}

struct WalkPoint
{
    int64_t m = 0;
    FamilyEval fam;
};

/// Adjacent pairs (lo, lo + 1) at which `sig` changes, found by bisection
/// between consecutive sweep points whose signature differs.
template <typename Sig>
std::vector<int64_t> bisect_transitions(const std::vector<WalkPoint>& sweep, Sig sig,
                                        const Fixture& fx, const Candidate& fk)
{
    std::vector<int64_t> los;
    for (size_t i = 1; i < sweep.size(); ++i)
    {
        int64_t lo = sweep[i - 1].m;
        int64_t hi = sweep[i].m;
        const std::string sig_lo = sig(sweep[i - 1].fam);
        if (sig_lo == sig(sweep[i].fam)) continue;
        while (hi - lo > 1)
        {
            const int64_t mid = lo + (hi - lo) / 2;
            if (sig(eval_family(fx, kWalkSql, fk, mid)) == sig_lo)
            {
                lo = mid;
            }
            else
            {
                hi = mid;
            }
        }
        los.push_back(lo);
    }
    return los;
}

struct Gains
{
    double pk_given_fk = 0.0;    // G(x_pk | {bgf: fk})
    double fk_given_pk = 0.0;    // G(fk | {bgd: x_pk})
    double fk_solo_phantom = 0.0; // G(fk | {}) with a phantom PK partner
};

Gains gains_at(const Fixture& fx, const Workload& wl, const Candidate& fk,
               const std::vector<Candidate>& cands, int64_t m)
{
    const DataStats stats = fx.stats_at(m);
    WhatIf w(wl, fx.view, stats, fx.params);
    w.enable_join_phantoms(cands);
    Design with_fk{{"bgf", &fk}};
    Design with_pk{{"bgd", &fx.pk}};
    Gains g;
    g.pk_given_fk = w.gain(fx.pk, with_fk);
    g.fk_given_pk = w.gain(fk, with_pk);
    g.fk_solo_phantom = w.gain(fk, Design{});
    return g;
}

void test_delta_bound_bucket_gate_neighbors(const Fixture& fx)
{
    const Workload wl = walk_workload();
    struct Kind
    {
        std::string tag;
        const Candidate* fk;
    };
    const std::vector<Kind> kinds = {
        {"idx1", &fx.fk_idx1}, {"lex", &fx.fk_lex_val}, {"flat", &fx.fk_flat}};

    for (const auto& kind : kinds)
    {
        const auto t0 = std::chrono::steady_clock::now();
        const Candidate& fk = *kind.fk;
        const std::vector<Candidate> cands = {fx.pk, fk};

        // WhatIf keeps references to its workload, schema and stats: every
        // stats object must outlive the WhatIf built on it.
        double delta = 0.0;
        double delta_end = 0.0;
        {
            const DataStats stats = fx.stats_at(0);
            WhatIf w(wl, fx.view, stats, fx.params);
            w.enable_join_phantoms(cands);
            delta = w.delta_bound(cands);
        }
        {
            const DataStats stats = fx.stats_at(kFactRows);
            WhatIf w(wl, fx.view, stats, fx.params);
            w.enable_join_phantoms(cands);
            delta_end = w.delta_bound(cands);
        }
        std::cout << "GATE F1 fk=" << (fx.pk_tag + kind.tag) << " delta_bound=" << delta
                  << " delta_bound_at_m_end=" << delta_end << " deployed_10x=" << 10 * delta
                  << "\n";
        REQUIRE(std::abs(delta - delta_end) <= kRelTol * std::max(1.0, delta),
                "F1." + (fx.pk_tag + kind.tag) + " delta_bound reads only public inputs");

        std::vector<WalkPoint> sweep;
        int negative_gain_points = 0;
        double most_negative = 0.0;
        for (int64_t m = 0; m <= kFactRows; m += kSweepStride)
        {
            WalkPoint pt;
            pt.m = m;
            pt.fam = eval_family(fx, kWalkSql, fk, m);
            REQUIRE(pt.fam.lowered, "F1." + (fx.pk_tag + kind.tag) + " walk query lowers");
            if (!pt.fam.lowered) return;
            sweep.push_back(pt);
            const Gains g = gains_at(fx, wl, fk, cands, m);
            for (const double v : {g.pk_given_fk, g.fk_given_pk})
            {
                if (v < -kRelTol * std::max(1.0, delta))
                {
                    ++negative_gain_points;
                    most_negative = std::min(most_negative, v);
                }
            }
        }

        auto gate_sig = [](const FamilyEval& e) { return shape_label(e.gated); };
        auto min_sig = [](const FamilyEval& e) { return e.argmin_label(); };
        const std::vector<int64_t> gate_los = bisect_transitions(sweep, gate_sig, fx, fk);
        const std::vector<int64_t> min_los = bisect_transitions(sweep, min_sig, fx, fk);
        std::set<int64_t> los(gate_los.begin(), gate_los.end());
        los.insert(min_los.begin(), min_los.end());
        // Smooth-branch control pairs away from any transition.
        for (int64_t m = kFactRows / 16; m < kFactRows; m += kFactRows / 8) los.insert(m);

        int lipschitz_violations = 0;
        int delta_violations = 0;
        int family_changes = 0;
        double worst_ratio = 0.0;
        for (const int64_t lo : los)
        {
            const FamilyEval a = eval_family(fx, kWalkSql, fk, lo);
            const FamilyEval b = eval_family(fx, kWalkSql, fk, lo + 1);

            bool same_family = a.members.size() == b.members.size();
            double max_member_move = 0.0;
            for (size_t j = 0; same_family && j < a.members.size(); ++j)
            {
                same_family = a.members[j].feasible == b.members[j].feasible;
                if (same_family && a.members[j].feasible)
                {
                    max_member_move = std::max(
                        max_member_move, std::abs(b.members[j].price - a.members[j].price));
                }
            }
            if (!same_family) ++family_changes;
            const double cost_move = std::abs(b.gated_price - a.gated_price);
            const bool lipschitz_ok =
                cost_move <= max_member_move * (1.0 + kRelTol) + 1e-6;
            if (!lipschitz_ok) ++lipschitz_violations;

            const Gains ga = gains_at(fx, wl, fk, cands, lo);
            const Gains gb = gains_at(fx, wl, fk, cands, lo + 1);
            const double moves[3] = {std::abs(gb.pk_given_fk - ga.pk_given_fk),
                                     std::abs(gb.fk_given_pk - ga.fk_given_pk),
                                     std::abs(gb.fk_solo_phantom - ga.fk_solo_phantom)};
            double move = 0.0;
            for (const double mv : moves) move = std::max(move, mv);
            if (move > delta * (1.0 + kRelTol)) ++delta_violations;
            worst_ratio = std::max(worst_ratio, delta > 0 ? move / delta : 0.0);

            std::cout << "GATE F1 fk=" << (fx.pk_tag + kind.tag) << " m=" << lo << "->" << lo + 1
                      << " gate=" << shape_label(a.gated) << "->" << shape_label(b.gated)
                      << " min=" << a.argmin_label() << "->" << b.argmin_label()
                      << " cost_move=" << std::llround(cost_move)
                      << " max_member_move=" << std::llround(max_member_move)
                      << " gain_moves=" << std::llround(moves[0]) << "/"
                      << std::llround(moves[1]) << "/" << std::llround(moves[2])
                      << " delta=" << delta << " ratio=" << (delta > 0 ? move / delta : 0.0)
                      << "\n";
        }

        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        std::cout << "GATE F1 fk=" << (fx.pk_tag + kind.tag) << " summary gate_transitions="
                  << gate_los.size() << " min_transitions=" << min_los.size()
                  << " pairs=" << los.size() << " not_lipschitz=" << lipschitz_violations
                  << " over_delta=" << delta_violations << " worst_ratio=" << worst_ratio
                  << " negative_gain_points=" << negative_gain_points
                  << " most_negative=" << std::llround(most_negative) << " ms=" << std::llround(ms)
                  << "\n";

        // A family-minimum transition is required on this walk for the IDX1 and
        // lex kinds; with a flat side the summary line prints the count.
        const bool flat_kind = !fx.pk_tag.empty() || kind.tag == "flat";
        REQUIRE(flat_kind || !min_los.empty(),
                "F1." + (fx.pk_tag + kind.tag) + " walk crosses a family-minimum transition (non-vacuous)");
        REQUIRE(family_changes == 0,
                "F1." + (fx.pk_tag + kind.tag) + " the family's feasible members are the same on neighbours");
        REQUIRE(lipschitz_violations == 0,
                "F1." + (fx.pk_tag + kind.tag) + " priced cost moves no more than the steepest member");
        REQUIRE(delta_violations == 0,
                "F1." + (fx.pk_tag + kind.tag) + " one replaced row never moves a gain past delta_bound");
        REQUIRE(negative_gain_points == 0,
                "F1." + (fx.pk_tag + kind.tag) + " gains with the plain plan still available stay >= 0");
    }
}

/// Each pinned member's own gain step must stay within delta_bound: a min
/// over branches moves no more than its steepest branch, so the bound has to
/// majorize every branch, including the ones the gate rarely picks.
void test_delta_bound_covers_each_bucket_branch(const Fixture& fx)
{
    const Workload wl = walk_workload();
    struct Kind
    {
        std::string tag;
        const Candidate* fk;
    };
    const std::vector<Kind> kinds = {
        {"idx1", &fx.fk_idx1}, {"lex", &fx.fk_lex_val}, {"flat", &fx.fk_flat}};
    for (const auto& kind : kinds)
    {
        const Candidate& fk = *kind.fk;
        const std::vector<Candidate> cands = {fx.pk, fk};
        double delta = 0.0;
        {
            const DataStats stats = fx.stats_at(0);
            WhatIf w(wl, fx.view, stats, fx.params);
            w.enable_join_phantoms(cands);
            delta = w.delta_bound(cands);
        }
        // A fresh WhatIf per (branch, m), because costs are cached per design.
        // gain() lowers on the calling
        // thread, so the thread-local scopes reach the lowering.
        auto pinned_gain = [&](int64_t branch_k, int64_t m)
        {
            const DataStats stats = fx.stats_at(m);
            WhatIf w(wl, fx.view, stats, fx.params);
            Design with_fk{{"bgf", &fk}};
            const BucketFamilyMemberScope pin({branch_k});
            return w.gain(fx.pk, with_fk);
        };
        std::vector<int64_t> los;
        for (int64_t m = 0; m < kFactRows; m += kFactRows / 16) los.push_back(m);
        los.push_back(kFactRows - 1);
        for (const int64_t branch_k : {int64_t{0}, int64_t{1}, int64_t{2}, int64_t{4},
                                       int64_t{8}, int64_t{16}, int64_t{32}})
        {
            double worst = 0.0;
            for (const int64_t lo : los)
            {
                worst = std::max(worst,
                                 std::abs(pinned_gain(branch_k, lo + 1) - pinned_gain(branch_k, lo)));
            }
            const std::string branch = branch_k == 0 ? "plain" : "K" + std::to_string(branch_k);
            std::cout << "GATE F4 fk=" << (fx.pk_tag + kind.tag) << " branch=" << branch
                      << " worst_step=" << worst << " delta=" << delta
                      << " ratio=" << (delta > 0 ? worst / delta : 0.0) << "\n";
            REQUIRE(worst <= delta * (1.0 + kRelTol),
                    "F4." + (fx.pk_tag + kind.tag) + "." + branch
                        + " pinned branch step stays within delta_bound");
        }
    }
}

// ---------------------------------------------------------------------------
// ISO: cost-model isolation between WhatIf objects.
// ---------------------------------------------------------------------------

void test_whatif_cost_model_isolation(const Fixture& fx)
{
    const Workload wl = walk_workload();
    AdvisorParams unit = fx.params;
    unit.c_q = 1.0;
    unit.c_compact = 1.0;
    int mismatches = 0;
    double worst = 0.0;
    for (const Candidate* fk : {&fx.fk_idx1, &fx.fk_lex_val})
    {
        for (int64_t m = 0; m <= kFactRows; m += kCoarseStride)
        {
            const DataStats stats = fx.stats_at(m);
            Design with_fk{{"bgf", fk}};
            double alone = 0.0;
            {
                WhatIf w(wl, fx.view, stats, fx.params);
                alone = w.gain(fx.pk, with_fk);
            }
            WhatIf first(wl, fx.view, stats, fx.params);
            WhatIf second(wl, fx.view, stats, unit);
            const double shared = first.gain(fx.pk, with_fk);
            const double diff = std::abs(shared - alone);
            if (diff > kRelTol * std::max(1.0, std::abs(alone))) ++mismatches;
            worst = std::max(worst, diff);
        }
    }
    set_deployed_ratios(fx.params);
    std::cout << "GATE ISO mismatches=" << mismatches << " worst_diff=" << std::llround(worst)
              << "\n";
    REQUIRE(mismatches == 0,
            "ISO a second WhatIf's cost model never changes the first one's gains");
}


// ---------------------------------------------------------------------------
// F5: delta_bound covers every member's forced endpoint step.
// ---------------------------------------------------------------------------


/// `aux` with every probe window pinned at the table's public bound N - 1,
/// plus `step` rows on the probed table (the delta helper's forced windows).
AuxEntry forced_copy(const AuxEntry& aux, int64_t rows, int64_t step)
{
    AuxEntry copy = aux;
    std::visit(
        [&](auto& d)
        {
            using T = std::decay_t<decltype(d)>;
            if constexpr (std::is_same_v<T, DpRangeTreeDescriptor>
                          || std::is_same_v<T, HilbertDescriptor>
                          || std::is_same_v<T, SpecialIndexDescriptor>)
            {
                d.forced_window_rows = rows + step;
                d.forced_probe_delta = step;
            }
        },
        copy.descriptor);
    return copy;
}

struct ForcedPrice
{
    bool runnable = false;
    double price = 0.0;
};

ForcedPrice forced_member_price(const Fixture& fx, const Candidate& fk,
                                const std::vector<int64_t>& member,
                                const std::string& probe_table, int64_t step, bool apply_force)
{
    ForcedPrice out;
    const DataStats stats = fx.stats_at(0);
    AuxEntry pk_aux;
    AuxEntry fk_aux;
    std::string err;
    if (!make_hypothetical_aux(fx.pk, fx.schema_of("bgd"), stats.tables.at("bgd"), fx.params,
                               pk_aux, err)
        || !make_hypothetical_aux(fk, fx.schema_of("bgf"), stats.tables.at("bgf"), fx.params,
                                  fk_aux, err))
    {
        return out;
    }
    auto forced = [&](const AuxEntry& aux, const std::string& table)
    {
        const int64_t rows = std::max<int64_t>(fx.schema_of(table).row_count, 1) - 1;
        return forced_copy(aux, rows, table == probe_table ? step : 0);
    };
    const AuxEntry pk_forced = forced(pk_aux, "bgd");
    const AuxEntry fk_forced = forced(fk_aux, "bgf");
    auto& catalog = Catalog::instance();
    catalog.register_auxiliary(pk_forced);
    catalog.register_auxiliary(fk_forced);
    set_deployed_ratios(fx.params);
    {
        PlannerForceScope apply(PlannerForceScope::Flag::kIndexApply, apply_force);
        BucketFamilyMemberScope pin(member);
        LoweredPlan plan;
        if (lower_orq(kWalkSql, plan, err))
        {
            const BucketFamilyLowering seen = last_bucket_family_lowering();
            out.runnable = seen.sites == 1 && seen.member_runnable;
            out.price = price_plan(plan, catalog, fx.params);
        }
    }
    catalog.unregister_auxiliary(pk_forced.name);
    catalog.unregister_auxiliary(fk_forced.name);
    return out;
}

void test_delta_bound_covers_every_member(const Fixture& fx)
{
    const Workload wl = walk_workload();
    struct Kind
    {
        std::string tag;
        const Candidate* fk;
    };
    const std::vector<Kind> kinds = {{"idx1", &fx.fk_idx1},
                                     {"lex", &fx.fk_lex_val},
                                     {"lexflag", &fx.fk_lex_flag},
                                     {"flat", &fx.fk_flat}};
    const std::vector<std::vector<int64_t>> members = bucket_family_members(1);
    REQUIRE(members.size() == 7, "F5 the one-site family is plain plus K = 1..32");
    for (const auto& kind : kinds)
    {
        const Candidate& fk = *kind.fk;
        const std::vector<Candidate> cands = {fx.pk, fk};
        double delta = 0.0;
        {
            const DataStats stats = fx.stats_at(0);
            WhatIf w(wl, fx.view, stats, fx.params);
            w.enable_join_phantoms(cands);
            delta = w.delta_bound(cands);
        }
        for (const std::string probe : {"bgf", "bgd"})
        {
            for (const auto& member : members)
            {
                double step = 0.0;
                int unrunnable = 0;
                for (const bool apply_force : {false, true})
                {
                    const ForcedPrice base =
                        forced_member_price(fx, fk, member, probe, 0, apply_force);
                    const ForcedPrice moved =
                        forced_member_price(fx, fk, member, probe, 1, apply_force);
                    if (!base.runnable || !moved.runnable)
                    {
                        ++unrunnable;
                        continue;
                    }
                    step = std::max(step, std::abs(moved.price - base.price));
                }
                const std::string label = member[0] > 0 ? "K" + std::to_string(member[0]) : "plain";
                std::cout << "GATE F5 fk=" << (fx.pk_tag + kind.tag) << " probe=" << probe
                          << " member=" << label << " forced_step=" << step
                          << " 4x=" << 4.0 * step << " delta=" << delta
                          << " ratio=" << (delta > 0 ? 4.0 * step / delta : 0.0)
                          << " unrunnable_flavours=" << unrunnable << "\n";
                const bool pruned = member[0] > 0 && member_pruned_on_fixture(member[0]);
                REQUIRE(unrunnable == (pruned ? 2 : 0),
                        "F5." + (fx.pk_tag + kind.tag) + "." + probe + "." + label
                            + (pruned ? " member finer than a leading bin is out of the family"
                                      : " member runs at forced windows"));
                REQUIRE(4.0 * step <= delta * (1.0 + kRelTol),
                        "F5." + (fx.pk_tag + kind.tag) + "." + probe + "." + label
                            + " delta_bound covers the member's forced endpoint step");
            }
        }
    }
}

// ---------------------------------------------------------------------------
// H: bucket windows move by at most 2 x nu per replaced row.
// ---------------------------------------------------------------------------

/// The grid-wide bin multiplicity nu of `aux` (dp_range_tree or lex) on the
/// K-bucket grid [lo0, hi0]: the largest number of buckets one join-key bin
/// overlaps. Recomputed here from the public descriptor geometry.
int64_t bin_multiplicity(const AuxEntry& aux, int64_t lo0, int64_t hi0, int64_t width,
                         int64_t grid_buckets)
{
    int64_t bin_min = 0;
    int64_t bin_width = 0;
    int64_t bins = 0;
    if (const auto* d = std::get_if<DpRangeTreeDescriptor>(&aux.descriptor))
    {
        bin_min = d->domain_min;
        bin_width = d->bin_width;
        bins = d->num_bins;
    }
    else if (const auto* f = std::get_if<SpecialIndexDescriptor>(&aux.descriptor))
    {
        bin_min = f->domain_min;
        bin_width = f->bin_width;
        bins = f->num_bins;
    }
    else if (const auto* h = std::get_if<HilbertDescriptor>(&aux.descriptor))
    {
        if (aux.kind == IndexKind::kHilbert) return grid_buckets;
        bin_min = h->ordered_domain_min[0];
        bin_width = h->ordered_bin_widths[0];
        bins = int64_t{1} << h->hilbert_bits;
    }
    int64_t worst = 1;
    for (int64_t j = 0; j < bins; ++j)
    {
        const int64_t b_lo = std::max(lo0, bin_min + j * bin_width);
        const int64_t b_hi = std::min(hi0, bin_min + (j + 1) * bin_width - 1);
        if (b_lo > b_hi) continue;
        worst = std::max(worst, (b_hi - lo0) / width - (b_lo - lo0) / width + 1);
    }
    return std::min(worst, grid_buckets);
}

/// Per-bucket window sizes of `table`'s side in a bucketed plan, by bucket.
std::vector<int64_t> bucket_window_sizes(const LoweredPlan& plan, const std::string& table)
{
    std::vector<int64_t> sizes;
    for (const auto& step : plan.steps)
    {
        if (step.op != PhysicalOp::kIndexGather || step.bucket < 0
            || step.table != table)
        {
            continue;
        }
        const auto b = static_cast<size_t>(step.bucket);
        if (sizes.size() <= b) sizes.resize(b + 1, 0);
        for (const auto& [off, size] : step.windows)
        {
            (void)off;
            sizes[b] += size;
        }
    }
    return sizes;
}

void test_bucket_window_multiplicity(const Fixture& fx)
{
    struct Kind
    {
        std::string tag;
        const Candidate* fk;
    };
    const std::vector<Kind> kinds = {{"idx1", &fx.fk_idx1},
                                     {"lex", &fx.fk_lex_val},
                                     {"lexflag", &fx.fk_lex_flag},
                                     {"flat", &fx.fk_flat}};
    const std::vector<int64_t> walk = {0, 1000, 70000, kFactRows - 2};
    for (const auto& kind : kinds)
    {
        for (const int64_t k : kFamilyK)
        {
            int64_t worst_move = 0;
            int64_t nu = 0;
            int checked = 0;
            int64_t max_window = 0;
            for (const int64_t m : walk)
            {
                std::vector<int64_t> sizes[2];
                for (int side = 0; side < 2; ++side)
                {
                    const DataStats stats = fx.stats_at(m + side);
                    AuxEntry pk_aux;
                    AuxEntry fk_aux;
                    std::string err;
                    if (!make_hypothetical_aux(fx.pk, fx.schema_of("bgd"),
                                               stats.tables.at("bgd"), fx.params, pk_aux, err)
                        || !make_hypothetical_aux(*kind.fk, fx.schema_of("bgf"),
                                                  stats.tables.at("bgf"), fx.params, fk_aux, err))
                    {
                        break;
                    }
                    auto& catalog = Catalog::instance();
                    catalog.register_auxiliary(pk_aux);
                    catalog.register_auxiliary(fk_aux);
                    set_deployed_ratios(fx.params);
                    LoweredPlan plan;
                    {
                        BucketFamilyMemberScope pin({k});
                        if (lower_orq(kWalkSql, plan, err)
                            && last_bucket_family_lowering().member_runnable)
                        {
                            sizes[side] = bucket_window_sizes(plan, "bgf");
                        }
                    }
                    if (side == 0)
                    {
                        // Grid of the rewrite: both keys share the declared domain
                        // [0, 4095], whose 4,096 values are a whole number of bins
                        // on every fixture index, so lo0 = 0 and hi0 = 4095.
                        const int64_t span = kDimRows;
                        const int64_t width = (span + k - 1) / k;
                        const int64_t grid = std::min(k, (span + width - 1) / width);
                        nu = bin_multiplicity(fk_aux, 0, kDimRows - 1, width, grid);
                    }
                    catalog.unregister_auxiliary(pk_aux.name);
                    catalog.unregister_auxiliary(fk_aux.name);
                }
                if (sizes[0].empty() || sizes[0].size() != sizes[1].size()) continue;
                ++checked;
                // Every priced bucket window is at most the table's public row
                // count (the forced endpoint step uses this).
                for (const auto& side_sizes : sizes)
                {
                    for (const int64_t w : side_sizes)
                    {
                        max_window = std::max(max_window, w);
                    }
                }
                int64_t move = 0;
                for (size_t b = 0; b < sizes[0].size(); ++b)
                {
                    move += std::abs(sizes[1][b] - sizes[0][b]);
                }
                worst_move = std::max(worst_move, move);
            }
            std::cout << "GATE H fk=" << (fx.pk_tag + kind.tag) << " K=" << k << " nu=" << nu
                      << " worst_window_move=" << worst_move << " pairs=" << checked << "\n";
            if (member_pruned_on_fixture(k))
            {
                REQUIRE(checked == 0, "H." + (fx.pk_tag + kind.tag) + ".K" + std::to_string(k)
                                          + " a member finer than a leading bin never lowers");
                continue;
            }
            REQUIRE(checked == static_cast<int>(walk.size()),
                    "H." + (fx.pk_tag + kind.tag) + ".K" + std::to_string(k) + " every neighbour pair lowers");
            REQUIRE(worst_move <= 2 * nu,
                    "H." + (fx.pk_tag + kind.tag) + ".K" + std::to_string(k)
                        + " one replaced row moves the bucket windows by at most 2 x nu");
            if (kind.tag == "flat")
            {
                REQUIRE(max_window <= kFactRows,
                        "H." + (fx.pk_tag + kind.tag) + ".K" + std::to_string(k)
                            + " every priced flat bucket window is at most N");
            }
        }
    }
}


// ---------------------------------------------------------------------------
// TEQ: a flat side's delta_bound equals the IDX1 side's.
// ---------------------------------------------------------------------------

/// delta_bound's forced plans read windows only through the forced hooks and
/// a flat index has the IDX1 grid on the same column, so with join phantoms
/// off every flat pairing must give exactly the IDX1 pair's bound. With phantoms on, a
/// flat pair bootstraps through flat phantoms only (mixed pairs get none), and must
/// again match the IDX1 pair.
void test_flat_delta_equals_idx1(const Fixture& fx)
{
    const Workload wl = walk_workload();
    const Candidate pk_flat{IndexType::kFlat, "bgd", {"id"}};
    const DataStats stats = fx.stats_at(0);
    for (const bool phantoms : {false, true})
    {
        auto bound = [&](const std::vector<Candidate>& cands)
        {
            WhatIf w(wl, fx.view, stats, fx.params);
            if (phantoms) w.enable_join_phantoms(cands);
            return w.delta_bound(cands);
        };
        const double ref = bound({fx.pk, fx.fk_idx1});
        const double flat_flat = bound({pk_flat, fx.fk_flat});
        const double flat_pk = phantoms ? ref : bound({pk_flat, fx.fk_idx1});
        const double flat_fk = phantoms ? ref : bound({fx.pk, fx.fk_flat});
        std::cout << "GATE TEQ phantoms=" << phantoms << " idx1=" << ref
                  << " flat_flat=" << flat_flat << " flat_pk=" << flat_pk
                  << " flat_fk=" << flat_fk << std::endl;
        REQUIRE(ref > 0.0 && flat_flat == ref,
                std::string("TEQ flat pair delta_bound = IDX1 pair, phantoms ")
                    + (phantoms ? "on" : "off"));
        REQUIRE(flat_pk == ref && flat_fk == ref,
                "TEQ mixed flat/IDX1 pairs: delta_bound = IDX1 pair (phantoms off)");
    }
}

// ---------------------------------------------------------------------------
// Hooks and diagnostics of the family driver.
// ---------------------------------------------------------------------------

struct Lowered
{
    bool ok = false;
    LoweredPlan plan;
    std::vector<std::string> reasons; // bucket_join entries, in site order
};

/// Lowers `sql` under the caller's scopes with the PK index and `fk` over D_0.
Lowered lower_with_fixture_indexes(const Fixture& fx, const std::string& sql, const Candidate& fk)
{
    Lowered out;
    const DataStats stats = fx.stats_at(0);
    AuxEntry pk_aux;
    AuxEntry fk_aux;
    std::string err;
    if (!make_hypothetical_aux(fx.pk, fx.schema_of("bgd"), stats.tables.at("bgd"), fx.params,
                               pk_aux, err)
        || !make_hypothetical_aux(fk, fx.schema_of("bgf"), stats.tables.at("bgf"), fx.params,
                                  fk_aux, err))
    {
        return out;
    }
    auto& catalog = Catalog::instance();
    catalog.register_auxiliary(pk_aux);
    catalog.register_auxiliary(fk_aux);
    set_deployed_ratios(fx.params);
    out.ok = lower_orq(sql, out.plan, err);
    for (const auto& rw : out.plan.auxiliary_rewrites)
    {
        if (rw.kind == "bucket_join") out.reasons.push_back(rw.reason);
    }
    catalog.unregister_auxiliary(pk_aux.name);
    catalog.unregister_auxiliary(fk_aux.name);
    return out;
}

bool contains(const std::string& text, const std::string& part)
{
    return text.find(part) != std::string::npos;
}

void test_bucket_family_pins(const Fixture& fx)
{
    const std::string sql =
        "select cat, sum(val) from bgf join bgd on did = id where flag < 4 group by cat";
    auto report = [](const std::string& tag, const Lowered& l)
    {
        std::cout << "GATE PIN " << tag << " ok=" << l.ok
                  << " shape=" << shape_label(shape_of(l.plan)) << " reason=\"" << (l.reasons.empty() ? "" : l.reasons.front()) << "\"\n";
    };
    {
        const Lowered free = lower_with_fixture_indexes(fx, sql, fx.fk_idx1);
        report("free", free);
        const Shape s = shape_of(free.plan);
        REQUIRE(free.ok && free.reasons.size() == 1, "PIN.free one bucket_join entry");
        REQUIRE(!free.reasons.empty() && contains(free.reasons.front(), "price-min"),
                "PIN.free reason carries the family summary");
        REQUIRE(!free.reasons.empty() && contains(free.reasons.front(), "vs plain"),
                "PIN.free reason carries the plain price");
        REQUIRE(!s.applied || (!free.reasons.empty()
                               && contains(free.reasons.front(),
                                           std::to_string(s.buckets) + " buckets")),
                "PIN.free applied reason states the emitted bucket count");
    }
    {
        const BucketFamilyMemberScope pin({0});
        const Lowered l = lower_with_fixture_indexes(fx, sql, fx.fk_idx1);
        report("plain", l);
        REQUIRE(l.ok && !shape_of(l.plan).applied, "PIN.plain lowers the plain join");
    }
    {
        const BucketFamilyMemberScope pin({8});
        const Lowered l = lower_with_fixture_indexes(fx, sql, fx.fk_idx1);
        report("K8", l);
        REQUIRE(l.ok && shape_of(l.plan).applied && shape_of(l.plan).buckets == 8,
                "PIN.K8 lowers the 8-bucket grid");
    }
}

// ---------------------------------------------------------------------------
// Two bucket-join sites: the family is the product of per-site members.
// ---------------------------------------------------------------------------

void test_two_site_family(const Fixture& fx)
{
    const std::vector<std::string> candidates = {
        "select cat, sum(val) from bgf join bgd on did = id where val < (select sum(val) from bgf "
        "join bgd on did = id where cat = 1) group by cat",
        "select cat, count(*) from bgf join bgd on did = id where flag < (select count(*) from "
        "bgf join bgd on did = id where cat = 2) group by cat",
        "select sum(val) from bgf join bgd on did = id where cat = 1 and val < (select sum(val) "
        "from bgf join bgd on did = id where cat = 2)",
    };
    for (const std::string& sql : candidates)
    {
        const Lowered free = lower_with_fixture_indexes(fx, sql, fx.fk_idx1);
        const BucketFamilyLowering seen = last_bucket_family_lowering();
        std::cout << "GATE TWO probe ok=" << free.ok << " sites=" << seen.sites
                  << " entries=" << free.reasons.size() << " sql=\"" << sql << "\"\n";
        if (!free.ok || seen.sites != 2) continue;

        const DataStats stats = fx.stats_at(0);
        AuxEntry pk_aux;
        AuxEntry fk_aux;
        std::string err;
        REQUIRE(make_hypothetical_aux(fx.pk, fx.schema_of("bgd"), stats.tables.at("bgd"),
                                      fx.params, pk_aux, err)
                    && make_hypothetical_aux(fx.fk_idx1, fx.schema_of("bgf"),
                                             stats.tables.at("bgf"), fx.params, fk_aux, err),
                "TWO aux build");
        auto& catalog = Catalog::instance();
        catalog.register_auxiliary(pk_aux);
        catalog.register_auxiliary(fk_aux);
        set_deployed_ratios(fx.params);
        LoweredPlan gated;
        REQUIRE(lower_orq(sql, gated, err), "TWO gated lowering");
        const double gated_price = price_plan(gated, catalog, fx.params);
        const std::vector<std::vector<int64_t>> members = bucket_family_members(2);
        double best = std::numeric_limits<double>::infinity();
        int runnable = 0;
        for (const auto& member : members)
        {
            const BucketFamilyMemberScope pin(member);
            LoweredPlan p;
            if (!lower_orq(sql, p, err) || !last_bucket_family_lowering().member_runnable)
            {
                continue;
            }
            ++runnable;
            best = std::min(best, price_plan(p, catalog, fx.params));
        }
        catalog.unregister_auxiliary(pk_aux.name);
        catalog.unregister_auxiliary(fk_aux.name);
        std::cout << "GATE TWO members=" << members.size() << " runnable=" << runnable
                  << " gated=" << std::llround(gated_price) << " min=" << std::llround(best)
                  << "\n";
        REQUIRE(members.size() == 49, "TWO the two-site family is the 7 x 7 product");
        REQUIRE(free.reasons.size() == 2, "TWO one bucket_join entry per site");
        REQUIRE(runnable >= 2, "TWO at least two runnable members");
        REQUIRE(gated_price <= best * (1.0 + kRelTol), "TWO emitted plan is the product-family min");
        return;
    }
    REQUIRE(false, "TWO some candidate query lowers with two bucket-join sites");
}

} // namespace

int main()
{
    for (const char* name : kGuardedEnv)
    {
        if (std::getenv(name) != nullptr)
        {
            std::cerr << "privdex_bucket_gate_test: unset " << name
                      << " first; it changes gate behaviour or the cost constants\n";
            return 2;
        }
    }
    const auto t0 = std::chrono::steady_clock::now();
    const Fixture fx;
    set_deployed_ratios(fx.params);
    std::cout << "GATE fixture dim=" << kDimRows << " fact=" << kFactRows
              << " eps_idx=" << fx.params.eps_idx << " delta=" << fx.params.delta_total
              << " c_q=" << fx.params.c_q << " c_compact=" << fx.params.c_compact
              << " c_pair=" << fx.params.c_pair << " rows_per_bin=" << fx.params.rows_per_bin
              << "\n";

    test_bucket_gate_is_family_price_min(fx);
    test_delta_bound_bucket_gate_neighbors(fx);
    test_delta_bound_covers_each_bucket_branch(fx);
    test_whatif_cost_model_isolation(fx);
    test_delta_bound_covers_every_member(fx);
    test_bucket_window_multiplicity(fx);
    test_bucket_family_pins(fx);
    test_two_site_family(fx);

    // The same properties with a flat PK side (and, through the kinds
    // lists above, a flat FK side).
    test_flat_delta_equals_idx1(fx);
    Fixture fx_flat = fx;
    fx_flat.pk = Candidate{IndexType::kFlat, "bgd", {"id"}};
    fx_flat.pk_tag = "pkflat-";
    test_delta_bound_bucket_gate_neighbors(fx_flat);
    test_delta_bound_covers_each_bucket_branch(fx_flat);
    test_delta_bound_covers_every_member(fx_flat);
    test_bucket_window_multiplicity(fx_flat);

    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::cout << "GATE total_ms=" << std::llround(ms) << "\n";
    if (g_failures == 0)
    {
        std::cout << "[bucket_gate_test] all passed\n";
        return 0;
    }
    std::cerr << "[bucket_gate_test] " << g_failures << " FAILURES\n";
    return 1;
}
