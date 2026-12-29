#pragma once

#include <functional>
#include <vector>

#include "privdex/advisor/advisor_types.h"
#include "privdex/advisor/whatif.h"

namespace privdex::advisor
{

/// Public selection parameters. The clip bound and the noise scale are separate:
/// clip_bound caps the score range (utility knob, choose it above every
/// realizable gain), while the Laplace scale of round r is
/// 2 * max(gain_sensitivity, Delta_r(S)) / eps_r, where gain_sensitivity is the
/// public floor (WhatIf::delta_bound times the safety margin: ten times the
/// paper's public baseline bound) and Delta_r(S) the round's own bound
/// (RoundDeltaFn).
struct SelectionConfig
{
    double eps_sel = 0.0;          // total budget, split evenly across R rounds
    double clip_bound = 0.0;       // C_max: public score-range cap
    double gain_sensitivity = 0.0; // sensitivity floor; the fixed sensitivity if fixed_scale
    /// Owner-side evaluation diagnostic (privdex_advisor --report-round-gaps):
    /// print every round's noise-free top-two clipped scores, their gap, the
    /// Laplace scale and the released winner to stderr.
    /// It only reads the scores already computed and draws no noise, so the
    /// selected design is identical with or without it. The printed scores carry
    /// no noise: owner-side evaluation output.
    bool report_round_gaps = false;
    /// Experiment-only: every round uses gain_sensitivity as its sensitivity and
    /// no per-round bound is computed (params gain_sensitivity_override, for
    /// example a noise-free greedy reference). Off by default.
    bool fixed_scale = false;
};

/// Per-round sensitivity Delta_r(S): `prefix` is the released design S
/// (table -> winner) and `pool` the round's feasible candidates in candidate
/// order. Production: WhatIf::selection_round_delta. Must draw no DP noise (the
/// Laplace stream then stays one draw per feasible candidate) and return a
/// finite value >= 0.
using RoundDeltaFn =
    std::function<double(const Design&, const std::vector<const Candidate*>&)>;

/// Marginal-gain scorer: G(x | S) for candidate `x` under the current design.
/// In production this is WhatIf::gain; tests inject a deterministic stub.
using GainFn = std::function<double(const Candidate&, const Design&)>;

/// Optional batch scorer: gains for all feasible candidates of one round at
/// once (production: WhatIf::gains, which fans out across worker threads).
/// Must return exactly the values the per-candidate scorer would: the
/// selection separates scoring from the noise draws, so the Laplace stream
/// is consumed in the same order either way and the selected design is
/// bit-identical.
using GainBatchFn = std::function<std::vector<double>(
    const std::vector<const Candidate*>&, const Design&)>;

/// Private index selection via Report Noisy Max. Runs exactly R rounds, where R
/// is the number of distinct tables with a candidate. Each round, with released
/// design S and eps_r = eps_sel / R:
///   - scores every feasible candidate with the clipped gain
///     u = min(clip_bound, max(0, G(x | S)));
///   - computes Delta_r(S) = round_delta(S, feasible) and the scale
///     b_r = 2 * max(gain_sensitivity, Delta_r(S)) / eps_r;
///   - adds Lap(b_r) to each score and releases the argmax;
///   - fills that table's single slot and drops its remaining candidates.
/// There is no null configuration: every round emits a winner. One stderr
/// line per round ("round_scale") records Delta_r(S), the floor and b_r. Like
/// round_gap it is owner-side run output.
///
/// `round_delta` is required unless config.fixed_scale (experiment-only) is
/// set: std::invalid_argument otherwise, and std::logic_error when it returns
/// a non-finite or negative value. Exceptions from gain, gain_batch and
/// round_delta propagate unchanged. `candidates` must outlive the call (the
/// running design holds pointers into it). Returns the chosen candidates (one
/// per filled table).
[[nodiscard]] std::vector<Candidate> run_private_selection(
    const std::vector<Candidate>& candidates,
    const SelectionConfig& config,
    const GainFn& gain,
    const RoundDeltaFn& round_delta,
    const GainBatchFn& gain_batch = nullptr);

} // namespace privdex::advisor
