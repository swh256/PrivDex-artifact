#include "privdex/advisor/whatif.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

#include "privdex/advisor/hypothetical.h"
#include "privdex/advisor/parallel_for.h"
#include "privdex/dp/laplace.h"
#include "privdex/planner/lowering.h"
#include "privdex/planner/plan_price.h"
#include "privdex/planner/secure_ir.h"

namespace privdex::advisor
{

namespace
{

/// Lower one bound query exactly as the production pipeline would
/// (sql_pipeline.cpp): the general join tree consumed by both routes. The
/// planner's price-based choices use THIS cost model (a thread-local scope),
/// never another WhatIf's constants left in the process-wide defaults.
bool lower_query(const BoundQuery& q,
                 const AdvisorParams& params,
                 ExecutionRoute route,
                 LoweredPlan& plan_out,
                 std::string& error_out)
{
    const PlannerCostScope cost_scope(cost_model_of(params));
    auto ir = build_ir(q, &Catalog::instance(), error_out);
    if (!ir) return false;
    error_out.clear();
    plan_out = lower_ir(*ir, &Catalog::instance(), route, error_out);
    return error_out.empty();
}

} // namespace

int64_t DataStats::row_count(const std::string& table) const
{
    auto it = tables.find(table);
    return it == tables.end() ? 0 : it->second.row_count;
}

WhatIf::WhatIf(const Workload& workload,
               const SchemaView& schema,
               const DataStats& stats,
               const AdvisorParams& params)
    : workload_(workload), schema_(schema), stats_(stats), params_(params)
{
    // Metadata-only table entries, mirroring the production snapshot load.
    auto& catalog = Catalog::instance();
    for (const auto& ts : schema_.tables)
    {
        catalog.register_table(make_hypothetical_table(ts));
    }

    // Lowering's price-based plan choices (bucket-join plan family, degree
    // compaction) use this object's cost model through the PlannerCostScope
    // that lower_query opens; nothing is written to the process-wide
    // defaults, so other WhatIf objects and the service are unaffected.

    // Physical join endpoints of the workload (queries are public), the
    // domain over which enable_join_phantoms admits phantom partners.
    for (const auto& wq : workload_)
    {
        const BoundQuery& q = wq.bound;
        std::map<std::string, std::string> alias2table;
        for (const auto& ref : q.tables)
        {
            alias2table[ref.alias.empty() ? ref.table : ref.alias] = ref.table;
            alias2table.emplace(ref.table, ref.table);
        }
        auto physical = [&](const std::string& name)
        {
            auto it = alias2table.find(name);
            return it == alias2table.end() ? name : it->second;
        };
        auto add_edge = [&](const std::string& lt, const std::string& lc,
                            const std::string& rt, const std::string& rc)
        {
            join_edges_[{lt, lc}].insert({rt, rc});
            join_edges_[{rt, rc}].insert({lt, lc});
        };
        for (const auto& e : q.join_edges)
        {
            add_edge(physical(e.left.table), e.left.column,
                     physical(e.right.table), e.right.column);
        }
    }

    // Baseline (empty-design) cost per query. Queries that do not lower even
    // without indexes contribute equally to every design and are excluded.
    const ExecutionRoute route = params_.execution_route;
    baseline_cost_.resize(workload_.size(), 0.0);
    query_usable_.resize(workload_.size(), false);
    for (size_t i = 0; i < workload_.size(); ++i)
    {
        LoweredPlan plan;
        std::string err;
        if (lower_query(workload_[i].bound, params_, route, plan, err))
        {
            baseline_cost_[i] = price_plan(plan, catalog, params_);
            query_usable_[i] = true;
        }
        else
        {
            std::cerr << "what-if: query " << i
                      << " excluded (does not lower without indexes): " << err
                      << "\n";
        }
    }
}

const AuxEntry* WhatIf::aux_for(const Candidate& cand) const
{
    std::lock_guard<std::mutex> lock(aux_mu_);
    const CandidateKey key{cand.table, identity_tag(cand.type), cand.attrs};
    auto hit = aux_cache_.find(key);
    if (hit != aux_cache_.end()) return &hit->second;
    if (aux_failed_.count(key)) return nullptr;

    const TableSchema* ts = schema_.find(cand.table);
    auto dit = stats_.tables.find(cand.table);
    std::string err;
    AuxEntry aux;
    if (ts == nullptr || dit == stats_.tables.end()
        || !make_hypothetical_aux(cand, *ts, dit->second, params_, aux, err))
    {
        std::cerr << "what-if: candidate on " << cand.table
                  << " has no buildable index (" << err << "); it prices as"
                  << " a plain scan\n";
        aux_failed_.insert(key);
        return nullptr;
    }
    auto [it, inserted] = aux_cache_.emplace(key, std::move(aux));
    (void)inserted;
    return &it->second;
}

void WhatIf::enable_join_phantoms(const std::vector<Candidate>& candidates)
{
    // A counterpart is admissible only if some candidate could really index
    // it on the join key (leading attribute), so that a later round can complete
    // the pair.
    // Per structure class (see the header): flat candidates admit flat
    // phantoms, every other candidate IDX1 phantoms.
    std::set<std::pair<std::string, std::string>> indexable;
    std::set<std::pair<std::string, std::string>> flat_indexable;
    for (const Candidate& c : candidates)
    {
        if (c.attrs.empty()) continue;
        (c.is_flat() ? flat_indexable : indexable).insert({c.table, c.attrs.front()});
    }
    phantom_partners_.clear();
    flat_phantom_partners_.clear();
    for (const auto& [endpoint, partners] : join_edges_)
    {
        for (const auto& partner : partners)
        {
            if (indexable.count(partner))
            {
                phantom_partners_[endpoint].insert(partner);
            }
            if (flat_indexable.count(partner))
            {
                flat_phantom_partners_[endpoint].insert(partner);
            }
        }
    }
}

const AuxEntry* WhatIf::phantom_for(const std::string& table,
                                    const std::string& column,
                                    bool flat) const
{
    std::lock_guard<std::mutex> lock(aux_mu_);
    const PhantomKey key{table, column, flat};
    auto hit = phantom_cache_.find(key);
    if (hit != phantom_cache_.end()) return &hit->second;
    if (phantom_failed_.count(key)) return nullptr;

    const TableSchema* ts = schema_.find(table);
    const ColumnInfo* ci = ts ? ts->find(column) : nullptr;
    if (ts == nullptr || ci == nullptr || !ci->domain_known()
        || ts->row_count <= 0)
    {
        phantom_failed_.insert(key);
        return nullptr;
    }

    // Uniform placeholder column: the PUBLIC row count spread evenly over the
    // declared domain. Both inputs are public, so the phantom (and every plan
    // priced through it) is data-independent.
    const int64_t n = ts->row_count;
    const double span =
        static_cast<double>(ci->domain_max) - static_cast<double>(ci->domain_min);
    DataStats::Table uniform;
    uniform.row_count = n;
    std::vector<int64_t> values(static_cast<size_t>(n));
    for (int64_t i = 0; i < n; ++i)
    {
        const double frac =
            n > 1 ? static_cast<double>(i) / static_cast<double>(n - 1) : 0.0;
        values[static_cast<size_t>(i)] =
            ci->domain_min + static_cast<int64_t>(span * frac);
    }
    uniform.columns[column] = std::move(values);

    Candidate ghost;
    ghost.type = flat ? IndexType::kFlat : IndexType::kIdx1;
    ghost.table = table;
    ghost.attrs = {column};
    AuxEntry aux;
    std::string err;
    if (!make_hypothetical_aux(ghost, *ts, uniform, params_, aux, err))
    {
        std::cerr << "what-if: join phantom on " << table << "." << column
                  << " not buildable (" << err << "); the join prices without"
                  << " it\n";
        phantom_failed_.insert(key);
        return nullptr;
    }
    // Distinct name: the same column may also carry a REAL candidate's
    // hypothetical aux, and catalog registration is keyed by name.
    aux.name = "whatif_phantom_" + table + "_" + column + (flat ? "__flat" : "");
    auto [it, inserted] = phantom_cache_.emplace(key, std::move(aux));
    (void)inserted;
    return &it->second;
}

std::vector<const AuxEntry*> WhatIf::phantoms_for(const Candidate& x,
                                                  const Design& current) const
{
    std::vector<const AuxEntry*> out;
    const auto& partners_of = x.is_flat() ? flat_phantom_partners_ : phantom_partners_;
    for (const std::string& attr : x.attrs)
    {
        auto pit = partners_of.find({x.table, attr});
        if (pit == partners_of.end()) continue;
        for (const auto& [table, column] : pit->second)
        {
            if (table == x.table) continue;
            auto slot = current.find(table);
            if (slot != current.end() && slot->second != nullptr) continue;
            const AuxEntry* ph = phantom_for(table, column, x.is_flat());
            if (ph == nullptr) continue;
            if (std::none_of(out.begin(), out.end(), [&](const AuxEntry* a)
                             { return a->name == ph->name; }))
            {
                out.push_back(ph);
            }
        }
    }
    return out;
}

double WhatIf::workload_cost(const Design& applied,
                             const std::vector<const AuxEntry*>& extra) const
{
    // Resolve the design to its hypothetical auxiliaries (cache key).
    std::vector<const AuxEntry*> auxes;
    for (const auto& [table, cand] : applied)
    {
        (void)table;
        if (cand == nullptr) continue;
        const AuxEntry* aux = aux_for(*cand);
        if (aux != nullptr) auxes.push_back(aux);
    }
    auxes.insert(auxes.end(), extra.begin(), extra.end());
    std::vector<std::string> cache_key;
    cache_key.reserve(auxes.size());
    for (const AuxEntry* a : auxes) cache_key.push_back(a->name);
    std::sort(cache_key.begin(), cache_key.end());
    // Under the diagnostic trace, reprice instead of returning the memo so
    // the per-step lines are actually emitted.
    if (std::getenv("PRIVDEX_WHATIF_TRACE") == nullptr)
    {
        std::lock_guard<std::mutex> lock(cost_mu_);
        auto cached = cost_cache_.find(cache_key);
        if (cached != cost_cache_.end()) return cached->second;
    }

    auto& catalog = Catalog::instance();
    for (const AuxEntry* a : auxes) catalog.register_auxiliary(*a);

    const bool trace = std::getenv("PRIVDEX_WHATIF_TRACE") != nullptr;
    if (trace)
    {
        std::cerr << "[whatif] design:";
        for (const std::string& n : cache_key) std::cerr << " " << n;
        std::cerr << "\n";
    }
    const ExecutionRoute route = params_.execution_route;
    double total = 0.0;
    for (size_t i = 0; i < workload_.size(); ++i)
    {
        if (!query_usable_[i]) continue;
        if (trace) std::cerr << "  [whatif] query " << i << ":\n";
        LoweredPlan plan;
        std::string err;
        // A query without a plan under this design keeps its baseline cost, so the
        // design earns no gain (and no penalty) on it.
        const double c =
            lower_query(workload_[i].bound, params_, route, plan, err)
                ? price_plan(plan, catalog, params_)
                : baseline_cost_[i];
        if (trace)
        {
            std::cerr << "  [whatif] query " << i << " cost=" << c
                      << " baseline=" << baseline_cost_[i] << "\n";
        }
        total += workload_[i].weight * c;
    }

    for (const AuxEntry* a : auxes) catalog.unregister_auxiliary(a->name);

    {
        std::lock_guard<std::mutex> lock(cost_mu_);
        cost_cache_.emplace(std::move(cache_key), total);
    }
    return total;
}

double WhatIf::estimate_cost(const Design& applied) const
{
    return workload_cost(applied);
}

double WhatIf::baseline_workload_cost() const
{
    double total = 0.0;
    for (size_t i = 0; i < workload_.size(); ++i)
    {
        if (query_usable_[i]) total += workload_[i].weight * baseline_cost_[i];
    }
    return total;
}

namespace
{

/// Copy an auxiliary with its probe windows pinned to `rows`, of which
/// `probe_delta` are the neighbour step being priced (sensitivity bound only; every
/// hypothetical descriptor kind carries the hooks).
AuxEntry forced_aux_copy(const AuxEntry& aux, int64_t rows, int64_t probe_delta)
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
                d.forced_window_rows = rows;
                d.forced_probe_delta = probe_delta;
            }
        },
        copy.descriptor);
    return copy;
}

/// Largest canonical left-prefix sum of the per-node offsets (upper - lower)
/// of a heap-layout bound-tree pair. In expectation mode every node is its
/// exact count plus fixed noise locations (derived nodes: sums of children),
/// so the offsets -- and this maximum -- are data-independent.
int64_t max_prefix_offset(const std::vector<int64_t>& lower,
                          const std::vector<int64_t>& upper)
{
    const int64_t leaves = static_cast<int64_t>(lower.size()) / 2;
    if (leaves < 1 || upper.size() != lower.size()) return 0;
    auto offset = [&](int64_t v)
    {
        return upper[static_cast<size_t>(v)] - lower[static_cast<size_t>(v)];
    };
    int64_t best = offset(1);
    for (int64_t k = 1; k < leaves; ++k)
    {
        int64_t sum = 0;
        for (int64_t v = leaves + k; v > 1; v >>= 1)
        {
            if (v & 1) sum += offset(v - 1);
        }
        best = std::max(best, sum);
    }
    return best;
}

/// Where delta_bound pins the forced windows (PRIVDEX_DELTA_EVAL, a
/// diagnostic; never set in production -- selection_round_delta pins kUpper
/// through eval_point instead): "endpoint" (unset) is the deployed
/// N-1 -> N step; "upper" moves the base to N - 1 + public_window_pad_bound,
/// the top of the window sizes an expectation-mode probe can price;
/// "frac:<f>" takes the step at floor(f * (N - 1)).
struct DeltaEval
{
    enum class Mode
    {
        kEndpoint,
        kUpper,
        kFraction,
    };
    Mode mode = Mode::kEndpoint;
    double fraction = 1.0;
};

// Read on every call (not cached) so tests can switch modes in one process.
DeltaEval delta_eval()
{
    DeltaEval e;
    const char* env = std::getenv("PRIVDEX_DELTA_EVAL");
    if (env == nullptr) return e;
    const std::string v(env);
    if (v == "endpoint") return e;
    if (v == "upper")
    {
        e.mode = DeltaEval::Mode::kUpper;
        return e;
    }
    if (v.rfind("frac:", 0) == 0)
    {
        size_t used = 0;
        const std::string num = v.substr(5);
        e.fraction = num.empty() ? -1.0 : std::stod(num, &used);
        if (used == num.size() && e.fraction >= 0.0 && e.fraction <= 1.0)
        {
            e.mode = DeltaEval::Mode::kFraction;
            return e;
        }
    }
    throw std::invalid_argument("PRIVDEX_DELTA_EVAL='" + v
                                + "': expected endpoint, upper or frac:<f> with 0 <= f <= 1");
}

/// The evaluation point of one forced pricing call: the upper point when
/// `pin_upper` (selection_round_delta, which must not depend on an environment
/// switch), else PRIVDEX_DELTA_EVAL (delta_bound and the audit of a finished run).
DeltaEval eval_point(bool pin_upper)
{
    if (!pin_upper) return delta_eval();
    DeltaEval e;
    e.mode = DeltaEval::Mode::kUpper;
    return e;
}

/// PRIVDEX_DELTA_SHAPES=scored (diagnostic): delta_bound also covers pairs with
/// phantoms, C({x, y} + phantoms_for(x, {y})). The per-round bound
/// (round_delta_bound) always covers the phantoms of the designs that its round
/// scores. Unset or "deployed": pairs without phantoms.
bool delta_scored_shapes()
{
    const char* env = std::getenv("PRIVDEX_DELTA_SHAPES");
    if (env == nullptr) return false;
    const std::string v(env);
    if (v == "deployed") return false;
    if (v == "scored") return true;
    throw std::invalid_argument("PRIVDEX_DELTA_SHAPES='" + v
                                + "': expected deployed or scored");
}

/// Pads priced at the upper point (PRIVDEX_DELTA_EVAL=upper or the pin of
/// selection_round_delta), by auxiliary name: (public row count, pad bound).
/// Computed once per auxiliary (the tree scan is O(leaves log leaves)), printed
/// by delta_bound and by round_delta_bound when not pinned, and cleared at the start of every
/// delta_bound and round_delta_bound call (so once per selection round), so a
/// later WhatIf reusing an auxiliary name never sees a stale pad.
std::mutex g_pad_mu;
std::map<std::string, std::pair<int64_t, int64_t>> g_pad_cache;

int64_t cached_pad_bound(const AuxEntry& aux, int64_t rows)
{
    {
        std::lock_guard<std::mutex> lock(g_pad_mu);
        auto it = g_pad_cache.find(aux.name);
        if (it != g_pad_cache.end()) return it->second.second;
    }
    const int64_t pad = public_window_pad_bound(aux);
    std::lock_guard<std::mutex> lock(g_pad_mu);
    g_pad_cache.emplace(aux.name, std::make_pair(rows, pad));
    return pad;
}

} // namespace

int64_t public_window_pad_bound(const AuxEntry& aux)
{
    return std::visit(
        [](const auto& d) -> int64_t
        {
            using T = std::decay_t<decltype(d)>;
            if constexpr (std::is_same_v<T, DpRangeTreeDescriptor>
                          || std::is_same_v<T, HilbertDescriptor>)
            {
                // A window [L(a), U(b)) holds C(b) - C(a) rows plus
                // (U - C)(b) + (C - L)(a), each at most the largest prefix
                // offset sum. Hilbert/lex probes cut a gap only where
                // U(x) < L(y), so a probe's windows are disjoint and lie in
                // [L(first), U(last)): together they price at most N + this
                // bound rows. (Gaps read through add rows outside the box, so
                // the excess over the BOX count is not bounded by it.)
                return 2 * max_prefix_offset(d.tree_lower, d.tree_upper);
            }
            else if constexpr (std::is_same_v<T, SpecialIndexDescriptor>)
            {
                // Bins [a, b] span [L(a), U(b + 1)) with U(k) = C(k) + k pos
                // and L(k) = C(k) + k neg (builder: eps / 4, delta / 4 per bin
                // draw), so the excess is at most num_bins (pos - neg).
                const int64_t pos = dp::lap_pos_mu(d.epsilon / 4.0, d.delta / 4.0);
                const int64_t neg = dp::lap_neg_mu(d.epsilon / 4.0, d.delta / 4.0);
                return d.num_bins * (pos - neg);
            }
            else
            {
                return int64_t{0};
            }
        },
        aux.descriptor);
}

std::vector<std::vector<double>> WhatIf::forced_member_costs(
    const Design& applied,
    const std::string& probe_table,
    int64_t probe_delta,
    const std::vector<const AuxEntry*>& extra,
    bool* saw_degree_compact,
    int64_t nonprobe_extra,
    bool pin_upper) const
{
    auto& catalog = Catalog::instance();
    std::vector<AuxEntry> copies;
    auto forced_at_public_bound = [&](const AuxEntry& aux,
                                      const std::string& table)
    {
        const TableSchema* ts = schema_.find(table);
        // Base at N-1 (last gate-open window), probe at N (the endpoint):
        // under the REAL gate the probe step prices the threshold switch to
        // the scan branch, and under PlannerForceScope kIndexApply it prices the
        // indexed branch's own last (largest, by convexity) step. delta_bound
        // takes the max of both flavors -- together they majorize the
        // min-gate's movement.
        const int64_t n = std::max<int64_t>(ts ? ts->row_count : 0, 1);
        int64_t rows = n - 1;
        const DeltaEval eval = eval_point(pin_upper);
        if (eval.mode == DeltaEval::Mode::kUpper)
        {
            rows += cached_pad_bound(aux, n);
        }
        else if (eval.mode == DeltaEval::Mode::kFraction)
        {
            rows = static_cast<int64_t>(
                std::floor(eval.fraction * static_cast<double>(n - 1)));
        }
        const bool probed = table == probe_table;
        rows += probed ? probe_delta : nonprobe_extra;
        copies.push_back(forced_aux_copy(aux, rows, probed ? probe_delta : 0));
    };
    for (const auto& [table, cand] : applied)
    {
        if (cand == nullptr) continue;
        const AuxEntry* aux = aux_for(*cand);
        if (aux == nullptr) continue;
        forced_at_public_bound(*aux, table);
    }
    for (const AuxEntry* ph : extra)
    {
        if (ph != nullptr) forced_at_public_bound(*ph, ph->base_table);
    }
    for (const AuxEntry& c : copies) catalog.register_auxiliary(c);

    const ExecutionRoute route = params_.execution_route;
    std::vector<std::vector<double>> costs(workload_.size());
    auto note_compaction = [&](const LoweredPlan& plan)
    {
        if (saw_degree_compact == nullptr || *saw_degree_compact) return;
        for (const auto& s : plan.steps)
        {
            if (s.op == PhysicalOp::kOrqCompact)
            {
                *saw_degree_compact = true;
                return;
            }
        }
    };
    for (size_t i = 0; i < workload_.size(); ++i)
    {
        if (!query_usable_[i]) continue;
        LoweredPlan plan;
        std::string err;
        int sites = 0;
        {
            const BucketFamilyMemberScope all_plain({0});
            if (!lower_query(workload_[i].bound, params_, route, plan, err))
            {
                costs[i] = {baseline_cost_[i]};
                continue;
            }
            sites = last_bucket_family_lowering().sites;
        }
        costs[i].push_back(price_plan(plan, catalog, params_));
        note_compaction(plan);
        if (sites == 0 || route != ExecutionRoute::kOrq) continue;
        for (const auto& member : bucket_family_members(sites))
        {
            if (std::all_of(member.begin(), member.end(), [](int64_t k) { return k == 0; }))
            {
                continue; // the all-plain member is entry 0
            }
            const BucketFamilyMemberScope pin(member);
            LoweredPlan pinned;
            std::string member_err;
            const bool lowered =
                lower_query(workload_[i].bound, params_, route, pinned, member_err);
            const BucketFamilyLowering seen = last_bucket_family_lowering();
            if (!lowered || !seen.member_runnable || seen.sites != sites)
            {
                costs[i].push_back(std::numeric_limits<double>::quiet_NaN());
                continue;
            }
            costs[i].push_back(price_plan(pinned, catalog, params_));
            note_compaction(pinned);
        }
    }
    for (const AuxEntry& c : copies) catalog.unregister_auxiliary(c.name);
    return costs;
}

double WhatIf::delta_bound(const std::vector<Candidate>& candidates) const
{
    // Point multiplicity: every index family returns windows whose priced
    // size depends only on its own disjoint bin set (unclamped expectation
    // prefixes). A bucketed member reads one bin through up to nu bucket windows;
    // that multiplicity is priced inside the member's forced plan (the probe step
    // covers the nu windows a bin can reach), so the factor here is 1.
    constexpr double kNu = 1.0;

    std::map<std::string, std::vector<const Candidate*>> by_table;
    for (const Candidate& c : candidates) by_table[c.table].push_back(&c);
    const bool scored_shapes = delta_scored_shapes();
    {
        std::lock_guard<std::mutex> lock(g_pad_mu);
        g_pad_cache.clear();
    }

    // Prewarm the aux and phantom caches sequentially: the worker jobs below
    // then only take the cache lock for lookups (a cold build inside the
    // parallel section would serialize every worker behind it).
    for (const Candidate& c : candidates) (void)aux_for(c);

    // One job per enumerated shape -- the candidate alone, the
    // phantom-augmented solo (a branch of the score's min-of-costs when join
    // phantoms are enabled), and the candidate paired with each other-table
    // candidate so two-sided shapes (bucketed joins) are reachable. The merge
    // below is a max, so job order cannot change the result.
    struct Job
    {
        std::string table;
        Design design;
        std::vector<const AuxEntry*> extra;
    };
    std::vector<Job> jobs;
    for (const auto& [table, cands] : by_table)
    {
        for (const Candidate* x : cands)
        {
            Design solo;
            solo[table] = x;
            jobs.push_back({table, solo, {}});
            const auto phantoms = phantoms_for(*x, solo);
            if (!phantoms.empty()) jobs.push_back({table, solo, phantoms});
            for (const auto& [other, others] : by_table)
            {
                // A design holds one index per table, so there are no same-table pairs.
                // Designs with more indexes are covered per round by round_delta_bound.
                if (other == table) continue;
                for (const Candidate* y : others)
                {
                    Design pair = solo;
                    pair[other] = y;
                    jobs.push_back({table, pair, {}});
                    if (!scored_shapes) continue;
                    // The scored round->=2 shape (WhatIf::gain with S = {y}),
                    // probed on either indexed table; phantoms_for skips x's
                    // own table, so passing the pair equals passing {y}.
                    const auto pair_phantoms = phantoms_for(*x, pair);
                    if (pair_phantoms.empty()) continue;
                    jobs.push_back({table, pair, pair_phantoms});
                    jobs.push_back({other, pair, pair_phantoms});
                }
            }
        }
    }

    // Each job prices its shape's force flavors against a private catalog
    // overlay and reports the per-query max |probe - base| across them.
    std::vector<std::vector<double>> job_max(jobs.size());
    parallel_for(jobs.size(), [&](size_t j)
    {
        Catalog::ThreadLocalOverlay overlay;
        const Job& job = jobs[j];
        std::vector<double> pq(workload_.size(), 0.0);
        // A query's cost is the minimum over its bucket-join plan family
        // (lower_ir), and a minimum over a fixed family moves no more than
        // its steepest member: take every member's own endpoint step.
        // Members that do not run at both endpoints contribute nothing; the
        // family is public, so the same members run at both.
        auto take_steps = [&](const std::vector<std::vector<double>>& base,
                              const std::vector<std::vector<double>>& probe)
        {
            for (size_t i = 0; i < workload_.size(); ++i)
            {
                const size_t n = std::min(base[i].size(), probe[i].size());
                for (size_t m = 0; m < n; ++m)
                {
                    if (!std::isfinite(base[i][m]) || !std::isfinite(probe[i][m])) continue;
                    pq[i] = std::max(pq[i], std::abs(probe[i][m] - base[i][m]));
                }
            }
        };
        for (int apply_force = 0; apply_force < 2; ++apply_force)
        {
            // The probe step crosses the scan gate's threshold
            // (window N-1 -> N): apply_force == 0 prices the REAL
            // switch to the scan branch, apply_force == 1 holds the
            // gate open and prices the indexed branch's last step.
            // abs(): a step counts in either direction.
            PlannerForceScope apply_scope(
                PlannerForceScope::Flag::kIndexApply, apply_force == 1);
            bool saw_compact = false;
            take_steps(forced_member_costs(job.design, job.table, 0, job.extra, &saw_compact),
                       forced_member_costs(job.design, job.table, 1, job.extra, &saw_compact));
            if (!saw_compact) continue;
            // The degree-compaction gate is a pointwise min of two priced
            // shapes, and |min(a,b)(N) - min(a,b)(N-1)| is at most the larger
            // of the two branches' own endpoint steps. The flavors above priced
            // the shape the real gate picks at the endpoint (compaction,
            // whenever the domain is materially narrower than the relation);
            // this flavor holds the gate on the other branch so its endpoint
            // step enters the max as well. Jobs whose plans carried no
            // compaction at the endpoint are skipped: the gate's decision is
            // monotone in the window, so such a shape has no compacted branch
            // anywhere and the flavors above already priced its only branch.
            PlannerForceScope no_compact(
                PlannerForceScope::Flag::kSuppressDegreeCompact, true);
            take_steps(forced_member_costs(job.design, job.table, 0, job.extra),
                       forced_member_costs(job.design, job.table, 1, job.extra));
        }
        job_max[j] = std::move(pq);
    });

    if (delta_eval().mode == DeltaEval::Mode::kUpper)
    {
        std::lock_guard<std::mutex> lock(g_pad_mu);
        for (const auto& [name, rows_pad] : g_pad_cache)
        {
            std::cerr << "[delta-eval] upper aux=" << name << " rows=" << rows_pad.first
                      << " pad_bound=" << rows_pad.second << "\n";
        }
    }

    double delta_mech = 0.0;
    for (const auto& [table, cands] : by_table)
    {
        (void)cands;
        std::vector<double> per_query_max(workload_.size(), 0.0);
        for (size_t j = 0; j < jobs.size(); ++j)
        {
            if (jobs[j].table != table) continue;
            for (size_t i = 0; i < workload_.size(); ++i)
            {
                per_query_max[i] = std::max(per_query_max[i], job_max[j][i]);
            }
        }
        double delta_t = 0.0;
        for (size_t i = 0; i < workload_.size(); ++i)
        {
            delta_t += workload_[i].weight * kNu * per_query_max[i];
        }
        // Factor 4 = two moved window counts (the replaced row leaves one bin
        // and enters another) times the two cost terms of a gain, C(S) and
        // C(S + x), as in the paper's sensitivity theorem.
        delta_mech = std::max(delta_mech, 4.0 * delta_t);
    }
    return delta_mech;
}

double WhatIf::gain(const Candidate& x, const Design& current) const
{
    Design with = current;
    with[x.table] = &x;
    // Join phantoms (when enabled) apply to the C(S ∪ {x}) side only, and only
    // via x's own join edges; C(S) is priced without them.
    return workload_cost(current) - workload_cost(with, phantoms_for(x, current));
}

std::vector<char> WhatIf::lowering_ok(const Design& applied,
                                      const std::vector<const AuxEntry*>& extra) const
{
    auto& catalog = Catalog::instance();
    std::vector<const AuxEntry*> auxes;
    for (const auto& [table, cand] : applied)
    {
        (void)table;
        if (cand == nullptr) continue;
        if (const AuxEntry* aux = aux_for(*cand)) auxes.push_back(aux);
    }
    auxes.insert(auxes.end(), extra.begin(), extra.end());
    for (const AuxEntry* a : auxes) catalog.register_auxiliary(*a);
    const ExecutionRoute route = params_.execution_route;
    std::vector<char> ok(workload_.size(), 2);
    for (size_t i = 0; i < workload_.size(); ++i)
    {
        if (!query_usable_[i]) continue;
        LoweredPlan plan;
        std::string err;
        ok[i] = lower_query(workload_[i].bound, params_, route, plan, err) ? 1 : 0;
    }
    for (const AuxEntry* a : auxes) catalog.unregister_auxiliary(a->name);
    return ok;
}

void WhatIf::prewarm_auxiliaries(const std::vector<Candidate>& candidates) const
{
    for (const Candidate& c : candidates) (void)aux_for(c);
    for (const Candidate& x : candidates)
    {
        Design solo;
        solo[x.table] = &x;
        (void)phantoms_for(x, solo);
        for (const Candidate& y : candidates)
        {
            if (y.table == x.table) continue;
            Design pair = solo;
            pair[y.table] = &y;
            (void)phantoms_for(x, pair);
        }
    }
}

std::vector<std::string> WhatIf::lowering_flips(const WhatIf& neighbor,
                                                const std::vector<Candidate>& candidates,
                                                const std::string& table,
                                                size_t* shapes_out) const
{
    // A shape is a design plus, optionally, the phantoms one of its members
    // triggers (gain() prices C(S + x) with phantoms_for(x, S)). Phantoms are
    // per instance (data-independent, but cached per WhatIf), so each side
    // asks its own instance for them.
    struct Shape
    {
        std::string label;
        Design design;
        const Candidate* phantom_owner = nullptr;
    };
    auto cand_label = [](const Candidate& c)
    {
        std::string s = c.table + "(";
        for (size_t a = 0; a < c.attrs.size(); ++a) s += (a ? "," : "") + c.attrs[a];
        return s + (c.is_idx1() ? ")/idx1" : c.is_idx6() ? ")/idx6" : c.is_flat() ? ")/flat"
                                                                                 : ")/idx2");
    };
    std::vector<std::string> flips;
    std::vector<Shape> shapes;
    for (const Candidate& x : candidates)
    {
        if (x.table != table) continue;
        const bool here = aux_for(x) != nullptr;
        const bool there = neighbor.aux_for(x) != nullptr;
        if (here != there)
        {
            flips.push_back("aux build " + cand_label(x) + ": " + (here ? "built" : "failed")
                            + " vs neighbour " + (there ? "built" : "failed"));
        }
        Design solo;
        solo[table] = &x;
        shapes.push_back({cand_label(x), solo, nullptr});
        if (!phantoms_for(x, solo).empty())
        {
            shapes.push_back({cand_label(x) + " + phantoms", solo, &x});
        }
        for (const Candidate& y : candidates)
        {
            if (y.table == table) continue;
            Design pair = solo;
            pair[y.table] = &y;
            const std::string label = cand_label(x) + " + " + cand_label(y);
            shapes.push_back({label, pair, nullptr});
            if (!phantoms_for(x, pair).empty())
            {
                shapes.push_back({label + " + phantoms of " + cand_label(x), pair, &x});
            }
            if (!phantoms_for(y, pair).empty())
            {
                shapes.push_back({label + " + phantoms of " + cand_label(y), pair, &y});
            }
        }
    }
    // Prewarm the neighbour on this thread (cold builds would serialize the
    // workers behind its cache lock); this instance is already warm.
    neighbor.prewarm_auxiliaries(candidates);
    std::vector<std::vector<std::string>> per_shape(shapes.size());
    parallel_for(shapes.size(), [&](size_t s)
    {
        Catalog::ThreadLocalOverlay overlay;
        const Shape& sh = shapes[s];
        const auto extra_here = sh.phantom_owner ? phantoms_for(*sh.phantom_owner, sh.design)
                                                 : std::vector<const AuxEntry*>{};
        const auto extra_there = sh.phantom_owner
            ? neighbor.phantoms_for(*sh.phantom_owner, sh.design)
            : std::vector<const AuxEntry*>{};
        const std::vector<char> a = lowering_ok(sh.design, extra_here);
        const std::vector<char> b = neighbor.lowering_ok(sh.design, extra_there);
        for (size_t i = 0; i < a.size(); ++i)
        {
            if (a[i] != b[i])
            {
                per_shape[s].push_back("shape " + sh.label + " query " + std::to_string(i)
                                       + ": lowers=" + std::to_string(a[i]) + " vs neighbour "
                                       + std::to_string(b[i]));
            }
        }
    });
    for (auto& v : per_shape) flips.insert(flips.end(), v.begin(), v.end());
    if (shapes_out != nullptr) *shapes_out = shapes.size();
    return flips;
}

std::vector<std::string> WhatIf::route_violations(const std::vector<Candidate>& candidates,
                                                  size_t* checks_out) const
{
    struct Shape
    {
        Design design;
        const Candidate* phantom_owner = nullptr;
    };
    std::vector<Shape> shapes = {{Design{}, nullptr}};
    for (const Candidate& x : candidates)
    {
        Design solo;
        solo[x.table] = &x;
        shapes.push_back({solo, nullptr});
        if (!phantoms_for(x, solo).empty()) shapes.push_back({solo, &x});
        for (const Candidate& y : candidates)
        {
            // Unordered pairs once: x before y in candidate order.
            if (y.table == x.table || &y <= &x) continue;
            Design pair = solo;
            pair[y.table] = &y;
            shapes.push_back({pair, nullptr});
            if (!phantoms_for(x, pair).empty()) shapes.push_back({pair, &x});
            if (!phantoms_for(y, pair).empty()) shapes.push_back({pair, &y});
        }
    }
    prewarm_auxiliaries(candidates);
    PlanCostModel nan_pair = cost_model_of(params_);
    nan_pair.c_pair = std::numeric_limits<double>::quiet_NaN();
    const ExecutionRoute route = params_.execution_route;
    std::vector<std::vector<std::string>> per_shape(shapes.size());
    std::vector<size_t> checks(shapes.size(), 0);
    parallel_for(shapes.size(), [&](size_t s)
    {
        Catalog::ThreadLocalOverlay overlay;
        auto& catalog = Catalog::instance();
        const Shape& sh = shapes[s];
        std::vector<const AuxEntry*> auxes;
        std::string label;
        for (const auto& [table, cand] : sh.design)
        {
            (void)table;
            if (const AuxEntry* aux = aux_for(*cand)) auxes.push_back(aux);
            label += (label.empty() ? "" : " + ") + cand->table + "(" + cand->attrs.front()
                     + (cand->attrs.size() > 1 ? ",..." : "") + ")";
        }
        if (sh.phantom_owner != nullptr)
        {
            const auto ph = phantoms_for(*sh.phantom_owner, sh.design);
            auxes.insert(auxes.end(), ph.begin(), ph.end());
            label += " + phantoms";
        }
        if (label.empty()) label = "empty design";
        for (const AuxEntry* a : auxes) catalog.register_auxiliary(*a);
        for (size_t i = 0; i < workload_.size(); ++i)
        {
            if (!query_usable_[i]) continue;
            LoweredPlan plan;
            std::string err;
            if (!lower_query(workload_[i].bound, params_, route, plan, err)) continue;
            ++checks[s];
            const bool pairing = std::any_of(plan.steps.begin(), plan.steps.end(),
                [](const LoweredStep& st) { return st.op == PhysicalOp::kMaterializedJoinEq; });
            const double price = price_lowered_plan(plan, catalog, nan_pair);
            if (pairing || !std::isfinite(price))
            {
                per_shape[s].push_back(label + " query " + std::to_string(i)
                                       + (pairing ? ": kMaterializedJoinEq in the plan" : "")
                                       + (!std::isfinite(price) ? ": price not finite with c_pair NaN"
                                                                : ""));
            }
        }
        for (const AuxEntry* a : auxes) catalog.unregister_auxiliary(a->name);
    });
    std::vector<std::string> out;
    size_t total = 0;
    for (size_t s = 0; s < shapes.size(); ++s)
    {
        out.insert(out.end(), per_shape[s].begin(), per_shape[s].end());
        total += checks[s];
    }
    if (checks_out != nullptr) *checks_out = total;
    return out;
}

namespace
{

/// "table(a,b)/kind", the delta_bound trace's candidate label.
std::string round_cand_label(const Candidate& c)
{
    std::string label = c.table + "(";
    for (size_t a = 0; a < c.attrs.size(); ++a) label += (a ? "," : "") + c.attrs[a];
    return label + (c.is_idx1() ? ")/idx1" : c.is_idx2() ? ")/idx2" : c.is_idx6() ? ")/idx6"
                                                                                 : ")/flat");
}

std::string round_design_label(const Design& design, size_t phantoms)
{
    std::string label;
    for (const auto& [t, c] : design)
    {
        (void)t;
        label += (label.empty() ? "" : " + ") + round_cand_label(*c);
    }
    if (label.empty()) label = "{}";
    if (phantoms > 0) label += " + " + std::to_string(phantoms) + " phantom(s)";
    return label;
}

} // namespace

int64_t WhatIf::round_nonprobe_extra(bool top_others)
{
    return top_others && delta_eval().mode == DeltaEval::Mode::kUpper ? 1 : 0;
}

std::vector<WhatIf::RoundDesign> WhatIf::round_designs(
    const std::vector<RoundDeltaInput>& rounds, const char* caller) const
{
    for (size_t k = 0; k < rounds.size(); ++k)
    {
        const RoundDeltaInput& in = rounds[k];
        const std::string where = std::string(caller) + ": input " + std::to_string(k);
        for (const auto& [table, cand] : in.prefix)
        {
            if (cand == nullptr)
            {
                throw std::invalid_argument(where + ": prefix slot '" + table + "' is null");
            }
            if (cand->table != table)
            {
                throw std::invalid_argument(where + ": prefix slot '" + table
                                            + "' holds a candidate on '" + cand->table + "'");
            }
        }
        for (const Candidate* x : in.pool)
        {
            if (x == nullptr) throw std::invalid_argument(where + ": null pool candidate");
            if (in.prefix.count(x->table))
            {
                throw std::invalid_argument(where + ": pool candidate " + round_cand_label(*x)
                                            + " is on a table the prefix fills");
            }
        }
    }

    // Built on the calling thread: phantom_for and aux_for build cold under
    // aux_mu_, which would serialize the parallel workers. Only the prefixes
    // and pools are built, never the whole candidate set.
    std::vector<RoundDesign> out;
    for (size_t k = 0; k < rounds.size(); ++k)
    {
        const RoundDeltaInput& in = rounds[k];
        for (const auto& [table, cand] : in.prefix)
        {
            (void)table;
            (void)aux_for(*cand);
        }
        // C(S) is phantom-free (gain).
        out.push_back({k, nullptr, in.prefix, {}});
        for (const Candidate* x : in.pool)
        {
            (void)aux_for(*x);
            RoundDesign d{k, x, in.prefix, phantoms_for(*x, in.prefix)};
            d.design[x->table] = x;
            for (const AuxEntry* ph : d.extra)
            {
                if (d.design.count(ph->base_table))
                {
                    throw std::logic_error(std::string(caller) + ": phantom " + ph->name
                                           + " sits on table '" + ph->base_table
                                           + "', which design " + round_design_label(d.design, 0)
                                           + " indexes");
                }
            }
            out.push_back(std::move(d));
        }
    }
    return out;
}

std::vector<double> WhatIf::forced_job_steps(const Design& design,
                                             const std::string& table,
                                             const std::vector<const AuxEntry*>& extra,
                                             int64_t nonprobe_extra,
                                             bool pin_upper) const
{
    std::vector<double> pq(workload_.size(), 0.0);
    auto take_steps = [&](const std::vector<std::vector<double>>& base,
                          const std::vector<std::vector<double>>& probe)
    {
        for (size_t i = 0; i < workload_.size(); ++i)
        {
            const size_t n = std::min(base[i].size(), probe[i].size());
            for (size_t m = 0; m < n; ++m)
            {
                if (!std::isfinite(base[i][m]) || !std::isfinite(probe[i][m])) continue;
                pq[i] = std::max(pq[i], std::abs(probe[i][m] - base[i][m]));
            }
        }
    };
    for (int apply_force = 0; apply_force < 2; ++apply_force)
    {
        PlannerForceScope apply_scope(PlannerForceScope::Flag::kIndexApply, apply_force == 1);
        bool saw_compact = false;
        take_steps(
            forced_member_costs(design, table, 0, extra, &saw_compact, nonprobe_extra, pin_upper),
            forced_member_costs(design, table, 1, extra, &saw_compact, nonprobe_extra, pin_upper));
        if (!saw_compact) continue;
        PlannerForceScope no_compact(PlannerForceScope::Flag::kSuppressDegreeCompact, true);
        take_steps(
            forced_member_costs(design, table, 0, extra, nullptr, nonprobe_extra, pin_upper),
            forced_member_costs(design, table, 1, extra, nullptr, nonprobe_extra, pin_upper));
    }
    return pq;
}

std::vector<RoundDeltaResult> WhatIf::round_delta_bound(const std::vector<RoundDeltaInput>& rounds,
                                                        bool top_others, bool pin_upper) const
{
    constexpr double kNu = 1.0; // as delta_bound
    // Read once (a malformed value throws before any work); forced_member_costs
    // re-reads the same environment on every call. Pinned: PRIVDEX_DELTA_EVAL
    // is never read. The non-probed base is round_nonprobe_extra's rule applied at
    // this call's own evaluation point.
    const bool upper = eval_point(pin_upper).mode == DeltaEval::Mode::kUpper;
    const int64_t nonprobe_extra = top_others && upper ? 1 : 0;
    std::vector<RoundDesign> designs = round_designs(rounds, "round_delta_bound");
    {
        std::lock_guard<std::mutex> lock(g_pad_mu);
        g_pad_cache.clear();
    }

    std::vector<RoundDeltaResult> out(rounds.size());
    struct Job
    {
        size_t input;
        std::string table;
        const RoundDesign* design;
    };
    std::vector<Job> jobs;
    for (const RoundDesign& d : designs)
    {
        RoundDeltaResult& r = out[d.input];
        ++r.designs;
        for (const auto& [table, cand] : d.design)
        {
            if (aux_for(*cand) == nullptr)
            {
                ++(rounds[d.input].prefix.count(table) ? r.aux_missing_prefix : r.aux_missing_pool);
                continue;
            }
            jobs.push_back({d.input, table, &d});
            ++r.jobs;
        }
    }

    std::vector<std::vector<double>> job_max(jobs.size());
    parallel_for(jobs.size(), [&](size_t j)
    {
        Catalog::ThreadLocalOverlay overlay;
        const Job& job = jobs[j];
        job_max[j] = forced_job_steps(job.design->design, job.table, job.design->extra,
                                      nonprobe_extra, pin_upper);
    });

    if (upper && !pin_upper)
    {
        std::lock_guard<std::mutex> lock(g_pad_mu);
        for (const auto& [name, rows_pad] : g_pad_cache)
        {
            std::cerr << "[round-delta-eval] upper aux=" << name << " rows=" << rows_pad.first
                      << " pad_bound=" << rows_pad.second
                      << " nonprobe_rows=" << rows_pad.first - 1 + rows_pad.second + nonprobe_extra
                      << "\n";
        }
    }

    // Merge each input on its own: per probed table, the per-query max over
    // that input's jobs, then the weighted sum and the factor 4 (delta_bound's
    // expression and query order).
    for (size_t k = 0; k < rounds.size(); ++k)
    {
        RoundDeltaResult& r = out[k];
        std::set<std::string> tables;
        for (const Job& job : jobs)
        {
            if (job.input == k) tables.insert(job.table);
        }
        for (const std::string& table : tables)
        {
            std::vector<double> per_query_max(workload_.size(), 0.0);
            std::vector<size_t> per_query_job(workload_.size(), jobs.size());
            for (size_t j = 0; j < jobs.size(); ++j)
            {
                if (jobs[j].input != k || jobs[j].table != table) continue;
                for (size_t i = 0; i < workload_.size(); ++i)
                {
                    if (job_max[j][i] > per_query_max[i])
                    {
                        per_query_max[i] = job_max[j][i];
                        per_query_job[i] = j;
                    }
                }
            }
            double delta_t = 0.0;
            for (size_t i = 0; i < workload_.size(); ++i)
            {
                delta_t += workload_[i].weight * kNu * per_query_max[i];
                const size_t j = per_query_job[i];
                if (j != jobs.size() && !jobs[j].design->extra.empty()) ++r.phantom_steps;
            }
            r.delta_by_table[table] = 4.0 * delta_t;
            r.delta = std::max(r.delta, 4.0 * delta_t);
        }
        for (const auto& [table, d] : r.delta_by_table)
        {
            if (d == r.delta)
            {
                r.argmax_table = table;
                break;
            }
        }
    }
    return out;
}

double WhatIf::selection_round_delta(const Design& prefix,
                                     const std::vector<const Candidate*>& pool) const
{
    RoundDeltaInput input;
    input.prefix = prefix;
    input.pool = pool;
    return round_delta_bound({input}, /*top_others=*/true, /*pin_upper=*/true).front().delta;
}

std::vector<char> WhatIf::forced_plain_lowers(const Design& applied,
                                              const std::string& probe_table,
                                              int64_t probe_delta,
                                              const std::vector<const AuxEntry*>& extra,
                                              int64_t nonprobe_extra,
                                              std::vector<double>& price) const
{
    auto& catalog = Catalog::instance();
    std::vector<AuxEntry> copies;
    // forced_member_costs' forced_at_public_bound, step for step.
    auto force = [&](const AuxEntry& aux, const std::string& table)
    {
        const TableSchema* ts = schema_.find(table);
        const int64_t n = std::max<int64_t>(ts ? ts->row_count : 0, 1);
        int64_t rows = n - 1;
        const DeltaEval eval = delta_eval();
        if (eval.mode == DeltaEval::Mode::kUpper)
        {
            rows += cached_pad_bound(aux, n);
        }
        else if (eval.mode == DeltaEval::Mode::kFraction)
        {
            rows = static_cast<int64_t>(std::floor(eval.fraction * static_cast<double>(n - 1)));
        }
        const bool probed = table == probe_table;
        rows += probed ? probe_delta : nonprobe_extra;
        copies.push_back(forced_aux_copy(aux, rows, probed ? probe_delta : 0));
    };
    for (const auto& [table, cand] : applied)
    {
        if (cand == nullptr) continue;
        const AuxEntry* aux = aux_for(*cand);
        if (aux == nullptr) continue;
        force(*aux, table);
    }
    for (const AuxEntry* ph : extra)
    {
        if (ph != nullptr) force(*ph, ph->base_table);
    }
    for (const AuxEntry& c : copies) catalog.register_auxiliary(c);
    const ExecutionRoute route = params_.execution_route;
    std::vector<char> ok(workload_.size(), 2);
    price.assign(workload_.size(), std::numeric_limits<double>::quiet_NaN());
    for (size_t i = 0; i < workload_.size(); ++i)
    {
        if (!query_usable_[i]) continue;
        LoweredPlan plan;
        {
            const BucketFamilyMemberScope all_plain({0});
            std::string err;
            ok[i] = lower_query(workload_[i].bound, params_, route, plan, err) ? 1 : 0;
        }
        // Priced outside the member scope, as forced_member_costs prices it.
        if (ok[i] == 1) price[i] = price_plan(plan, catalog, params_);
    }
    for (const AuxEntry& c : copies) catalog.unregister_auxiliary(c.name);
    return ok;
}

std::vector<std::vector<char>> WhatIf::real_member_runnable(
    const Design& applied, const std::vector<const AuxEntry*>& extra) const
{
    auto& catalog = Catalog::instance();
    std::vector<const AuxEntry*> auxes;
    for (const auto& [table, cand] : applied)
    {
        (void)table;
        if (cand == nullptr) continue;
        if (const AuxEntry* aux = aux_for(*cand)) auxes.push_back(aux);
    }
    auxes.insert(auxes.end(), extra.begin(), extra.end());
    for (const AuxEntry* a : auxes) catalog.register_auxiliary(*a);
    const ExecutionRoute route = params_.execution_route;
    std::vector<std::vector<char>> out(workload_.size());
    for (size_t i = 0; i < workload_.size(); ++i)
    {
        if (!query_usable_[i]) continue;
        int sites = 0;
        {
            const BucketFamilyMemberScope all_plain({0});
            LoweredPlan plan;
            std::string err;
            const bool lowered = lower_query(workload_[i].bound, params_, route, plan, err);
            out[i].push_back(lowered ? 1 : 0);
            if (!lowered) continue;
            sites = last_bucket_family_lowering().sites;
        }
        if (sites == 0 || route != ExecutionRoute::kOrq) continue;
        for (const auto& member : bucket_family_members(sites))
        {
            if (std::all_of(member.begin(), member.end(), [](int64_t k) { return k == 0; }))
            {
                continue;
            }
            const BucketFamilyMemberScope pin(member);
            LoweredPlan pinned;
            std::string err;
            const bool lowered = lower_query(workload_[i].bound, params_, route, pinned, err);
            const BucketFamilyLowering seen = last_bucket_family_lowering();
            out[i].push_back(lowered && seen.member_runnable && seen.sites == sites ? 1 : 0);
        }
    }
    for (const AuxEntry* a : auxes) catalog.unregister_auxiliary(a->name);
    return out;
}

std::vector<RoundLoweringStats> WhatIf::round_lowering_check(
    const std::vector<RoundDeltaInput>& rounds, const WhatIf* neighbor, bool top_others) const
{
    const int64_t nonprobe_extra = round_nonprobe_extra(top_others); // round_delta_bound's base
    const std::vector<RoundDesign> designs = round_designs(rounds, "round_lowering_check");
    {
        std::lock_guard<std::mutex> lock(g_pad_mu);
        g_pad_cache.clear();
    }
    std::vector<RoundLoweringStats> out(rounds.size());

    // Neighbour side: phantoms are per instance, so it prices its own; built
    // here so its workers only look them up.
    std::vector<std::vector<const AuxEntry*>> extra_there(designs.size());
    if (neighbor != nullptr)
    {
        for (size_t k = 0; k < rounds.size(); ++k)
        {
            std::vector<const Candidate*> seen;
            for (const auto& [table, cand] : rounds[k].prefix)
            {
                (void)table;
                seen.push_back(cand);
            }
            seen.insert(seen.end(), rounds[k].pool.begin(), rounds[k].pool.end());
            for (const Candidate* c : seen)
            {
                const bool here = aux_for(*c) != nullptr;
                const bool there = neighbor->aux_for(*c) != nullptr;
                if (here != there)
                {
                    out[k].flips.push_back("input " + std::to_string(k) + " aux build "
                                           + round_cand_label(*c) + ": "
                                           + (here ? "built" : "failed") + " vs neighbour "
                                           + (there ? "built" : "failed"));
                }
            }
        }
        for (size_t d = 0; d < designs.size(); ++d)
        {
            if (designs[d].owner != nullptr)
            {
                extra_there[d] = neighbor->phantoms_for(*designs[d].owner,
                                                        rounds[designs[d].input].prefix);
            }
        }
    }

    std::vector<RoundLoweringStats> per_design(designs.size());
    parallel_for(designs.size(), [&](size_t d)
    {
        Catalog::ThreadLocalOverlay overlay;
        const RoundDesign& rd = designs[d];
        RoundLoweringStats& st = per_design[d];
        const std::string label =
            "input " + std::to_string(rd.input) + " design " + round_design_label(rd.design,
                                                                                  rd.extra.size());
        const std::vector<char> real = lowering_ok(rd.design, rd.extra);
        for (size_t i = 0; i < real.size(); ++i)
        {
            if (real[i] == 2) continue;
            ++st.checks;
            if (real[i] == 0) ++st.failures;
        }
        const std::vector<std::vector<char>> members = real_member_runnable(rd.design, rd.extra);
        if (neighbor != nullptr)
        {
            const std::vector<char> there = neighbor->lowering_ok(rd.design, extra_there[d]);
            // The plan family must also be public: which members run at the
            // real windows must not move with one row.
            const std::vector<std::vector<char>> members_there =
                neighbor->real_member_runnable(rd.design, extra_there[d]);
            auto bits = [](const std::vector<char>& v)
            {
                std::string s;
                for (const char c : v) s += c == 1 ? '1' : '0';
                return s.empty() ? std::string("-") : s;
            };
            for (size_t i = 0; i < real.size(); ++i)
            {
                if (real[i] != there[i])
                {
                    st.flips.push_back(label + " query " + std::to_string(i) + ": lowers="
                                       + std::to_string(real[i]) + " vs neighbour "
                                       + std::to_string(there[i]));
                }
                if (members[i] != members_there[i])
                {
                    st.flips.push_back(label + " query " + std::to_string(i)
                                       + ": runnable members " + bits(members[i])
                                       + " vs neighbour " + bits(members_there[i]));
                }
            }
            return;
        }

        for (size_t i = 0; i < real.size(); ++i)
        {
            if (real[i] != 2 && real[i] != members[i].front())
            {
                ++st.forced_mismatch;
                st.mismatches.push_back(label + " query " + std::to_string(i)
                                        + ": unpinned lowering " + std::to_string(real[i])
                                        + " vs all-plain member " + std::to_string(members[i][0])
                                        + " at the real windows");
            }
        }
        auto compare = [&](const std::string& table, int64_t probe_delta,
                           const std::string& flavour, bool real_gate, bool* saw_compact)
        {
            std::vector<double> plain_price;
            const std::vector<char> plain = forced_plain_lowers(
                rd.design, table, probe_delta, rd.extra, nonprobe_extra, plain_price);
            const std::vector<std::vector<double>> costs = forced_member_costs(
                rd.design, table, probe_delta, rd.extra, saw_compact, nonprobe_extra);
            const std::string at = label + " probe " + table + " delta "
                                   + std::to_string(probe_delta) + " " + flavour;
            for (size_t i = 0; i < real.size(); ++i)
            {
                if (real[i] == 2) continue;
                ++st.forced_checks;
                // Both directions: a copy that fails where forced_member_costs
                // lowers (or the reverse) shows up as a price mismatch.
                const bool in_step =
                    plain[i] == 0 ? costs[i].size() == 1 && costs[i][0] == baseline_cost_[i]
                                  : !costs[i].empty() && costs[i][0] == plain_price[i];
                if (!in_step)
                {
                    throw std::logic_error("round_lowering_check: forced_plain_lowers is out of "
                                           "step with forced_member_costs at " + at + " query "
                                           + std::to_string(i));
                }
                if (plain[i] != real[i])
                {
                    ++st.forced_mismatch;
                    st.mismatches.push_back(at + " query " + std::to_string(i)
                                            + ": forced all-plain lowers="
                                            + std::to_string(plain[i]) + " vs real "
                                            + std::to_string(real[i]));
                    continue;
                }
                if (!real_gate || plain[i] != 1) continue;
                const std::vector<char>& rm = members[i];
                bool differs = costs[i].size() != rm.size();
                for (size_t m = 1; !differs && m < rm.size(); ++m)
                {
                    differs = std::isfinite(costs[i][m]) != (rm[m] == 1);
                }
                if (differs)
                {
                    ++st.member_mismatch;
                    std::string forced_set;
                    std::string real_set;
                    for (size_t m = 1; m < costs[i].size(); ++m)
                    {
                        forced_set += std::isfinite(costs[i][m]) ? '1' : '0';
                    }
                    for (size_t m = 1; m < rm.size(); ++m) real_set += rm[m] == 1 ? '1' : '0';
                    st.mismatches.push_back(at + " query " + std::to_string(i)
                                            + ": runnable members forced=" + forced_set
                                            + " real=" + real_set);
                }
            }
        };
        for (const auto& [table, cand] : rd.design)
        {
            if (aux_for(*cand) == nullptr) continue;
            for (int apply_force = 0; apply_force < 2; ++apply_force)
            {
                PlannerForceScope apply_scope(PlannerForceScope::Flag::kIndexApply,
                                              apply_force == 1);
                bool saw_compact = false;
                const std::string flavour = "apply_force=" + std::to_string(apply_force);
                compare(table, 0, flavour, apply_force == 0, &saw_compact);
                compare(table, 1, flavour, apply_force == 0, &saw_compact);
                if (!saw_compact) continue;
                PlannerForceScope no_compact(PlannerForceScope::Flag::kSuppressDegreeCompact,
                                             true);
                compare(table, 0, flavour + " suppress_compact", false, nullptr);
                compare(table, 1, flavour + " suppress_compact", false, nullptr);
            }
        }
    });

    for (size_t d = 0; d < designs.size(); ++d)
    {
        RoundLoweringStats& r = out[designs[d].input];
        const RoundLoweringStats& s = per_design[d];
        ++r.designs;
        r.checks += s.checks;
        r.failures += s.failures;
        r.forced_checks += s.forced_checks;
        r.forced_mismatch += s.forced_mismatch;
        r.member_mismatch += s.member_mismatch;
        r.mismatches.insert(r.mismatches.end(), s.mismatches.begin(), s.mismatches.end());
        r.flips.insert(r.flips.end(), s.flips.begin(), s.flips.end());
    }
    return out;
}

std::vector<double> WhatIf::gains(const std::vector<const Candidate*>& xs,
                                  const Design& current) const
{
    // Prewarm on the calling thread: C(S) memoizes (every worker's gain
    // subtracts it), and each candidate's aux builds once into the shared
    // cache -- a cold build inside the parallel section would serialize the
    // workers behind the cache lock.
    (void)workload_cost(current);
    for (const Candidate* x : xs) (void)aux_for(*x);

    std::vector<double> out(xs.size(), 0.0);
    parallel_for(xs.size(), [&](size_t i)
    {
        Catalog::ThreadLocalOverlay overlay;
        out[i] = gain(*xs[i], current);
    });
    return out;
}

} // namespace privdex::advisor
