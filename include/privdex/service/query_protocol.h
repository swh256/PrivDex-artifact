#pragma once

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

#include "privdex/execution/query_result.h"
#include "privdex/planner/physical_plan.h"

namespace privdex
{

/// Run a lowered plan on the gateway rank after synchronizing the server ranks.
[[nodiscard]] QueryResult run_lowered_plan_gateway(const LoweredPlan& plan);

/// Decode and execute a server-side lowered-plan payload received from
/// the gateway rank.
void run_lowered_plan_server(const nlohmann::json& plan_msg);

/// Serialize a lowered plan as the JSON payload sent from the gateway to
/// the server ranks.
[[nodiscard]] nlohmann::json encode_lowered_plan_for_servers(
    const LoweredPlan& plan);

/// Render a QueryResult as the JSON envelope returned to the CLI.
[[nodiscard]] std::string encode_query_result_envelope(
    const QueryResult& result,
    int64_t elapsed_ms);

} // namespace privdex
