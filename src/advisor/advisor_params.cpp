#include "privdex/advisor/advisor_params.h"

#include <fstream>
#include <string>

#include <nlohmann/json.hpp>

namespace privdex::advisor
{

namespace
{

using json = nlohmann::json;

/// Fetch a required sub-object. Keeps diagnostics path-keyed.
bool require_object(const json& j,
                    const char* field,
                    const std::string& ctx,
                    const json*& out,
                    std::string& err)
{
    if (!j.contains(field) || !j[field].is_object())
    {
        err = ctx + field + ": missing or non-object section";
        return false;
    }
    out = &j[field];
    return true;
}

bool require_double(const json& j,
                    const char* field,
                    const std::string& ctx,
                    double& out,
                    std::string& err)
{
    if (!j.contains(field) || !j[field].is_number())
    {
        err = ctx + field + ": missing or non-number field";
        return false;
    }
    out = j[field].get<double>();
    return true;
}

bool require_int(const json& j,
                 const char* field,
                 const std::string& ctx,
                 int64_t& out,
                 std::string& err)
{
    if (!j.contains(field) || !j[field].is_number_integer())
    {
        err = ctx + field + ": missing or non-integer field";
        return false;
    }
    out = j[field].get<int64_t>();
    return true;
}

} // namespace

bool parse_advisor_params(const std::string& path,
                          AdvisorParams& out,
                          std::string& error_out)
{
    std::ifstream in(path);
    if (!in)
    {
        error_out = "advisor params: cannot open file '" + path + "'";
        return false;
    }

    json j;
    try
    {
        j = json::parse(in);
    }
    catch (const json::parse_error& e)
    {
        error_out = "advisor params: JSON parse error: " + std::string(e.what());
        return false;
    }

    AdvisorParams p;

    const json* privacy = nullptr;
    if (!require_object(j, "privacy", "", privacy, error_out)) return false;
    if (!require_double(*privacy, "epsilon_total", "privacy.", p.epsilon_total, error_out))
        return false;
    if (!require_double(*privacy, "delta_total", "privacy.", p.delta_total, error_out))
        return false;
    if (!require_double(*privacy, "select_fraction", "privacy.", p.select_fraction,
                        error_out))
        return false;

    const json* selection = nullptr;
    if (!require_object(j, "selection", "", selection, error_out)) return false;
    if (selection->contains("clip_bound")
        && !require_double(*selection, "clip_bound", "selection.",
                           p.clip_bound, error_out))
        return false;
    if (selection->contains("sensitivity_margin")
        && !require_double(*selection, "sensitivity_margin", "selection.",
                           p.sensitivity_margin, error_out))
        return false;
    if (selection->contains("gain_sensitivity_override")
        && !require_double(*selection, "gain_sensitivity_override",
                           "selection.", p.gain_sensitivity_override,
                           error_out))
        return false;

    const json* candidate = nullptr;
    if (!require_object(j, "candidate", "", candidate, error_out)) return false;
    if (!require_int(*candidate, "n_min", "candidate.", p.n_min, error_out)) return false;
    if (candidate->contains("families"))
    {
        const json& families = (*candidate)["families"];
        if (!families.is_array() || families.empty())
        {
            error_out = "candidate.families: must be a non-empty array of family "
                        "names (idx1, idx2, idx6, flat)";
            return false;
        }
        p.families = {false, false, false, false};
        for (const auto& entry : families)
        {
            const std::string name = entry.is_string() ? entry.get<std::string>() : "";
            bool* slot = name == "idx1"   ? &p.families.idx1
                         : name == "idx2" ? &p.families.idx2
                         : name == "idx6" ? &p.families.idx6
                         : name == "flat" ? &p.families.flat
                                          : nullptr;
            if (slot == nullptr)
            {
                error_out = "candidate.families: unknown family " + entry.dump()
                            + " (expected idx1, idx2, idx6, flat)";
                return false;
            }
            if (*slot)
            {
                error_out = "candidate.families: family '" + name + "' listed twice";
                return false;
            }
            *slot = true;
        }
    }

    const json* cost = nullptr;
    if (!require_object(j, "cost_model", "", cost, error_out)) return false;
    if (!require_double(*cost, "c_pair", "cost_model.", p.c_pair, error_out)) return false;
    if (!require_double(*cost, "c_row", "cost_model.", p.c_row, error_out)) return false;
    if (!require_double(*cost, "c_q", "cost_model.", p.c_q, error_out)) return false;
    // Optional: rank-route compaction unit cost; absent keeps the calibrated
    // default from AdvisorParams.
    if (cost->contains("c_compact")
        && !require_double(*cost, "c_compact", "cost_model.", p.c_compact,
                           error_out))
    {
        return false;
    }

    const json* physical = nullptr;
    if (!require_object(j, "physical", "", physical, error_out)) return false;
    // Each index family owns a sub-object so its physical parameters stay
    // independent: idx1 (rows_per_bin), idx2 (hilbert_bits), idx6 (its own
    // hilbert_bits -- a coarse lex grid must not inherit the fine idx2 grid).
    const json* idx1 = nullptr;
    if (!require_object(*physical, "idx1", "physical.", idx1, error_out)) return false;
    if (!require_int(*idx1, "rows_per_bin", "physical.idx1.", p.rows_per_bin,
                     error_out))
        return false;
    const json* idx2 = nullptr;
    if (!require_object(*physical, "idx2", "physical.", idx2, error_out)) return false;
    if (!require_int(*idx2, "hilbert_bits", "physical.idx2.", p.hilbert_bits, error_out))
        return false;
    const json* idx6 = nullptr;
    if (!require_object(*physical, "idx6", "physical.", idx6, error_out)) return false;
    if (!require_int(*idx6, "hilbert_bits", "physical.idx6.", p.idx6_hilbert_bits,
                     error_out))
        return false;

    // Range validation. Mirrors index_advisor_config.h's strict style.
    if (!(p.epsilon_total > 0.0))
    {
        error_out = "privacy.epsilon_total: must be > 0";
        return false;
    }
    if (!(p.delta_total > 0.0 && p.delta_total < 1.0))
    {
        error_out = "privacy.delta_total: must be in (0, 1)";
        return false;
    }
    if (!(p.select_fraction >= 0.0 && p.select_fraction < 1.0))
    {
        error_out = "privacy.select_fraction: must be in [0, 1)";
        return false;
    }
    if (!(p.clip_bound >= 0.0))
    {
        error_out = "selection.clip_bound: must be > 0 (or absent to derive "
                    "it from the no-index workload cost)";
        return false;
    }
    if (!(p.sensitivity_margin >= 1.0))
    {
        error_out = "selection.sensitivity_margin: must be >= 1";
        return false;
    }
    if (!(p.gain_sensitivity_override >= 0.0))
    {
        error_out = "selection.gain_sensitivity_override: must be >= 0 "
                    "(0 = private mechanism: floor from delta_bound plus the per-round bound; "
                    "a positive value is the experiment-only fixed scale)";
        return false;
    }
    if (p.n_min < 0)
    {
        error_out = "candidate.n_min: must be >= 0";
        return false;
    }
    if (!(p.c_pair > 0.0))
    {
        error_out = "cost_model.c_pair: must be > 0";
        return false;
    }
    if (!(p.c_row > 0.0))
    {
        error_out = "cost_model.c_row: must be > 0";
        return false;
    }
    if (!(p.c_q > 0.0))
    {
        error_out = "cost_model.c_q: must be > 0";
        return false;
    }
    if (!(p.c_compact > 0.0))
    {
        error_out = "cost_model.c_compact: must be > 0";
        return false;
    }
    if (p.rows_per_bin < 1)
    {
        error_out = "physical.idx1.rows_per_bin: must be >= 1";
        return false;
    }
    if (p.hilbert_bits < 1)
    {
        error_out = "physical.idx2.hilbert_bits: must be >= 1";
        return false;
    }
    if (p.idx6_hilbert_bits < 1)
    {
        error_out = "physical.idx6.hilbert_bits: must be >= 1";
        return false;
    }
    // Public deterministic budget split: eps_total = eps_sel + eps_idx.
    p.eps_sel = p.select_fraction * p.epsilon_total;
    p.eps_idx = p.epsilon_total - p.eps_sel;

    out = p;
    return true;
}

} // namespace privdex::advisor
