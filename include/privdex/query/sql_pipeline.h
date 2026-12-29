#pragma once

#include <string>

#include "privdex/catalog/catalog.h"
#include "privdex/execution/query_result.h"
#include "privdex/planner/physical_plan.h"
#include "privdex/planner/planner_config.h"
#include "privdex/snapshot/manifest.h"

namespace privdex
{

/// Execute a lowered physical plan once the SQL has been parsed, planned,
/// and lowered. Service-layer callers pass their own execution strategy,
/// such as the gateway/server synchronized runtime.
using LoweredPlanRunner = QueryResult (*)(const LoweredPlan& plan);

/// Register snapshot table schemas with the SQL frontend so future bind()
/// calls can resolve tables and columns.
void register_snapshot_tables_with_frontend(const SnapshotManifest& manifest);

/// Full SQL query pipeline:
///   SQL text -> bind -> secure IR -> lowered physical plan -> execution
///
/// Planning failures are returned as a populated QueryResult with
/// `ok == false`. Successful planning delegates execution to `run_plan`.
///
/// `config` carries planner-wide defaults, including the physical execution
/// route (base vs orq), resolved per call as hint > `PRIVDEX_EXECUTION_ROUTE`
/// > `config.default_execution_route`.
[[nodiscard]] QueryResult run_sql_query(const std::string& sql,
                                        const Catalog* catalog,
                                        LoweredPlanRunner run_plan,
                                        const PlannerConfig& config = {});

} // namespace privdex
