#include "privdex/service/gateway.h"

#include <iostream>
#include <string>

#include "privdex/catalog/catalog.h"
#include "privdex/mpc/backend.h"
#include "privdex/query/sql_pipeline.h"
#include "privdex/snapshot/manifest.h"
#include "privdex/snapshot/snapshot_io.h"
#include "privdex/service/query_protocol.h"

namespace privdex
{

Gateway& Gateway::instance()
{
    static Gateway g;
    return g;
}

std::string Gateway::execute(const std::string& sql)
{
    const int64_t start = mpc_backend::current_time_ms();
    QueryResult result;
    try
    {
        result = run_sql_query(sql, &Catalog::instance(),
                               run_lowered_plan_gateway,
                               planner_config_);
    }
    catch (const std::exception& e)
    {
        // Exceptions escaping the MPC execution phase abort the job inside
        // run_lowered_plan_gateway, so anything caught here was thrown either
        // before the servers were notified (bind/plan) or after they finished
        // the plan and re-entered their command loop (result decode/sort).
        // In both states the servers are idle, so answering the client with
        // an error envelope deadlocks nothing.
        result.ok = false;
        result.error = std::string("query failed: ") + e.what();
    }
    return encode_query_result_envelope(
        result, mpc_backend::current_time_ms() - start);
}

void Gateway::set_planner_config(const PlannerConfig& config)
{
    planner_config_ = config;
}

const PlannerConfig& Gateway::planner_config() const
{
    return planner_config_;
}

bool Gateway::load_snapshot(const std::string& snapshot_root,
                            std::string& error_out)
{
    // Gateway holds schema only; compute server ranks hold the shares and
    // have loaded them independently from disk using the same snapshot_root.
    SnapshotManifest manifest;
    if (!load_snapshot_metadata(snapshot_root, manifest, error_out))
    {
        return false;
    }

    register_snapshot_tables_with_frontend(manifest);

    std::cout << "[gateway] snapshot loaded from " << snapshot_root;
    if (!manifest.benchmark.empty())
    {
        std::cout << " (" << manifest.benchmark << ")";
    }
    std::cout << "\n";
    std::cout << Catalog::instance().summary();
    return true;
}

void Gateway::notify_servers_sync(const std::string& json_msg)
{
    mpc_backend::send_control_message(json_msg, 0, 0);
    mpc_backend::send_control_message(json_msg, 1, 0);
    mpc_backend::receive_control_ack(0, 0);
    mpc_backend::receive_control_ack(1, 0);
}

} // namespace privdex
