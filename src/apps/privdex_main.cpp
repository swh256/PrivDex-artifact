#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>

#include <unistd.h>

#include "privdex/mpc/backend.h"
#include "privdex/planner/index_probe_hilbert.h"
#include "privdex/planner/lowering.h"
#include "privdex/planner/planner_config.h"
#include "privdex/snapshot/manifest.h"
#include "privdex/snapshot/snapshot_io.h"
#include "privdex/service/gateway.h"
#include "privdex/service/local_server.h"
#include "privdex/service/server.h"

namespace
{

constexpr const char* kUsage =
    "usage: mpirun -np 3 privdex --snapshot=DIR [options]\n"
    "Runs the two servers (ranks 0 and 1) and the gateway (rank 2) on one snapshot. The\n"
    "gateway answers SQL statements from privdex_cli on 127.0.0.1. Write every option as\n"
    "--name=value.\n"
    "  --snapshot=DIR               snapshot to serve; a relative path starts at the parent\n"
    "                               of this program's folder\n"
    "  --port=N                     port for clients (default 9100)\n"
    "  --orq_sort=quicksort|bitonic sort protocol (default bitonic; the paper's experiments\n"
    "                               use quicksort)\n"
    "  --shuffle_corr=dummy         benchmark only: shuffles from a fixed public seed\n"
    "  --execution-route=orq|base   operators of a plan (default orq, the only one that the\n"
    "                               paper's experiments use)\n"
    "  --help                       print this text\n"
    "Options of the MPC library (external/parsec), all others are in its Conf.cpp:\n"
    "  --bmt_method=bmt_jit|bmt_fixed\n"
    "                               multiplication triples from oblivious transfer (default)\n"
    "                               or fixed ones, as in the paper's experiments\n"
    "  --disable_multi_thread=true  no extra threads, as in the paper's experiments\n";

void set_working_directory(const char* argv0)
{
    const char* base_dir = std::getenv("PRIVDEX_BASEDIR");
    if (base_dir && base_dir[0] != '\0')
    {
        std::error_code ec;
        std::filesystem::current_path(base_dir, ec);
        return;
    }

    std::filesystem::path exe_path;
#if defined(__linux__)
    char buf[4096];
    ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len > 0)
    {
        buf[len] = '\0';
        exe_path = std::filesystem::path(buf);
    }
#endif
    if (exe_path.empty() && argv0 && argv0[0] != '\0')
    {
        std::error_code ec;
        exe_path = std::filesystem::canonical(argv0, ec);
    }

    if (!exe_path.empty())
    {
        auto exe_dir = exe_path.parent_path();
        if (!exe_dir.empty())
        {
            std::error_code ec;
            // Assume binary is in build/, move up to project root
            std::filesystem::current_path(exe_dir.parent_path(), ec);
        }
    }
}

/// The gateway's loopback TCP port: `--port=N`, else the compiled default.
/// Distinct ports let several independent MPC service instances run at once; the
/// MPC party channel itself is MPI_COMM_WORLD-scoped and already isolated per
/// mpirun.
uint16_t resolve_gateway_port()
{
    const std::string* opt = privdex::mpc_backend::find_user_param("port");
    if (opt == nullptr) return privdex::LocalServer::kDefaultPort;
    const long value = std::strtol(opt->c_str(), nullptr, 10);
    if (value <= 0 || value > 65535)
    {
        std::cerr << "[gateway] invalid --port='" << value
                  << "', expected 1..65535; using default "
                  << privdex::LocalServer::kDefaultPort << "\n";
        return privdex::LocalServer::kDefaultPort;
    }
    return static_cast<uint16_t>(value);
}

} // anonymous namespace

int main(int argc, char** argv)
{
    // Checked before MPI starts, so that --help also works without mpirun. Every
    // argument must have the form --name=value.
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--help")
        {
            std::cout << kUsage;
            return EXIT_SUCCESS;
        }
        if (arg.rfind("--", 0) != 0 || arg.find('=') == std::string::npos)
        {
            std::cerr << "privdex: '" << arg << "' is not of the form --name=value\n";
            return EXIT_FAILURE;
        }
    }

    set_working_directory(argv ? argv[0] : nullptr);
    try
    {
        privdex::mpc_backend::init(argc, argv);
    }
    catch (const std::exception& e)
    {
        std::cerr << "privdex: " << e.what()
                  << " Start the service with mpirun -np 3 (see --help).\n";
        std::_Exit(EXIT_FAILURE); // no MPI shutdown: the parties were never set up
    }

    // The sort protocol is read at the first sort. Checking it here reports a
    // wrong value at the start and not as a failed query.
    if (const std::string* sort = privdex::mpc_backend::find_user_param("orq_sort");
        sort != nullptr && *sort != "quicksort" && *sort != "bitonic")
    {
        privdex::mpc_backend::abort_job("--orq_sort='" + *sort
                                        + "' not recognized; expected 'quicksort' or"
                                          " 'bitonic' (default)");
    }

    // --snapshot=DIR is the only supported offline/online boundary.
    const std::string* snapshot_dir =
        privdex::mpc_backend::find_user_param("snapshot");
    // A given --snapshot that is not found here means that the value of an option
    // was not accepted.
    if (!snapshot_dir
        && std::any_of(argv + 1, argv + argc, [](const char* arg)
                       { return std::string(arg).rfind("--snapshot=", 0) == 0; }))
    {
        privdex::mpc_backend::abort_job(
            "an option of the MPC library has a wrong value; see its message above");
    }

    if (privdex::mpc_backend::is_client())
    {
        if (const std::string* opt =
                privdex::mpc_backend::find_user_param("execution-route"))
        {
            privdex::PlannerConfig pc =
                privdex::Gateway::instance().planner_config();
            const std::string& v = *opt;
            if (v == "base")
            {
                pc.default_execution_route = privdex::ExecutionRoute::kBase;
            }
            else if (v == "orq")
            {
                pc.default_execution_route = privdex::ExecutionRoute::kOrq;
            }
            else
            {
                // Falling back to the default would run a route the operator
                // did not ask for; stop all three ranks instead.
                privdex::mpc_backend::abort_job(
                    "--execution-route='" + v
                    + "' not recognized; expected 'orq' (default) or 'base'");
            }
            privdex::Gateway::instance().set_planner_config(pc);
        }
        // PRIVDEX_EXECUTION_ROUTE overrides the flag and the compiled default
        // for every query without a hint (resolve_execution_route), so it is
        // checked here with the flag's strictness and named in the route line.
        const char* route_env = std::getenv("PRIVDEX_EXECUTION_ROUTE");
        const bool env_set = route_env != nullptr && route_env[0] != '\0';
        if (env_set && std::string(route_env) != "orq"
            && std::string(route_env) != "base")
        {
            privdex::mpc_backend::abort_job(
                std::string("PRIVDEX_EXECUTION_ROUTE='") + route_env
                + "' not recognized; expected 'orq' or 'base', or unset it");
        }
        std::cout << "[gateway] default execution route (queries without a "
                     "route hint): "
                  << privdex::execution_route_name(privdex::resolve_execution_route(
                         std::nullopt, privdex::Gateway::instance().planner_config()))
                  << (env_set ? " (PRIVDEX_EXECUTION_ROUTE)"
                      : privdex::mpc_backend::find_user_param("execution-route")
                          ? " (--execution-route)"
                          : " (compiled default)")
                  << "\n";
        // PRIVDEX_SCAN_PLANNER (experiment switch, unset by default) picks
        // the scan planner of every hilbert / lex_composite probe this rank
        // lowers. Lowering would abort on a value it cannot lower; checking
        // here stops all three ranks cleanly instead, and the line records
        // which policy cut every window this service gathers.
        if (const char* scan_env = std::getenv("PRIVDEX_SCAN_PLANNER");
            scan_env != nullptr && scan_env[0] != '\0')
        {
            const auto policy = privdex::parse_scan_planner_policy(scan_env);
            if (!policy || *policy == privdex::ScanPlannerPolicy::kSplitAll)
            {
                privdex::mpc_backend::abort_job(
                    std::string("PRIVDEX_SCAN_PLANNER='") + scan_env
                    + "' cannot run in MPC; expected 'snap', 'endpoint' or 'merge_all',"
                      " or unset it (split_all windows overlap and would be gathered"
                      " twice)");
            }
            std::cout << "[gateway] scan planner: "
                      << privdex::scan_planner_policy_name(*policy)
                      << " (PRIVDEX_SCAN_PLANNER)\n";
        }

        // Gateway rank (rank 2): optionally load metadata, then serve CLI
        if (snapshot_dir)
        {
            std::string error;
            if (!privdex::Gateway::instance().load_snapshot(*snapshot_dir,
                                                            error))
            {
                privdex::mpc_backend::abort_job("snapshot load failed: " + error);
            }
        }

        // Open the socket only when both servers have loaded their shares, so that
        // an open port means "ready". receive_control_ack blocks until each server
        // rank has entered its receive loop, which happens after its shares are
        // loaded.
        privdex::Gateway::notify_servers_sync(R"({"type":"ready_probe"})");
        std::cout << "[gateway] compute ranks ready\n";

        privdex::LocalServer::instance().run(resolve_gateway_port());
    }
    else
    {
        // Compute server ranks (rank 0, 1).
        if (snapshot_dir)
        {
            std::string error;
            privdex::SnapshotManifest manifest;
            if (!privdex::load_snapshot_shares(
                    *snapshot_dir, privdex::mpc_backend::rank(), manifest,
                    error))
            {
                privdex::mpc_backend::abort_job("snapshot load failed: " + error);
            }
            std::cout << "[server " << privdex::mpc_backend::rank()
                      << "] snapshot loaded (" << manifest.tables.size()
                      << " table(s)";
            if (!manifest.auxiliary.empty())
            {
                std::cout << ", " << manifest.auxiliary.size()
                          << " aux relation(s)";
            }
            std::cout << ")\n";
        }
        privdex::Server::instance().run();
    }

    privdex::mpc_backend::finalize();
    return 0;
}
