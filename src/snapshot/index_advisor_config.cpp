#include "privdex/snapshot/index_advisor_config.h"

#include <fstream>
#include <string>

#include <nlohmann/json.hpp>

namespace privdex
{

namespace
{

using json = nlohmann::json;

bool require_string(const json& j,
                    const char* field,
                    const std::string& ctx,
                    std::string& out,
                    std::string& err)
{
    if (!j.contains(field) || !j[field].is_string())
    {
        err = ctx + ": missing or non-string field '" + field + "'";
        return false;
    }
    out = j[field].get<std::string>();
    if (out.empty())
    {
        err = ctx + ": empty value for field '" + field + "'";
        return false;
    }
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
        err = ctx + ": missing or non-integer field '" + field + "'";
        return false;
    }
    out = j[field].get<int64_t>();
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
        err = ctx + ": missing or non-number field '" + field + "'";
        return false;
    }
    out = j[field].get<double>();
    return true;
}

bool require_int_array(const json& j,
                       const char* field,
                       const std::string& ctx,
                       std::vector<int64_t>& out,
                       std::string& err)
{
    if (!j.contains(field) || !j[field].is_array())
    {
        err = ctx + ": missing or non-array field '" + field + "'";
        return false;
    }
    out.clear();
    out.reserve(j[field].size());
    for (size_t i = 0; i < j[field].size(); ++i)
    {
        const auto& el = j[field][i];
        if (!el.is_number_integer())
        {
            err = ctx + "." + field + "[" + std::to_string(i)
                  + "]: must be an integer";
            return false;
        }
        out.push_back(el.get<int64_t>());
    }
    return true;
}

bool require_string_array(const json& j,
                          const char* field,
                          const std::string& ctx,
                          std::vector<std::string>& out,
                          std::string& err)
{
    if (!j.contains(field) || !j[field].is_array() || j[field].empty())
    {
        err = ctx + ": missing or empty array field '" + field + "'";
        return false;
    }
    out.clear();
    out.reserve(j[field].size());
    for (size_t i = 0; i < j[field].size(); ++i)
    {
        const auto& el = j[field][i];
        if (!el.is_string() || el.get<std::string>().empty())
        {
            err = ctx + "." + field + "[" + std::to_string(i)
                  + "]: must be a non-empty string";
            return false;
        }
        out.push_back(el.get<std::string>());
    }
    return true;
}

bool check_privacy_params(double epsilon,
                          double delta,
                          const std::string& ctx,
                          std::string& err)
{
    if (!(epsilon > 0.0))
    {
        err = ctx + ": epsilon must be > 0";
        return false;
    }
    if (!(delta > 0.0 && delta < 1.0))
    {
        err = ctx + ": delta must be in (0, 1)";
        return false;
    }
    return true;
}

bool parse_one_entry(const json& ej,
                     const std::string& ctx,
                     IndexAdvisorEntry& out,
                     std::string& err)
{
    std::string kind_str;
    if (!require_string(ej, "kind", ctx, kind_str, err)) return false;
    if (!index_kind_from_string(kind_str, out.kind, err))
    {
        err = ctx + ": " + err;
        return false;
    }

    if (!require_string(ej, "table", ctx, out.table, err)) return false;

    if (out.kind == IndexKind::kHilbert
        || out.kind == IndexKind::kLexComposite)
    {
        if (!require_string_array(ej, "ordered_columns", ctx,
                                  out.ordered_columns, err))
        {
            return false;
        }
        if (!require_int_array(ej, "ordered_bin_widths", ctx,
                               out.ordered_bin_widths, err))
        {
            return false;
        }
        const size_t d = out.ordered_columns.size();
        if (out.kind == IndexKind::kLexComposite && d < 2)
        {
            err = ctx + ": lex_composite requires at least 2 ordered_columns"
                  " (ordered_columns[0] is the leading join key; a"
                  " single-column index should be a dp_range_tree)";
            return false;
        }
        if (out.ordered_bin_widths.size() != d)
        {
            err = ctx + ": ordered_bin_widths length "
                  + std::to_string(out.ordered_bin_widths.size())
                  + " does not match ordered_columns length "
                  + std::to_string(d);
            return false;
        }
        for (size_t i = 0; i < d; ++i)
        {
            if (out.ordered_bin_widths[i] <= 0)
            {
                err = ctx + ": ordered_bin_widths[" + std::to_string(i)
                      + "] must be > 0";
                return false;
            }
        }
    }
    else
    {
        if (!require_string(ej, "column", ctx, out.column, err)) return false;
        // special_index may specify rows_per_bin to derive bin_width at build
        // time from the true row count (the IDX1 rule), keeping its grid
        // identical to dp_range_tree's. dp_range_tree, and special_index
        // without rows_per_bin, require an explicit bin_width.
        if (out.kind == IndexKind::kSpecialIndex && ej.contains("rows_per_bin"))
        {
            if (!require_int(ej, "rows_per_bin", ctx, out.rows_per_bin, err))
            {
                return false;
            }
            if (out.rows_per_bin <= 0)
            {
                err = ctx + ": rows_per_bin must be > 0";
                return false;
            }
        }
        else
        {
            if (!require_int(ej, "bin_width", ctx, out.bin_width, err))
            {
                return false;
            }
            if (out.bin_width <= 0)
            {
                err = ctx + ": bin_width must be > 0";
                return false;
            }
        }
    }

    if (!require_double(ej, "epsilon", ctx, out.epsilon, err)) return false;
    if (!require_double(ej, "delta",   ctx, out.delta,   err)) return false;
    return check_privacy_params(out.epsilon, out.delta, ctx, err);
}

} // anonymous namespace

bool parse_index_advisor_config(const std::string& path,
                                IndexAdvisorConfig& config,
                                std::string& error_out)
{
    std::ifstream in(path);
    if (!in.is_open())
    {
        error_out = "failed to open advisor config: " + path;
        return false;
    }

    json j;
    try
    {
        j = json::parse(in);
    }
    catch (const json::parse_error& e)
    {
        error_out = "advisor config JSON parse error in " + path + ": "
                    + e.what();
        return false;
    }

    if (!j.contains("indexes"))
    {
        error_out = path + ": missing required 'indexes' array";
        return false;
    }
    if (!j["indexes"].is_array())
    {
        error_out = path + ": 'indexes' must be an array";
        return false;
    }
    config.entries.clear();
    config.entries.reserve(j["indexes"].size());
    for (size_t i = 0; i < j["indexes"].size(); ++i)
    {
        const std::string ctx = path + ": indexes[" + std::to_string(i) + "]";
        IndexAdvisorEntry entry;
        if (!parse_one_entry(j["indexes"][i], ctx, entry, error_out))
        {
            return false;
        }
        config.entries.push_back(std::move(entry));
    }
    return true;
}

} // namespace privdex
