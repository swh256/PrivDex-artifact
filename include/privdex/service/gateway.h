#pragma once

#include <string>

#include "privdex/planner/planner_config.h"

namespace privdex
{

/// Gateway logic running on the client/gateway rank (rank 2).
/// Receives SQL from the external CLI, delegates query execution to the
/// query pipeline, broadcasts runtime commands to the compute server ranks,
/// and returns encoded results.
class Gateway
{
public:
    static Gateway& instance();

    /// Process a single SQL command received from the external CLI.
    /// Returns the response string to send back to the CLI.
    [[nodiscard]] std::string execute(const std::string& sql);

    /// Load a pre-built snapshot bundle into the local catalog as schema-only
    /// metadata (no secret shares) and register tables with the SQL frontend.
    ///
    /// Expects server ranks to have been started with the same --snapshot
    /// flag so they load their own shares from the same bundle directly from
    /// disk; the gateway does not push shares in this mode.
    [[nodiscard]] bool load_snapshot(const std::string& snapshot_root,
                                     std::string& error_out);

    /// Override the planner-wide config used for every subsequent
    /// `execute(sql)` call. Daemon entry points read their flags once at startup
    /// and forward them here.
    void set_planner_config(const PlannerConfig& config);

    /// Read-only accessor to the active planner config — used by tests
    /// that exercise the daemon-level configuration path.
    [[nodiscard]] const PlannerConfig& planner_config() const;

    /// Notify both server ranks with a JSON command and wait for acknowledgment.
    static void notify_servers_sync(const std::string& json_msg);

    Gateway(const Gateway&) = delete;
    Gateway& operator=(const Gateway&) = delete;

private:
    Gateway() = default;

    PlannerConfig planner_config_{};
};

} // namespace privdex
