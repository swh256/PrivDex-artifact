#pragma once

#include <optional>
#include <string>

namespace privdex
{

/// Physical execution route selected after SQL binding and logical IR building.
/// The logical planner can remain shared; lowering decides which operator family
/// the route may emit.
enum class ExecutionRoute
{
    kBase,
    kOrq,
};

[[nodiscard]] inline const char* execution_route_name(ExecutionRoute route)
{
    switch (route)
    {
    case ExecutionRoute::kBase: return "base";
    case ExecutionRoute::kOrq:  return "orq";
    }
    return "unknown";
}

/// Best-effort parse of a `/*+ privdex:route=<value> */` hint. Recognized values
/// are `base` and `orq`.
[[nodiscard]] std::optional<ExecutionRoute> parse_execution_route_hint(
    const std::string& sql);

} // namespace privdex
