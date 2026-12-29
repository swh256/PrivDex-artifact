#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "privdex/catalog/catalog.h"

namespace privdex
{

/// One entry from the index-advisor JSON config consumed by `privdex_mkindex`.
///
/// Each entry describes a single index to materialize, identified by `kind`.
/// Field availability depends on `kind`:
///
///   dp_range_tree / special_index (1-D):
///     - column      : indexed column name (non-empty)
///     - bin_width   : > 0
///     - epsilon     : > 0
///     - delta       : in (0, 1)
///
///   hilbert / lex_composite:
///     - ordered_columns     : ordered (numeric) columns (non-empty;
///                             lex_composite requires >= 2 and treats
///                             ordered_columns[0] as the leading column)
///     - ordered_bin_widths  : per-ordered-column widths,
///                             length == ordered_columns.size(); each > 0
///     - epsilon, delta as above
///
struct IndexAdvisorEntry
{
    IndexKind kind = IndexKind::kDpRangeTree;
    std::string table;

    /// 1-D kinds only.
    std::string column;
    int64_t bin_width = 0;

    /// special_index only, optional. When > 0 the builder derives bin_width
    /// from the true row count using the IDX1 rule (N = ceil(row_count /
    /// rows_per_bin) bins), so special_index and dp_range_tree share an
    /// identical grid; takes precedence over bin_width when set.
    int64_t rows_per_bin = 0;

    /// hilbert / lex_composite only. The ordered columns with per-column bin
    /// widths; for lex_composite, ordered_columns[0] is the leading column.
    std::vector<std::string> ordered_columns;
    std::vector<int64_t> ordered_bin_widths;

    double epsilon = 0.0;
    double delta = 0.0;
};

struct IndexAdvisorConfig
{
    std::vector<IndexAdvisorEntry> entries;
};

/// Strict parser for the advisor JSON config. Diagnostics are keyed by entry
/// index ("path: indexes[N]") so a misconfigured advisor isn't silently
/// accepted. An empty `indexes` array is valid and yields zero entries.
[[nodiscard]] bool parse_index_advisor_config(const std::string& path,
                                              IndexAdvisorConfig& config,
                                              std::string& error_out);

} // namespace privdex
