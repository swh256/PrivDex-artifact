#pragma once

#include <string>

#include "privdex/advisor/advisor_params.h"
#include "privdex/advisor/advisor_types.h"
#include "privdex/advisor/schema_view.h"
#include "privdex/advisor/whatif.h"
#include "privdex/catalog/catalog.h"
#include "privdex/planner/physical_plan.h"
#include "privdex/planner/plan_price.h"

namespace privdex::advisor
{

/// Hypothetical-catalog support for the planner-aligned what-if: the advisor
/// registers metadata-only table entries plus deterministic-expectation index
/// descriptors into the catalog and runs the REAL build_ir/lower_ir pipeline,
/// so every cost estimate reflects the plan the engine would actually run --
/// including the probe geometry and the index cost gate.

/// Catalog metadata (no shares) for one base table, mirroring what
/// load_snapshot_metadata would register for the production snapshot:
/// bit widths by declared type, dict-first-seen encoding for strings, PK
/// flags, and the public domain.
[[nodiscard]] TableEntry make_hypothetical_table(const TableSchema& ts);

/// Deterministic-expectation auxiliary for one candidate: runs the real index
/// builder (dp_range_tree for IDX1, hilbert for IDX2 and IDX3, special_index
/// for the SPECIAL index) over the owner plaintext with every noise draw
/// replaced by its expectation, and wraps the resulting descriptor in an
/// AuxEntry whose column list carries the full base-table payload -- exactly the
/// coverage privdex_mkindex materializes, so lowering's payload-coverage rule
/// behaves as in production. The physical parameters (bin widths, grid bits)
/// come from the same public derivation as emit_config.
[[nodiscard]] bool make_hypothetical_aux(const Candidate& cand,
                                         const TableSchema& ts,
                                         const DataStats::Table& data,
                                         const AdvisorParams& params,
                                         AuxEntry& out,
                                         std::string& error_out);

/// The advisor cost model (c_pair, c_row, c_q, c_compact) as the planner's
/// PlanCostModel.
[[nodiscard]] PlanCostModel cost_model_of(const AdvisorParams& params);

/// Price a lowered plan with the advisor's cost model: a thin wrapper over the
/// planner's price_lowered_plan (planner/plan_price.h), the same pricer the
/// planner uses to choose among the members of a plan family, so the what-if
/// cost of a query is a minimum of these prices. Row-wise secure steps cost
/// c_row per input row, sort-class operators c_q * n * log2(n), rank-route
/// compaction c_compact per row, the base-route pairing join c_pair per pair;
/// local share movement is free. `catalog` resolves scan row counts.
/// PRIVDEX_WHATIF_TRACE prints one line per charged step.
[[nodiscard]] double price_plan(const LoweredPlan& plan,
                                const Catalog& catalog,
                                const AdvisorParams& params);

} // namespace privdex::advisor
