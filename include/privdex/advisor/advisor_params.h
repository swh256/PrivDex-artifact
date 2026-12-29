#pragma once

#include <cstdint>
#include <string>

#include "privdex/planner/execution_route.h"

namespace privdex::advisor
{

/// Parsed, validated advisor configuration. All values are public. Budget is
/// expressed as a fraction in the JSON and the absolute split is computed here
/// so callers never see an inconsistent `eps_sel + eps_idx != epsilon_total`.
struct AdvisorParams
{
    // privacy
    double epsilon_total = 0.0;
    double delta_total = 0.0;     // delta_bar: spent entirely on index construction
    double select_fraction = 0.0; // eps_sel = f * eps_total

    double eps_sel = 0.0; // computed: select_fraction * epsilon_total
    double eps_idx = 0.0; // computed: (1 - select_fraction) * epsilon_total

    // selection. The clip bound and the noise scale of Report Noisy Max (RNM)
    // are separate: clip_bound caps the score range (utility; must sit
    // above any realizable gain), while the noise scale of round r is
    // 2 max(floor, Delta_r(S)) / eps_r. The public floor is
    // sensitivity_margin * WhatIf::delta_bound (ten times the paper's public
    // baseline bound); Delta_r(S) is WhatIf::selection_round_delta.
    // clip_bound is optional in the JSON: when absent (0 here) the advisor
    // derives it as 2x the no-index workload cost, a public per-workload
    // upper bound on every gain (WhatIf::baseline_workload_cost), so it never
    // clips a real score and tracks workload/scale changes automatically.
    double clip_bound = 0.0;          // 0 = derive at run time
    double sensitivity_margin = 10.0; // floor = margin * WhatIf::delta_bound
    // Experiment-only override: a positive value is used as every round's
    // sensitivity, and neither delta_bound nor the per-round bound is computed
    // (SelectionConfig::fixed_scale). Two uses: a value near 0 gives a noise-free
    // greedy reference, and a value equal to clip_bound gives the simpler
    // mechanism whose noise is scaled to the clip bound. 0 (default) = the
    // private mechanism.
    // Read from selection.gain_sensitivity_override only.
    double gain_sensitivity_override = 0.0;

    // candidate
    int64_t n_min = 0; // skip tables with fewer than n_min rows (0 disables)

    /// Index families candidate generation may emit (candidate.families in
    /// the JSON, optional). Absent keeps the three tree families; a subset
    /// restricts selection to those families, which is how the ablation's
    /// "SPECIAL index, private advisor" design is produced. A filter only: it
    /// never changes the order of the candidates that remain (that order feeds
    /// the RNM draws). `idx6` (JSON key "idx6") is the paper's IDX3,
    /// lex_composite; `flat` is the SPECIAL index.
    struct Families
    {
        bool idx1 = true;
        bool idx2 = true;
        bool idx6 = true;
        bool flat = false;
    };
    Families families;

    // cost model (public unit costs measured by the calibration
    // microbenchmark, tools/calibration)
    double c_pair = 0.0;
    double c_row = 0.0;
    double c_q = 0.0; // quicksort: cost = c_q * n * log2(n) per sorted width n
    // Rank-route compaction: cost = c_compact * n (linear). Dominated by the
    // joint secret shuffle, so like c_q it is measured with 4 payload columns
    // and timed as the maximum over ranks, which includes the client's time for
    // the shuffle correlations.
    // Optional in the config JSON; the experiments set 4.85.
    double c_compact = 41.0;

    // physical (public, deterministic functions of domain metadata + eps_idx).
    // Each index family has its own grid resolution, parsed from physical.idx1 /
    // physical.idx2 / physical.idx6 (the JSON key idx6 is the paper's IDX3).
    int64_t rows_per_bin = 0;         // IDX1 block count N = ceil(n_rows/rows_per_bin)
    int64_t hilbert_bits = 0;         // IDX2 per-ordered-dim grid resolution
    int64_t idx6_hilbert_bits = 0;    // IDX3 (lex_composite) per-dim grid resolution

    /// Execution route the what-if plans against. Not a key of the parameter
    /// file: designs are priced on the route that the service runs by default.
    ExecutionRoute execution_route = ExecutionRoute::kOrq;
};

/// Strict parser for advisor_params.json. On any missing field, type mismatch,
/// or out-of-range value, returns false with a path-keyed diagnostic in
/// `error_out` (e.g. "privacy.select_fraction: ..."). On success `out` carries
/// the validated params with `eps_sel`/`eps_idx` already computed.
[[nodiscard]] bool parse_advisor_params(const std::string& path,
                                        AdvisorParams& out,
                                        std::string& error_out);

} // namespace privdex::advisor
