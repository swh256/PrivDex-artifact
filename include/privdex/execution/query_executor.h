#pragma once

#include "privdex/execution/query_result.h"
#include "privdex/planner/physical_plan.h"

namespace privdex
{

/// Execute a lowered physical plan collectively across the MPI ranks.
/// The caller is responsible for any surrounding gateway/server protocol.
[[nodiscard]] QueryResult execute_lowered_plan(const LoweredPlan& plan);

} // namespace privdex
