#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "privdex/advisor/advisor_params.h"
#include "privdex/advisor/advisor_types.h"
#include "privdex/advisor/schema_view.h"
#include "privdex/catalog/catalog.h"

namespace privdex::advisor
{

/// Owner-side plaintext statistics. Built by the CLI from the same data and
/// schema as mksnapshot. This is the ONLY place the advisor reads private data.
/// Columns are stored as int64 (numeric values or string surrogate ids); a
/// string column without a declared vocabulary is all zeros, and the advisor
/// refuses it as a filter column or join key.
struct DataStats
{
    struct Table
    {
        int64_t row_count = 0;
        std::map<std::string, std::vector<int64_t>> columns;
    };
    std::map<std::string, Table> tables;

    [[nodiscard]] int64_t row_count(const std::string& table) const;
};

/// The currently-applied design: each table maps to the candidate selected for
/// it, or is absent (no index -> full oblivious scan).
using Design = std::map<std::string, const Candidate*>;

/// Input of the per-round sensitivity bound for one selection round: the
/// released prefix S = S_{r-1} (one candidate per table, keyed by its table) and
/// the round's feasible candidates (every candidate whose table is not in S, in
/// candidate order; run_private_selection). J_r(S) below denotes the designs the
/// round prices: S itself, and S + {x} with x's join phantoms for every x in
/// the pool. `round` (1-based) is a label only.
struct RoundDeltaInput
{
    int round = 0;
    Design prefix;
    std::vector<const Candidate*> pool;
};

/// Delta_r(S) of one RoundDeltaInput and how it was assembled.
struct RoundDeltaResult
{
    double delta = 0.0;                           // Delta_r(S) = max_T delta_by_table[T]
    std::string argmax_table;                     // first table attaining delta; "" if no job
    std::map<std::string, double> delta_by_table; // Delta_T, every probed table
    size_t designs = 0;                           // |J_r(S)| = 1 + pool.size()
    size_t jobs = 0;                              // (design, probed table) pairs priced
    /// (design, table) pairs skipped because the slot's aux does not build: a
    /// prefix member (an audit failure: the released index was never priced)
    /// apart from a pool candidate (prices as no index, exactly as gain does).
    size_t aux_missing_prefix = 0;
    size_t aux_missing_pool = 0;
    /// (probed table, query) pairs whose per-query max came from a design that
    /// carries join phantoms: shows the Phi(x, S) part of J_r(S) is priced.
    size_t phantom_steps = 0;

    bool operator==(const RoundDeltaResult&) const = default;
};

/// Lowering consistency of the J_r(S) designs of one RoundDeltaInput
/// (WhatIf::round_lowering_check).
struct RoundLoweringStats
{
    size_t designs = 0;         // designs in J_r(S)
    size_t checks = 0;          // (design, usable query) pairs
    size_t failures = 0;        // pairs that do not lower here (priced at the baseline)
    size_t forced_checks = 0;   // (design, probed table, flavour, probe point, query) tuples
    size_t forced_mismatch = 0; // forced all-plain lowering differs from the real lowering
    size_t member_mismatch = 0; // a family member runnable at the real windows xor forced
    std::vector<std::string> mismatches; // one line per mismatch
    std::vector<std::string> flips;      // here vs neighbour (neighbour mode only)
};

/// Public pad bound of an expectation-mode (what-if) auxiliary: one probe's
/// priced windows together hold at most row_count + this many rows. Twice the
/// largest prefix sum of the trees' noise offsets (dp_range_tree, hilbert,
/// lex) or num_bins * (pos - neg) (flat). Data-independent. Used at the upper
/// evaluation point: the per-round bound of the selection (selection_round_delta)
/// and the PRIVDEX_DELTA_EVAL=upper diagnostics; 0 for other kinds.
[[nodiscard]] int64_t public_window_pad_bound(const AuxEntry& aux);

/// Planner-aligned what-if cost estimator: every score is computed by running
/// the REAL query pipeline -- build_ir + lower_ir against a catalog holding
/// hypothetical deterministic-expectation indexes -- and pricing the resulting
/// physical plan step by step (hypothetical.h). The estimate therefore reflects
/// the probe geometry, the payload-coverage rule, and the index cost gate
/// exactly as production lowering applies them; an index the engine would
/// refuse to use scores zero gain by construction.
///
/// Determinism: the hypothetical index trees replace every noise draw with its
/// integerized expectation, and lowering is deterministic, so each score is a
/// deterministic function of D -- the property the Report-Noisy-Max sensitivity
/// bound relies on.
///
/// The constructor registers metadata-only table entries into the primary
/// Catalog; designs are swapped in and out via register/unregister of
/// hypothetical auxiliaries around each evaluation. delta_bound and gains()
/// evaluate designs from worker threads, each pricing against a
/// Catalog::ThreadLocalOverlay (aux registrations stay thread-private, table
/// lookups fall through to the shared primary); the lazy aux/phantom/memo
/// caches are mutex-guarded, so all const methods are thread-safe.
class WhatIf
{
public:
    WhatIf(const Workload& workload,
           const SchemaView& schema,
           const DataStats& stats,
           const AdvisorParams& params);

    /// Full workload cost under the applied design.
    [[nodiscard]] double estimate_cost(const Design& applied) const;

    /// Weighted no-index workload cost C(empty). A PUBLIC quantity: with no
    /// probes in the plan, every operator is priced from public row counts and
    /// public plan shapes alone, so it can ship in the configuration.
    /// Upper-bounds every realizable gain: gain = C(S) - C(S+x) <= C(S) <=
    /// C(empty), the second step because the cost gates switch plans only when
    /// strictly cheaper (and lower failures fall back to the baseline). Used to
    /// derive the selection clip bound.
    [[nodiscard]] double baseline_workload_cost() const;

    /// Marginal gain G(x | S) = C(S) - C(S ∪ {x}). `current` must not already
    /// contain an index on x.table (one slot per table).
    ///
    /// With join phantoms enabled, the C(S ∪ {x}) side may additionally carry
    /// a phantom histogram on the counterpart of each of x's workload join
    /// edges whose table slot is still free in `current` (see
    /// enable_join_phantoms). C(S) is always phantom-free.
    [[nodiscard]] double gain(const Candidate& x, const Design& current) const;

    /// Batch scorer: out[i] = gain(*xs[i], current), evaluated across
    /// advisor_threads() workers (each against a private catalog overlay).
    /// Pricing is deterministic and the caches only memoize, so the values
    /// are identical to sequential gain() calls; only wall-clock changes.
    /// Wired into run_private_selection as its GainBatchFn.
    [[nodiscard]] std::vector<double> gains(
        const std::vector<const Candidate*>& xs, const Design& current) const;

    /// Opt in to join-phantom pricing, the greedy bootstrap for two-sided
    /// bucket joins (the paper's temporary join-key histograms): the bucketed
    /// shape needs an index on both sides, so the first side is priced together
    /// with a stand-in for the second. When enabled, gain(x, S) prices the
    /// design side with a phantom uniform histogram on the counterpart table
    /// of each of x's join edges, provided (a) that table's slot is still
    /// free in S and (b) `candidates` contains a join-key candidate for the
    /// counterpart, so a later round can complete the pair
    /// (its conditional gain then needs no phantom: both sides exist in the
    /// hypothetical design).
    ///
    /// The phantom is data-independent -- public row count spread uniformly
    /// over the declared domain -- so it contributes nothing to the
    /// per-neighbor gain movement.
    ///
    /// Phantoms follow the structure class: a flat (special_index) candidate
    /// takes only flat phantoms, admitted by flat candidates on the
    /// counterpart; every other candidate takes only IDX1 phantoms, admitted
    /// by non-flat candidates. A run restricted to one class
    /// (candidate.families) never prices a partner it could not build.
    void enable_join_phantoms(const std::vector<Candidate>& candidates);

    /// Public per-neighbor bound on the gain moves of designs with one or two
    /// indexes (the paper's public baseline bound); times sensitivity_margin it
    /// is the floor of the per-round noise scale. Computed by finite differences of the
    /// lowering + price_plan pipeline.
    ///
    /// For every table T with a candidate, every candidate design touching T
    /// (the candidate alone, and paired with each other-table candidate so
    /// bucket-join shapes are reachable), and every member of each query's
    /// bucket-join plan family (plain and bucketed with K = 1, 2, ..., 32;
    /// lower_ir prices a query as the family minimum, which moves no more
    /// than its steepest member): lower the workload with every design
    /// member's probe windows pinned at its public row bound, reprice with
    /// T's windows one row larger (on the nu bucket windows one bin can reach
    /// for a bucketed member), and take the per-query maximum difference over
    /// members. Delta(T) = 4 * sum_q w_q * nu_q * A_q with nu_q = 1 (all
    /// families return windows whose priced size depends only on their own
    /// disjoint bin sets; bucket-window multiplicity is inside A_q); the result
    /// is max_T Delta(T).
    ///
    /// Every input is public (schema row bounds, plan shapes, weights), so
    /// the returned constant can ship in the selection configuration. The
    /// differences are evaluated at the public table size, windows (N-1, N), in
    /// two flavors whose max is taken: the REAL scan gate (the probe step prices the threshold
    /// switch to the scan branch) and PlannerForceScope::Flag::kIndexApply
    /// (the indexed branch's own last step); together they majorize the
    /// min-gate's movement. Differences are taken in absolute value.
    /// Jobs whose plans contain a degree compaction (FK-FK SUM/COUNT routes)
    /// are additionally priced with the compaction suppressed
    /// (PlannerForceScope::Flag::kSuppressDegreeCompact): the gate is a min of
    /// the two shapes' prices, and the un-compacted branch is the steeper
    /// one at the endpoint.
    ///
    /// Evaluated on designs with one or two indexes. This value times
    /// sensitivity_margin is the public floor of each round's noise. Each round
    /// uses the larger of this floor and selection_round_delta, which covers every
    /// design that the round scores.
    ///
    /// PRIVDEX_DELTA_EVAL (diagnostic, never set in production; the
    /// selection's per-round bound pins its own point and never reads it) moves
    /// the evaluation point: "upper" bases the step at N - 1 +
    /// public_window_pad_bound (the largest window an expectation-mode probe
    /// can price), "frac:<f>" at floor(f * (N - 1)); unset or "endpoint" is
    /// the deployed N - 1. PRIVDEX_DELTA_SHAPES=scored (same diagnostic) also
    /// prices pairs together with phantoms.
    /// Any other value of either variable throws std::invalid_argument.
    [[nodiscard]] double delta_bound(
        const std::vector<Candidate>& candidates) const;

    /// Neighbour test (owner-side diagnostic): checks that replacing rows does not
    /// change which plans lower. For every scored design shape holding a candidate on
    /// `table` -- the candidate alone, with its phantoms, paired with each
    /// other-table candidate, and each pair with either side's phantoms --
    /// compare per query whether the workload lowers here and under `neighbor`,
    /// a WhatIf over a database that differs from this one in rows of `table`
    /// only (same workload, schema and params; phantoms enabled on both). Also
    /// compares whether each candidate on `table` builds an auxiliary at all.
    /// Returns one line per difference (empty: no flip); `shapes_out` receives
    /// the number of shapes compared. Every auxiliary of this instance must
    /// already be built (prewarm_auxiliaries) when the caller edits the shared
    /// DataStats in place to form the neighbour.
    [[nodiscard]] std::vector<std::string> lowering_flips(
        const WhatIf& neighbor, const std::vector<Candidate>& candidates,
        const std::string& table, size_t* shapes_out = nullptr) const;

    /// Check of the default execution route "orq" (owner-side diagnostic):
    /// lower every usable query under the empty design and every scored shape
    /// (each candidate alone and with its phantoms, each cross-table pair and
    /// each pair with either side's phantoms) and report any lowered plan that
    /// carries a materialized pairing join (kMaterializedJoinEq), or whose
    /// price is not finite when c_pair is NaN (the orq route must never charge
    /// the pairing class). Returns one line per violation; `checks_out`
    /// receives the number of (shape, query) plans checked.
    [[nodiscard]] std::vector<std::string> route_violations(
        const std::vector<Candidate>& candidates, size_t* checks_out = nullptr) const;

    /// Delta_r(S) per input: max_T 4 sum_q w_q nu max_{J in J_r(S), T real-indexed in J}
    /// A_q^J(T), J_r(S) = {S} U {S + {x} + phantoms_for(x, S) : x in pool} -- exactly the
    /// designs round r prices (gain). The private selection reaches it through
    /// selection_round_delta (pin_upper = true); the audit of a finished run
    /// (privdex_advisor --round-delta-audit) calls it with pin_upper = false, so the
    /// evaluation point comes from PRIVDEX_DELTA_EVAL. Same per-job machinery as
    /// delta_bound (flavours, plan-family members, kNu = 1, factor 4) at the
    /// PRIVDEX_DELTA_EVAL point, or at the upper point when `pin_upper` (PRIVDEX_DELTA_EVAL
    /// is then never read and the [round-delta-eval] pad lines are not printed). With
    /// top_others (the default) and PRIVDEX_DELTA_EVAL=upper, tables other than the probed one
    /// are forced at N + pad, the largest window they can have; no effect in endpoint/frac
    /// modes; top_others = false reproduces delta_bound's base exactly.
    /// PRIVDEX_DELTA_SHAPES is ignored. All inputs' jobs share one parallel section and
    /// each result depends only on its own input.
    /// Clears the process-wide pad cache as delta_bound does, so calls on two instances
    /// (base and neighbour) must be sequential, never concurrent. Throws
    /// std::invalid_argument on a null prefix slot, a slot keyed by another table, a pool
    /// candidate on a filled table or a malformed PRIVDEX_DELTA_EVAL (unpinned only), and
    /// std::logic_error on a phantom over an indexed table (callers at a module edge catch
    /// both).
    [[nodiscard]] std::vector<RoundDeltaResult> round_delta_bound(
        const std::vector<RoundDeltaInput>& rounds, bool top_others = true,
        bool pin_upper = false) const;

    /// Delta_r(S) for one selection round: round_delta_bound on
    /// {prefix, pool} at the upper evaluation point with top_others, whatever
    /// PRIVDEX_DELTA_EVAL says, so the deployed floor (delta_bound, endpoint)
    /// and this per-round bound never share an environment switch. `prefix` is the
    /// released design S (table -> winner) and `pool` the round's feasible candidates in
    /// candidate order, exactly as run_private_selection holds them. Draws no DP noise
    /// and touches no gain cache; must not run concurrently with delta_bound or another
    /// round_delta_bound call (shared pad cache). Throws as round_delta_bound does, except
    /// never on PRIVDEX_DELTA_EVAL.
    [[nodiscard]] double selection_round_delta(const Design& prefix,
                                               const std::vector<const Candidate*>& pool) const;

    /// Rows added to every forced window of a non-probed table at the round audit's
    /// base: 1 under top_others with PRIVDEX_DELTA_EVAL=upper, else 0 -- the rule
    /// round_delta_bound applies at its own evaluation point (1 under top_others when pinned).
    /// Used by round_lowering_check and the audit's provenance lines. Throws
    /// std::invalid_argument on a malformed PRIVDEX_DELTA_EVAL.
    [[nodiscard]] static int64_t round_nonprobe_extra(bool top_others);

    /// Self-check of round_delta_bound on the J_r(S) designs (owner-side diagnostic), one
    /// result per input: a query's cost is the minimum over a public plan
    /// family, and which plans lower does not depend on the private rows. Without
    /// `neighbor`: per design and usable query, whether the workload lowers at the real
    /// windows (workload_cost's predicate) against the all-plain forced lowering that
    /// forced_member_costs falls back on, for every probed table, flavour and probe point
    /// at round_delta_bound's base for the same `top_others` with pin_upper = false (the
    /// PRIVDEX_DELTA_EVAL point; run under PRIVDEX_DELTA_EVAL=upper to check the point the
    /// selection uses); the all-plain forced price must equal forced_member_costs' entry 0
    /// bit for bit wherever it lowers (std::logic_error otherwise); and each plan-family
    /// member's runnability at the real windows against the forced windows (real-gate
    /// flavour). With `neighbor` (a WhatIf over a one-row neighbour, phantoms enabled):
    /// whether each design lowers, and which plan-family members run at the real
    /// windows, here vs there, and whether every prefix and pool candidate builds an
    /// aux on both sides. Sequential calls only (shares the pad cache with
    /// round_delta_bound).
    [[nodiscard]] std::vector<RoundLoweringStats> round_lowering_check(
        const std::vector<RoundDeltaInput>& rounds, const WhatIf* neighbor,
        bool top_others = true) const;

    /// Build (and cache) every candidate's auxiliary and phantoms now, so
    /// later calls never read the DataStats again.
    void prewarm_auxiliaries(const std::vector<Candidate>& candidates) const;

private:
    /// Per query: 1 = lowers under `applied` + `extra`, 0 = fails, 2 = the
    /// query is not usable (excluded from every evaluation).
    [[nodiscard]] std::vector<char> lowering_ok(
        const Design& applied, const std::vector<const AuxEntry*>& extra) const;

    /// (table, identity_tag, attrs): the type tag keeps an IDX3 [K, F...] and a
    /// hilbert candidate over the same column list apart in the caches.
    using CandidateKey = std::tuple<std::string, int, std::vector<std::string>>;

    /// Lazily build (and cache) the hypothetical auxiliary for a candidate.
    /// Returns nullptr when the builder rejects it; the candidate then prices
    /// as "no index", never as an error.
    [[nodiscard]] const AuxEntry* aux_for(const Candidate& cand) const;

    /// Cost of the whole workload with the design's auxiliaries registered,
    /// plus any `extra` auxiliaries (join phantoms) alongside them.
    [[nodiscard]] double workload_cost(
        const Design& applied,
        const std::vector<const AuxEntry*>& extra = {}) const;

    /// Per-query costs of every member of the query's bucket-join plan family
    /// (bucket_family_members, BucketFamilyMemberScope) with every design
    /// member's probe windows forced to its table's public row bound minus one
    /// (the last gate-open window); `probe_table`'s windows get `probe_delta`
    /// extra rows, so a probe step crosses the scan gate's threshold (the
    /// bucket-join lowering keeps that step on the nu bucket windows one bin
    /// can reach). `extra` auxiliaries (join phantoms) are forced the same way.
    /// out[i][0] is the all-plain member; a query without bucket-join sites has
    /// only that entry, and one that fails to lower falls back to its baseline
    /// cost, exactly like workload_cost. A member that is not runnable at these
    /// windows is NaN. Uncached (each call runs against a distinct forced
    /// catalog). When `saw_degree_compact` is given it is set to true if any
    /// lowered plan carried a kOrqCompact step (delta_bound then prices the
    /// un-compacted branch as well); it is never reset to false.
    /// `nonprobe_extra` rows are added to every forced window of a table other
    /// than `probe_table` (round_delta_bound's top_others base); delta_bound never
    /// passes it. `pin_upper` forces the upper evaluation point without reading
    /// PRIVDEX_DELTA_EVAL (selection_round_delta); delta_bound never passes it.
    [[nodiscard]] std::vector<std::vector<double>> forced_member_costs(
        const Design& applied,
        const std::string& probe_table,
        int64_t probe_delta,
        const std::vector<const AuxEntry*>& extra = {},
        bool* saw_degree_compact = nullptr,
        int64_t nonprobe_extra = 0,
        bool pin_upper = false) const;

    /// Per-query forced step of one job -- `design` + `extra` phantoms probed
    /// on `table`: delta_bound's per-job body verbatim (two index-apply
    /// flavours, the suppressed-compaction flavour when a plan compacted, the
    /// per-member max of |probe - base|), with `nonprobe_extra` passed to every
    /// forced_member_costs call. Tests check that both agree bit for bit.
    /// `pin_upper` is passed to every forced_member_costs call.
    [[nodiscard]] std::vector<double> forced_job_steps(
        const Design& design, const std::string& table,
        const std::vector<const AuxEntry*>& extra, int64_t nonprobe_extra,
        bool pin_upper) const;

    /// One design of J_r(S): input index, the pool candidate it adds (nullptr
    /// for S itself), the design and that candidate's phantoms_for(x, S).
    struct RoundDesign
    {
        size_t input = 0;
        const Candidate* owner = nullptr;
        Design design;
        std::vector<const AuxEntry*> extra;
    };

    /// Validate `rounds` (std::invalid_argument, see round_delta_bound) and list
    /// every design of every J_r(S), building each aux and phantom on the
    /// calling thread so parallel workers only look them up. Throws
    /// std::logic_error if a phantom sits on a table the design indexes (gain
    /// never prices one there, and the audit never probes a phantom). `caller`
    /// prefixes every error message.
    [[nodiscard]] std::vector<RoundDesign> round_designs(
        const std::vector<RoundDeltaInput>& rounds, const char* caller) const;

    /// Per query: 1 = the all-plain member lowers with every aux forced exactly
    /// as forced_member_costs forces it for the same arguments, 0 = it does not
    /// (forced_member_costs then prices the baseline), 2 = query unusable.
    /// `price` receives the all-plain plan's price_plan value where it lowers
    /// (NaN elsewhere). Must stay in step with forced_member_costs' forcing;
    /// round_lowering_check checks both directions: every 0 against the
    /// baseline fallback, every 1 against entry 0's price, bit for bit.
    [[nodiscard]] std::vector<char> forced_plain_lowers(
        const Design& applied, const std::string& probe_table, int64_t probe_delta,
        const std::vector<const AuxEntry*>& extra, int64_t nonprobe_extra,
        std::vector<double>& price) const;

    /// Per usable query at the real (data) windows: entry 0 = the all-plain
    /// member lowers (1/0); then, when it does on the orq route with bucket-join
    /// sites, one entry per other member of bucket_family_members(sites) (1 =
    /// runnable), the layout of forced_member_costs' per-query vector.
    [[nodiscard]] std::vector<std::vector<char>> real_member_runnable(
        const Design& applied, const std::vector<const AuxEntry*>& extra) const;

    /// Lazily build (and cache) the phantom uniform histogram on
    /// `table.column`: the table's PUBLIC row count spread evenly over the
    /// declared domain, run through the ordinary deterministic-expectation
    /// builder. Data-independent by construction. Returns nullptr when the
    /// schema lacks a usable declared domain or the builder rejects it.
    /// `flat` builds a flat (special_index) phantom instead of an IDX1 one.
    [[nodiscard]] const AuxEntry* phantom_for(const std::string& table,
                                              const std::string& column,
                                              bool flat) const;

    /// Phantoms triggered by candidate x under `current`: for each workload
    /// join edge touching one of x's attrs, the counterpart endpoint whose
    /// table slot is still free (see enable_join_phantoms for the rules).
    [[nodiscard]] std::vector<const AuxEntry*> phantoms_for(
        const Candidate& x, const Design& current) const;

    const Workload& workload_;
    const SchemaView& schema_;
    const DataStats& stats_;
    AdvisorParams params_;

    /// Per-query cost under the empty design; also the fallback for a query
    /// that fails to lower under some hypothetical design.
    std::vector<double> baseline_cost_;
    /// Queries that do not lower even without indexes are excluded from every
    /// evaluation (they contribute equally to all designs).
    std::vector<bool> query_usable_;

    /// Physical (table, column) join endpoints observed in the workload:
    /// endpoint -> its counterpart endpoints. Built once in the constructor.
    std::map<std::pair<std::string, std::string>,
             std::set<std::pair<std::string, std::string>>> join_edges_;
    /// Subset of join_edges_ admissible for phantom pricing: the counterpart
    /// table has a join-key candidate, so the pair can complete for real.
    /// Empty until enable_join_phantoms is called (phantoms off).
    std::map<std::pair<std::string, std::string>,
             std::set<std::pair<std::string, std::string>>> phantom_partners_;
    /// The same for flat candidates: counterparts with a flat candidate.
    std::map<std::pair<std::string, std::string>,
             std::set<std::pair<std::string, std::string>>> flat_phantom_partners_;

    mutable std::map<CandidateKey, AuxEntry> aux_cache_;
    mutable std::set<CandidateKey> aux_failed_;
    /// Keyed by (table, column, flat).
    using PhantomKey = std::tuple<std::string, std::string, bool>;
    mutable std::map<PhantomKey, AuxEntry> phantom_cache_;
    mutable std::set<PhantomKey> phantom_failed_;
    /// Memoized workload cost per design (keyed by its sorted aux names):
    /// each selection round scores every candidate against the same base
    /// design, so C(S) is reused across the whole round.
    mutable std::map<std::vector<std::string>, double> cost_cache_;

    /// Guards the four aux/phantom caches above. Cold misses build under the
    /// lock; delta_bound and gains() prewarm sequentially so worker threads
    /// only take it for lookups. Entries are never erased, and both maps are
    /// node-based, so returned pointers stay valid outside the lock.
    mutable std::mutex aux_mu_;
    /// Guards cost_cache_. Pricing runs outside the lock; a concurrent
    /// double-compute of the same key stores the same deterministic value.
    mutable std::mutex cost_mu_;
};

} // namespace privdex::advisor
