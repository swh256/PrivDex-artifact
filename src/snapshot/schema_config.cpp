#include "privdex/snapshot/schema_config.h"

#include <algorithm>
#include <fstream>

#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace privdex
{

bool parse_schema_config(const std::string& path,
                         SchemaConfig& config,
                         std::string& error_out)
{
    std::ifstream in(path);
    if (!in.is_open())
    {
        error_out = "failed to open schema config: " + path;
        return false;
    }

    json j;
    try
    {
        j = json::parse(in);
    }
    catch (const json::parse_error& e)
    {
        error_out = "JSON parse error in " + path + ": " + e.what();
        return false;
    }

    config.benchmark = j.value("benchmark", "");
    config.delimiter = j.value("delimiter", "|");
    config.has_header = j.value("has_header", true);

    if (!j.contains("tables") || !j["tables"].is_array())
    {
        error_out = "schema config missing 'tables' array";
        return false;
    }

    for (const auto& tj : j["tables"])
    {
        SchemaConfig::TableDef tdef;
        tdef.name = tj.value("name", "");
        tdef.role = tj.value("role", "");
        tdef.path = tj.value("path", "");

        if (tdef.name.empty())
        {
            error_out = "table entry missing 'name' field";
            return false;
        }
        if (tdef.path.empty())
        {
            error_out = "table '" + tdef.name + "' missing 'path' field";
            return false;
        }

        if (tj.contains("columns") && tj["columns"].is_array())
        {
            for (const auto& cj : tj["columns"])
            {
                SchemaConfig::ColumnDef cdef;
                cdef.name = cj.value("name", "");
                cdef.type = cj.value("type", "int32");
                cdef.is_primary_key = cj.value("is_primary_key", false);
                const bool has_min = cj.contains("domain_min");
                const bool has_max = cj.contains("domain_max");
                if (has_min != has_max)
                {
                    error_out = "column '" + cdef.name + "' in table '"
                                + tdef.name
                                + "': domain_min and domain_max must be "
                                  "declared together";
                    return false;
                }
                if (has_min && cdef.type == "string")
                {
                    // A string column takes its domain from its declared
                    // vocabulary, so it must not declare a numeric one.
                    error_out = "column '" + cdef.name + "' in table '"
                                + tdef.name
                                + "': a string column cannot declare "
                                  "domain_min/domain_max; declare its "
                                  "'vocabulary' instead";
                    return false;
                }
                if (has_min)
                {
                    if (!cj["domain_min"].is_number_integer()
                        || !cj["domain_max"].is_number_integer())
                    {
                        error_out = "column '" + cdef.name + "' in table '"
                                    + tdef.name
                                    + "': domain_min/domain_max must be integers";
                        return false;
                    }
                    cdef.domain_min = cj["domain_min"].get<int64_t>();
                    cdef.domain_max = cj["domain_max"].get<int64_t>();
                    if (cdef.domain_min > cdef.domain_max)
                    {
                        error_out = "column '" + cdef.name + "' in table '"
                                    + tdef.name
                                    + "': domain_min must be <= domain_max";
                        return false;
                    }
                }
                if (cj.contains("vocabulary"))
                {
                    if (cdef.type != "string")
                    {
                        error_out = "column '" + cdef.name + "' in table '"
                                    + tdef.name
                                    + "': 'vocabulary' is only valid on "
                                      "string columns";
                        return false;
                    }
                    if (!cj["vocabulary"].is_array())
                    {
                        error_out = "column '" + cdef.name + "' in table '"
                                    + tdef.name
                                    + "': 'vocabulary' must be an array of "
                                      "strings";
                        return false;
                    }
                    for (const auto& vj : cj["vocabulary"])
                    {
                        if (!vj.is_string() || vj.get<std::string>().empty())
                        {
                            error_out = "column '" + cdef.name + "' in table '"
                                        + tdef.name
                                        + "': vocabulary entries must be "
                                          "non-empty strings (the empty "
                                          "string is the implicit id-0 "
                                          "sentinel)";
                            return false;
                        }
                        cdef.vocabulary.push_back(vj.get<std::string>());
                    }
                    // Canonical surrogate order: lexical rank over the
                    // declared set, independent of declaration order.
                    std::sort(cdef.vocabulary.begin(), cdef.vocabulary.end());
                    if (std::adjacent_find(cdef.vocabulary.begin(),
                                           cdef.vocabulary.end())
                        != cdef.vocabulary.end())
                    {
                        error_out = "column '" + cdef.name + "' in table '"
                                    + tdef.name
                                    + "': vocabulary entries must be unique";
                        return false;
                    }
                }
                if (cdef.name.empty())
                {
                    error_out = "column entry missing 'name' in table '"
                                + tdef.name + "'";
                    return false;
                }
                tdef.columns.push_back(std::move(cdef));
            }
        }

        config.tables.push_back(std::move(tdef));
    }

    return true;
}

} // namespace privdex
