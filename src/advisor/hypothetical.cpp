#include "privdex/advisor/hypothetical.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <map>
#include <utility>

#include "privdex/advisor/candidate_gen.h"
#include "privdex/advisor/cost_model.h"
#include "privdex/snapshot/dp_range_tree_builder.h"
#include "privdex/snapshot/hilbert_builder.h"
#include "privdex/snapshot/special_index_builder.h"

namespace privdex::advisor
{

namespace
{

ColumnMeta make_column_meta(const ColumnInfo& ci)
{
    ColumnMeta cm;
    cm.name = ci.name;
    cm.logical_type =
        ci.is_string ? "string" : (ci.bit_width == 64 ? "int64" : "int32");
    cm.domain = ShareDomain::kBool;
    cm.bit_width = ci.bit_width;
    cm.domain_min = ci.domain_min;
    cm.domain_max = ci.domain_max;
    cm.encoding_kind = !ci.is_string ? ColumnEncodingKind::kNone
        : ci.has_vocabulary          ? ColumnEncodingKind::kDictSorted
                                     : ColumnEncodingKind::kDictFirstSeen;
    cm.encoding_preserves_lexical_order = ci.has_vocabulary;
    cm.is_primary_key = ci.is_primary_key;
    // String literals in the workload resolve through this dictionary; the
    // ids match DataStats' surrogate encoding because both come from the
    // declared vocabulary. Every hypothetical index copies it.
    cm.dictionary.entries = ci.dictionary_entries;
    return cm;
}

std::string aux_name_for(const Candidate& cand)
{
    std::string name = "whatif_" + cand.table;
    for (const auto& a : cand.attrs) name += "__" + a;
    // Same column list, different linearization: keep the design-cost cache
    // (keyed by aux names) and the catalog registration unambiguous.
    if (cand.is_idx6()) name += "__lex";
    if (cand.is_flat()) name += "__flat";
    return name;
}

} // namespace

TableEntry make_hypothetical_table(const TableSchema& ts)
{
    TableEntry entry;
    entry.name = ts.name;
    entry.role = ts.role;
    entry.row_count = ts.row_count;
    entry.columns.reserve(ts.columns.size());
    for (const auto& ci : ts.columns)
    {
        entry.columns.push_back(make_column_meta(ci));
    }
    return entry;
}

bool make_hypothetical_aux(const Candidate& cand,
                           const TableSchema& ts,
                           const DataStats::Table& data,
                           const AdvisorParams& params,
                           AuxEntry& out,
                           std::string& error_out)
{
    out = AuxEntry{};
    out.name = aux_name_for(cand);
    out.base_table = cand.table;
    out.row_count = data.row_count;
    // Full base-column payload, exactly what privdex_mkindex materializes, so
    // lowering's payload-coverage rule takes the window-gather fast path.
    for (const auto& ci : ts.columns)
    {
        out.columns.push_back(make_column_meta(ci));
    }

    auto column_of = [&](const std::string& name) -> const std::vector<int64_t>*
    {
        auto it = data.columns.find(name);
        return it == data.columns.end() ? nullptr : &it->second;
    };

    if (cand.is_idx1() || cand.is_flat())
    {
        const std::string& col_name = cand.attrs.front();
        const std::vector<int64_t>* values = column_of(col_name);
        if (values == nullptr)
        {
            error_out = "what-if: no plaintext for " + cand.table + "."
                        + col_name;
            return false;
        }
        const ColumnInfo* ci = ts.find(col_name);
        if (ci == nullptr)
        {
            error_out = "what-if: column " + col_name
                        + " missing from the schema of " + cand.table;
            return false;
        }
        if (!ci->domain_known())
        {
            error_out = "what-if: " + cand.table + "." + col_name
                        + " has no declared domain; the hypothetical index "
                          "grid must anchor on public bounds";
            return false;
        }

        // Public physical parameters: same derivation as emit_idx1.
        const int64_t n_blocks =
            idx1_block_count(ts.row_count, params.rows_per_bin);
        const int64_t bin_width =
            derive_bin_width(ci->domain_min, ci->domain_max, n_blocks);

        std::vector<std::vector<int64_t>> base_columns = {*values};

        if (cand.is_flat())
        {
            // SPECIAL's flat index on the IDX1 grid (the emitted entry carries
            // this bin width), priced in expectation mode.
            SpecialIndexBuilderInput in;
            in.base_columns = &base_columns;
            in.indexed_column = 0;
            in.domain_min = ci->domain_min;
            in.domain_max = ci->domain_max;
            in.bin_width = bin_width;
            in.epsilon = params.eps_idx;
            in.delta = params.delta_total;
            in.deterministic_expectation = true;
            SpecialIndexBuilderOutput built;
            if (!build_special_index(in, col_name, built, error_out))
            {
                return false;
            }
            out.kind = IndexKind::kSpecialIndex;
            out.base_column = col_name;
            out.descriptor = std::move(built.descriptor);
            return true;
        }

        DpRangeTreeBuilderInput in;
        in.base_columns = &base_columns;
        in.indexed_column = 0;
        // Anchor the bin grid on the DECLARED public domain, matching the
        // real mkindex build. A data-dependent anchor (observed min) lets one
        // extremal row re-bin every other row, breaking the |delta w| <= 1
        // window-sensitivity invariant the selection noise scale relies on.
        // Rows outside the declared domain fail the builder's validation.
        in.domain_min = ci->domain_min;
        in.domain_max = ci->domain_max;
        in.bin_width = bin_width;
        in.epsilon = params.eps_idx;
        in.delta = params.delta_total;
        in.deterministic_expectation = true;

        DpRangeTreeBuilderOutput built;
        if (!build_dp_range_tree(in, col_name, built, error_out))
        {
            return false;
        }
        out.kind = IndexKind::kDpRangeTree;
        out.base_column = col_name;
        out.descriptor = std::move(built.descriptor);
        return true;
    }

    // IDX2 (hilbert) / IDX3 (lex_composite): all attributes are ordered
    // (candidate generation excludes categorical columns); shared grid-bit
    // derivation, only the linearization differs. For IDX3 the candidate's
    // attribute order is preserved verbatim -- attrs[0] is the semantic lead
    // (a join key, or a small-domain filter attribute for filter-lex
    // variants).
    const int64_t bits =
        idx2_effective_bits(cand.attrs, ts, params, cand.type);
    if (bits < 1)
    {
        error_out = "what-if: multi-dim index on " + cand.table
                    + " fits no builder cap (candidate generation should have "
                      "dropped it)";
        return false;
    }

    HilbertBuilderInput in;
    in.linearization = cand.is_idx6() ? HilbertLinearization::kLex
                                      : HilbertLinearization::kHilbert;
    in.epsilon = params.eps_idx;
    in.delta = params.delta_total;
    in.deterministic_expectation = true;

    for (const auto& col_name : cand.attrs)
    {
        const std::vector<int64_t>* values = column_of(col_name);
        const ColumnInfo* ci = ts.find(col_name);
        if (values == nullptr || ci == nullptr)
        {
            error_out = "what-if: no plaintext for " + cand.table + "."
                        + col_name;
            return false;
        }
        if (!ci->domain_known())
        {
            error_out = "what-if: " + cand.table + "." + col_name
                        + " has no declared domain; the hypothetical index "
                          "grid must anchor on public bounds";
            return false;
        }
        in.ordered_values.push_back(*values);
        // Declared public domain as the per-dimension grid anchor; see the
        // IDX1 path for why an observed anchor is unsound.
        in.ordered_domain_min.push_back(ci->domain_min);
        in.ordered_domain_max.push_back(ci->domain_max);
        in.ordered_bin_widths.push_back(
            hilbert_ordered_bin_width(ci->domain_min, ci->domain_max, bits));
    }

    HilbertBuilderOutput built;
    if (!build_hilbert(in, cand.attrs, built, error_out))
    {
        return false;
    }
    out.kind = cand.is_idx6() ? IndexKind::kLexComposite : IndexKind::kHilbert;
    out.descriptor = std::move(built.descriptor);
    return true;
}

PlanCostModel cost_model_of(const AdvisorParams& params)
{
    PlanCostModel model;
    model.c_pair = params.c_pair;
    model.c_row = params.c_row;
    model.c_q = params.c_q;
    model.c_compact = params.c_compact;
    return model;
}

double price_plan(const LoweredPlan& plan,
                  const Catalog& catalog,
                  const AdvisorParams& params)
{
    // Diagnostic pricing trace (PRIVDEX_WHATIF_TRACE): one line per costed
    // step; output names carry the operator context. Never set in production.
    // Only this advisor entry traces: the planner prices every member of a
    // plan family with the same pricer, and tracing those would mix the
    // branches into one trace.
    const bool trace = std::getenv("PRIVDEX_WHATIF_TRACE") != nullptr;
    return price_lowered_plan(plan, catalog, cost_model_of(params), trace);
}

} // namespace privdex::advisor
