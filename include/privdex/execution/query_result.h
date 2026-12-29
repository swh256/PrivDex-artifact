#pragma once

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace privdex
{

/// A single cell in a result row. Integers remain int64_t; decoded string
/// columns (e.g. dictionary-encoded GROUP BY keys) become std::string.
using ResultCell = std::variant<int64_t, std::string>;

/// Generic query result returned by the SQL execution path.
///
/// On success the gateway returns a relation-shaped result:
///   - `columns`: result schema
///   - `rows`: plaintext row data reconstructed on the gateway
///
/// On failure `ok` is false and `error` / `error_code` are populated.
struct QueryResult
{
    struct Column
    {
        std::string name;
        std::string type;
    };

    bool ok = false;
    std::vector<Column> columns;
    std::vector<std::vector<ResultCell>> rows;
    std::string error;
    std::string error_code;  // e.g. "UNSUPPORTED_QUERY", "EXEC_ERROR"
};

} // namespace privdex
