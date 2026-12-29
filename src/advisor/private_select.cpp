#include "privdex/advisor/private_select.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>

#include "privdex/dp/laplace.h"

namespace privdex::advisor
{

namespace
{

/// Clip a raw gain to the public score range [0, clip_bound]. The clip is
/// 1-Lipschitz, so it never enlarges the per-neighbor sensitivity the noise
/// scale is calibrated to.
///
/// The cap U = clip_bound never takes effect: no gain exceeds the workload cost
/// without indexes, and the default U is twice that cost (advisor_main.cpp). Only
/// a smaller `selection.clip_bound` in the parameter file could cut a gain.
double clip_gain(double gain, double clip_bound)
{
    return std::min(clip_bound, std::max(0.0, gain));
}

std::string candidate_label(const Candidate& c)
{
    std::string label = c.is_idx1()   ? "IDX1:"
                        : c.is_idx6() ? "IDX3:"
                        : c.is_flat() ? "FLAT:"
                                      : "IDX2:";
    label += c.table + "(";
    for (size_t a = 0; a < c.attrs.size(); ++a) label += (a ? "," : "") + c.attrs[a];
    return label + ")";
}

} // namespace

std::vector<Candidate> run_private_selection(const std::vector<Candidate>& candidates,
                                             const SelectionConfig& config,
                                             const GainFn& gain,
                                             const RoundDeltaFn& round_delta,
                                             const GainBatchFn& gain_batch)
{
    if (!config.fixed_scale && !round_delta)
    {
        throw std::invalid_argument(
            "run_private_selection: the private mechanism needs the per-round bound (round_delta);"
            " only the experiment-only fixed_scale mode runs without it");
    }
    std::vector<Candidate> selected;
    if (candidates.empty()) return selected;

    // R = number of distinct tables that have at least one candidate. Public,
    // so the round count leaks nothing.
    std::set<std::string> tables;
    for (const auto& c : candidates) tables.insert(c.table);
    const int64_t r_rounds = static_cast<int64_t>(tables.size());
    if (r_rounds == 0) return selected;

    const double eps_r = config.eps_sel / static_cast<double>(r_rounds);

    // One index per table. The per-round bound (WhatIf::selection_round_delta) and the
    // budget split rely on this rule.
    Design design;                  // table -> chosen candidate (filled slots)
    std::set<std::string> filled;   // tables whose slot is taken

    for (int64_t round = 0; round < r_rounds; ++round)
    {
        // Scoring and noise are separated so the batch scorer can fan the
        // gains out across threads while the Laplace stream stays on this
        // thread, consumed once per feasible candidate in `candidates` order,
        // so the selected design does not depend on which scorer ran. The
        // per-round bound below draws nothing.
        std::vector<const Candidate*> feasible;
        feasible.reserve(candidates.size());
        for (const Candidate& cand : candidates)
        {
            if (!filled.count(cand.table)) feasible.push_back(&cand);
        }

        std::vector<double> raw;
        if (gain_batch)
        {
            raw = gain_batch(feasible, design);
        }
        else
        {
            raw.reserve(feasible.size());
            for (const Candidate* cand : feasible)
            {
                raw.push_back(gain(*cand, design));
            }
        }

        // This round's sensitivity is max(floor, Delta_r(S)), where S is the
        // released prefix.
        double round_sensitivity = config.gain_sensitivity;
        double delta_r = 0.0;
        if (!config.fixed_scale)
        {
            delta_r = round_delta(design, feasible);
            if (!std::isfinite(delta_r) || delta_r < 0.0)
            {
                std::ostringstream msg;
                msg << std::setprecision(17) << "run_private_selection: round " << round + 1
                    << " per-round bound is " << delta_r << "; expected finite and >= 0";
                throw std::logic_error(msg.str());
            }
            round_sensitivity = std::max(config.gain_sensitivity, delta_r);
        }
        const double noise_scale = 2.0 * round_sensitivity / eps_r;
        {
            std::ostringstream line;
            line << std::setprecision(17) << "privdex_advisor: round_scale round=" << round + 1
                 << " of=" << r_rounds << " feasible=" << feasible.size();
            if (config.fixed_scale) line << " delta_r=fixed";
            else line << " delta_r=" << delta_r;
            line << " floor=" << config.gain_sensitivity
                 << " scale_from="
                 << (config.fixed_scale                              ? "fixed"
                     : round_sensitivity == config.gain_sensitivity ? "floor"
                                                                     : "round")
                 << " b=" << noise_scale << "\n";
            std::cerr << line.str();
        }

        const Candidate* winner = nullptr;
        double best_noisy = 0.0;
        bool have_winner = false;
        double winner_u = 0.0;
        for (size_t k = 0; k < feasible.size(); ++k)
        {
            const double u = clip_gain(raw[k], config.clip_bound);
            const double noisy = u + privdex::dp::sample_laplace(noise_scale);
            if (!have_winner || noisy > best_noisy)
            {
                best_noisy = noisy;
                winner = feasible[k];
                winner_u = u;
                have_winner = true;
            }
        }

        if (!have_winner) break; // no feasible candidate left
        if (config.report_round_gaps)
        {
            // Noise-free top two by clipped score, ties to the earlier
            // candidate (the order the noisy argmax scans).
            size_t first = 0;
            for (size_t k = 1; k < feasible.size(); ++k)
            {
                if (clip_gain(raw[k], config.clip_bound) > clip_gain(raw[first], config.clip_bound))
                {
                    first = k;
                }
            }
            const double u1 = clip_gain(raw[first], config.clip_bound);
            size_t second = feasible.size();
            for (size_t k = 0; k < feasible.size(); ++k)
            {
                if (k == first) continue;
                if (second == feasible.size()
                    || clip_gain(raw[k], config.clip_bound)
                           > clip_gain(raw[second], config.clip_bound))
                {
                    second = k;
                }
            }
            std::ostringstream line;
            line << std::setprecision(12) << "privdex_advisor: round_gap round=" << round + 1
                 << " of=" << r_rounds << " feasible=" << feasible.size() << " b=" << noise_scale
                 << " top1=" << candidate_label(*feasible[first]) << " u1=" << u1;
            if (second < feasible.size())
            {
                const double u2 = clip_gain(raw[second], config.clip_bound);
                line << " top2=" << candidate_label(*feasible[second]) << " u2=" << u2
                     << " gap=" << u1 - u2 << " gap_over_b=" << (u1 - u2) / noise_scale;
            }
            else
            {
                line << " top2=none";
            }
            line << " winner=" << candidate_label(*winner) << " u_winner=" << winner_u << "\n";
            std::cerr << line.str();
        }
        selected.push_back(*winner);
        filled.insert(winner->table);
        design[winner->table] = winner; // points into `candidates`
    }

    return selected;
}

} // namespace privdex::advisor
