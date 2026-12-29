#pragma once

#include <memory>
#include <string>
#include <vector>

#include "privdex/frontend/bound_query.h"

namespace privdex
{

/// SQL frontend backed by an embedded DuckDB instance.
/// Used for parsing and binding SQL queries against the catalog schema.
class SqlFrontend
{
public:
    static SqlFrontend& instance();

    /// Register a table schema so DuckDB's binder can resolve column references.
    void register_table(const std::string& table_name,
                        const std::vector<std::pair<std::string, std::string>>& columns,
                        const std::string& role = "");

    /// Parse and bind a SQL string against registered table schemas.
    /// Produces a structured BoundQuery that downstream planning can consume
    /// without inspecting raw SQL text. Validates table/column existence and
    /// rejects unsupported SQL shapes with a categorized error.
    [[nodiscard]] BoundQuery bind(const std::string& sql);

    SqlFrontend(const SqlFrontend&) = delete;
    SqlFrontend& operator=(const SqlFrontend&) = delete;

private:
    SqlFrontend();
    ~SqlFrontend();

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace privdex
