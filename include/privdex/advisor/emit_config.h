#pragma once

#include <string>
#include <vector>

#include "privdex/advisor/advisor_params.h"
#include "privdex/advisor/advisor_types.h"
#include "privdex/advisor/schema_view.h"
#include "privdex/snapshot/index_advisor_config.h"

namespace privdex::advisor
{

/// Materialize the selected candidates into an IndexAdvisorConfig. Each
/// candidate becomes one IndexAdvisorEntry with epsilon = eps_idx,
/// delta = delta_total, and physical params derived from the public schema:
///   IDX1 -> dp_range_tree { column, bin_width }
///   IDX2 -> hilbert       { ordered_columns, ordered_bin_widths }
///   IDX3 -> lex_composite { ordered_columns, ordered_bin_widths }
///   flat -> special_index { column, bin_width }
///
/// Returns false with a diagnostic in `error_out` if a candidate references a
/// table/column missing from `schema` (a programming error upstream).
[[nodiscard]] bool emit_config(const std::vector<Candidate>& selected,
                               const SchemaView& schema,
                               const AdvisorParams& params,
                               IndexAdvisorConfig& out,
                               std::string& error_out);

/// Recover the candidate list an advisor.json was emitted from: the inverse of
/// emit_config, mapping each entry's kind back to its index family
///   dp_range_tree -> IDX1 { column }
///   hilbert       -> IDX2 { ordered_columns }
///   lex_composite -> IDX3 { ordered_columns, [0] = leading column }
///
/// Only (table, type, attrs) is recovered, because that is all a Design needs:
/// the what-if pricer re-derives the physical geometry (bin widths, grid
/// resolution) from the public schema and params exactly as emit_config did on
/// the way out, so the widths in the file are redundant on the way back in.
/// This is what makes an external design comparable to a selected one -- both
/// are priced on identical geometry, and only the column choice differs.
///
/// Hard errors: an unknown table or column, a non-indexable
/// (categorical, no declared vocabulary) column, two indexes on one table (a
/// design holds one slot per table), or a special_index entry.
[[nodiscard]] bool candidates_from_config(const IndexAdvisorConfig& config,
                                          const SchemaView& schema,
                                          std::vector<Candidate>& out,
                                          std::string& error_out);

/// Serialize an IndexAdvisorConfig to the advisor.json wire format consumed by
/// privdex_mkindex (the inverse of parse_index_advisor_config).
[[nodiscard]] std::string serialize_config(const IndexAdvisorConfig& config);

/// Write `serialize_config(config)` to `path`. Returns false on I/O error.
[[nodiscard]] bool write_config(const IndexAdvisorConfig& config,
                                const std::string& path,
                                std::string& error_out);

} // namespace privdex::advisor
