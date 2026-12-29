#pragma once

#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>

#include "privdex/planner/execution_route.h"

namespace privdex
{

/// Programmatic planner defaults.
///
/// Header-only by construction so callers — service code, tests,
/// benchmark drivers — can stack-allocate one without growing a
/// link-time dependency on the planner library.
struct PlannerConfig
{
    /// Physical operator route. `kOrq` lowers supported shapes to ORQ-style
    /// oblivious operators and rejects unsupported shapes explicitly; it is the
    /// default, and privdex_advisor prices every design on it. `kBase` is a
    /// generic route that can emit the n x m pairwise join; it is selected only
    /// explicitly, by flag, environment variable or per-query hint.
    ExecutionRoute default_execution_route = ExecutionRoute::kOrq;
};

/// Resolve the physical execution route using:
///
///   1. SQL hint (`privdex:route=...`)
///   2. `PRIVDEX_EXECUTION_ROUTE` env-var ("base" | "orq")
///   3. `config.default_execution_route`
[[nodiscard]] inline ExecutionRoute resolve_execution_route(
    std::optional<ExecutionRoute> sql_hint,
    const PlannerConfig& config)
{
    if (sql_hint)
    {
        return *sql_hint;
    }
    if (const char* env = std::getenv("PRIVDEX_EXECUTION_ROUTE");
        env && env[0] != '\0')
    {
        const std::string value(env);
        if (value == "base") return ExecutionRoute::kBase;
        if (value == "orq") return ExecutionRoute::kOrq;
        std::cerr << "[planner] PRIVDEX_EXECUTION_ROUTE='" << value
                  << "' is not 'base' or 'orq'; using default '"
                  << execution_route_name(config.default_execution_route)
                  << "'\n";
    }
    return config.default_execution_route;
}

} // namespace privdex
