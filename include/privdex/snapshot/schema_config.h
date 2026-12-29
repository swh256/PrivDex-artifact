#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace privdex
{

/// Parsed owner schema configuration for base snapshot generation.
struct SchemaConfig
{
    struct ColumnDef
    {
        std::string name;
        std::string type;       // "int32", "string", etc.
        bool is_primary_key = false;
        /// Optional publicly declared value domain. Consumers whose outputs
        /// must be a function of public inputs only (the index advisor's
        /// physical-parameter derivation) use this instead of the observed
        /// min/max. domain_min > domain_max (the default) means "not declared".
        int64_t domain_min = 0;
        int64_t domain_max = -1;

        /// Optional publicly declared vocabulary for a string column (the
        /// categorical analogue of domain_min/max: a public prior, same
        /// disclosure class as column names). When present, the column is
        /// dictionary-encoded against the LEXICALLY SORTED vocabulary
        /// (surrogate = rank + 1, 0 = empty sentinel) instead of first-seen
        /// order, making the surrogates data-independent and the column
        /// indexable as an ordered dimension (equality -> point window). A
        /// data value outside the vocabulary is a hard error, mirroring the
        /// declared-domain convention.
        std::vector<std::string> vocabulary;

        [[nodiscard]] bool has_declared_domain() const
        {
            return domain_min <= domain_max;
        }

        [[nodiscard]] bool has_declared_vocabulary() const
        {
            return !vocabulary.empty();
        }
    };

    struct TableDef
    {
        std::string name;
        std::string role;       // optional workload role, e.g. "fact"/"dimension"
        std::string path;       // data file, relative to the data root
        std::vector<ColumnDef> columns;
    };

    std::string benchmark;
    std::string delimiter = "|";
    bool has_header = true;
    std::vector<TableDef> tables;
};

/// Parse a schema.json file into a SchemaConfig.
/// Returns false on error, with a message in error_out.
[[nodiscard]] bool parse_schema_config(const std::string& path,
                                       SchemaConfig& config,
                                       std::string& error_out);

} // namespace privdex
