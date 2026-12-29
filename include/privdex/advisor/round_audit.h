#pragma once

#include <string>
#include <vector>

#include "privdex/advisor/advisor_types.h"
#include "privdex/advisor/whatif.h"
#include "privdex/snapshot/index_advisor_config.h"

namespace privdex::advisor
{

/// Audit of the per-round sensitivity bounds of a finished selection run
/// (owner-side diagnostic): map an advisor.json written by a selection run back
/// to that run's candidates in file order (= round order: run_private_selection
/// appends each round's winner, emit_config keeps the order). dp_range_tree ->
/// IDX1 {column}, hilbert -> IDX2 {ordered_columns}, lex_composite -> IDX3
/// {ordered_columns}, special_index -> flat {column}.
/// Matching is (table, type, attrs) equality, the candidate identity. Returns
/// false with an error naming indexes[i] on an entry equal to no candidate, or
/// a second entry on one table.
[[nodiscard]] bool selection_order_from_config(const IndexAdvisorConfig& config,
                                               const std::vector<Candidate>& candidates,
                                               std::vector<const Candidate*>& order_out,
                                               std::string& error_out);

/// Rounds of a realized selection: round r has prefix order[0..r-2] and pool =
/// every candidate whose table is not in the prefix, in candidate order
/// (run_private_selection's feasible set). result[i].round = i + 1.
[[nodiscard]] std::vector<RoundDeltaInput> realized_rounds(
    const std::vector<Candidate>& candidates, const std::vector<const Candidate*>& order);

} // namespace privdex::advisor
