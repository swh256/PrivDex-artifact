#include "privdex/advisor/emit_config.h"

#include <fstream>
#include <set>
#include <string>

#include <nlohmann/json.hpp>

#include "privdex/advisor/candidate_gen.h"
#include "privdex/advisor/cost_model.h"

namespace privdex::advisor
{

namespace
{

using json = nlohmann::json;

/// Build a dp_range_tree (IDX1) or special_index (flat) entry for a
/// single-attribute candidate.
bool emit_idx1(const Candidate& cand,
               const TableSchema& table,
               const AdvisorParams& params,
               IndexAdvisorEntry& entry,
               std::string& err)
{
    const ColumnInfo* col = table.find(cand.attrs.front());
    if (col == nullptr)
    {
        err = "emit: IDX1 on " + cand.table + " references unknown column '"
              + cand.attrs.front() + "'";
        return false;
    }

    const int64_t n = idx1_block_count(table.row_count, params.rows_per_bin);

    // A flat (SPECIAL) index uses the same grid; writing the bin width (not
    // rows_per_bin) keeps the what-if grid and the mkindex grid one derivation.
    entry.kind = cand.is_flat() ? IndexKind::kSpecialIndex : IndexKind::kDpRangeTree;
    entry.table = cand.table;
    entry.column = col->name;
    entry.bin_width = derive_bin_width(col->domain_min, col->domain_max, n);
    entry.epsilon = params.eps_idx;
    entry.delta = params.delta_total;
    return true;
}

/// Build a hilbert (IDX2) or lex_composite (IDX3) entry. All attributes are
/// ordered (candidate generation excludes categorical columns up front); the
/// grid resolution comes from the shared public rule (idx2_effective_bits) so
/// the emitted physical parameters always fit the builder cap that candidate
/// generation already checked. The candidate's attribute order is written
/// verbatim -- for IDX3 attrs[0] is the leading column and the order is
/// semantic.
bool emit_multidim(const Candidate& cand,
                   const TableSchema& table,
                   const AdvisorParams& params,
                   IndexAdvisorEntry& entry,
                   std::string& err)
{
    const char* tag = cand.is_idx6() ? "IDX3" : "IDX2";
    for (const auto& attr : cand.attrs)
    {
        if (table.find(attr) == nullptr)
        {
            err = std::string("emit: ") + tag + " on " + cand.table
                  + " references unknown column '" + attr + "'";
            return false;
        }
    }
    const int64_t bits =
        idx2_effective_bits(cand.attrs, table, params, cand.type);
    if (bits < 1)
    {
        err = std::string("emit: ") + tag + " on " + cand.table
              + " fits no builder cap at any grid resolution; "
                "candidate generation should have dropped it";
        return false;
    }

    entry.kind = cand.is_idx6() ? IndexKind::kLexComposite
                                : IndexKind::kHilbert;
    entry.table = cand.table;
    entry.ordered_columns.clear();
    entry.ordered_bin_widths.clear();
    for (const auto& attr : cand.attrs)
    {
        const ColumnInfo* col = table.find(attr);
        entry.ordered_columns.push_back(attr);
        entry.ordered_bin_widths.push_back(
            hilbert_ordered_bin_width(col->domain_min, col->domain_max, bits));
    }
    entry.epsilon = params.eps_idx;
    entry.delta = params.delta_total;
    return true;
}

void write_entry(json& ej, const IndexAdvisorEntry& e)
{
    ej["kind"] = index_kind_to_string(e.kind);
    ej["table"] = e.table;
    if (e.kind == IndexKind::kHilbert || e.kind == IndexKind::kLexComposite)
    {
        ej["ordered_columns"] = e.ordered_columns;
        ej["ordered_bin_widths"] = e.ordered_bin_widths;
    }
    else
    {
        ej["column"] = e.column;
        ej["bin_width"] = e.bin_width;
    }
    ej["epsilon"] = e.epsilon;
    ej["delta"] = e.delta;
}

} // namespace

bool emit_config(const std::vector<Candidate>& selected,
                 const SchemaView& schema,
                 const AdvisorParams& params,
                 IndexAdvisorConfig& out,
                 std::string& error_out)
{
    out.entries.clear();
    out.entries.reserve(selected.size());
    for (const Candidate& cand : selected)
    {
        const TableSchema* table = schema.find(cand.table);
        if (table == nullptr)
        {
            error_out = "emit: candidate references unknown table '" + cand.table + "'";
            return false;
        }
        if (cand.attrs.empty())
        {
            error_out = "emit: candidate on '" + cand.table + "' has no attributes";
            return false;
        }

        IndexAdvisorEntry entry;
        const bool ok = cand.is_idx1() || cand.is_flat()
            ? emit_idx1(cand, *table, params, entry, error_out)
            : emit_multidim(cand, *table, params, entry, error_out);
        if (!ok) return false;
        out.entries.push_back(std::move(entry));
    }
    return true;
}

bool candidates_from_config(const IndexAdvisorConfig& config,
                            const SchemaView& schema,
                            std::vector<Candidate>& out,
                            std::string& error_out)
{
    out.clear();
    out.reserve(config.entries.size());
    std::set<std::string> tables_seen;

    for (size_t i = 0; i < config.entries.size(); ++i)
    {
        const IndexAdvisorEntry& e = config.entries[i];
        // Keyed like parse_index_advisor_config's diagnostics so a bad entry is
        // locatable in the file.
        const std::string where = "indexes[" + std::to_string(i) + "]";

        Candidate cand;
        cand.table = e.table;
        switch (e.kind)
        {
        case IndexKind::kDpRangeTree:
            cand.type = IndexType::kIdx1;
            cand.attrs = {e.column};
            break;
        case IndexKind::kHilbert:
            cand.type = IndexType::kIdx2;
            cand.attrs = e.ordered_columns;
            break;
        case IndexKind::kLexComposite:
            cand.type = IndexType::kIdx6;
            cand.attrs = e.ordered_columns;
            break;
        case IndexKind::kSpecialIndex:
            error_out = where + ": kind '" + index_kind_to_string(e.kind)
                        + "' is not accepted here; express the design with "
                          "dp_range_tree, hilbert or lex_composite";
            return false;
        }

        const TableSchema* table = schema.find(cand.table);
        if (table == nullptr)
        {
            error_out = where + ": unknown table '" + cand.table + "'";
            return false;
        }
        if (cand.attrs.empty())
        {
            error_out = where + ": index on table '" + cand.table
                        + "' names no columns";
            return false;
        }
        for (const std::string& attr : cand.attrs)
        {
            const ColumnInfo* col = table->find(attr);
            if (col == nullptr)
            {
                error_out = where + ": table '" + cand.table
                            + "' has no column '" + attr + "'";
                return false;
            }
            if (!col->indexable())
            {
                error_out = where + ": column '" + cand.table + "." + attr
                            + "' is categorical with no declared vocabulary, so "
                              "no index can be built on it; declare a vocabulary "
                              "in the schema or drop the column from the design";
                return false;
            }
        }
        if (!tables_seen.insert(cand.table).second)
        {
            error_out = where + ": a second index on table '" + cand.table
                        + "'; a design holds at most one index per table";
            return false;
        }

        out.push_back(std::move(cand));
    }
    return true;
}

std::string serialize_config(const IndexAdvisorConfig& config)
{
    json j;
    j["indexes"] = json::array();
    for (const IndexAdvisorEntry& e : config.entries)
    {
        json ej;
        write_entry(ej, e);
        j["indexes"].push_back(std::move(ej));
    }
    return j.dump(2);
}

bool write_config(const IndexAdvisorConfig& config,
                  const std::string& path,
                  std::string& error_out)
{
    std::ofstream out(path);
    if (!out)
    {
        error_out = "emit: cannot open output file '" + path + "'";
        return false;
    }
    out << serialize_config(config) << '\n';
    if (!out)
    {
        error_out = "emit: write failed for '" + path + "'";
        return false;
    }
    return true;
}

} // namespace privdex::advisor
