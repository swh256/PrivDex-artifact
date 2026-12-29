#include "privdex/service/server.h"

#include <iostream>
#include <string>

#include <nlohmann/json.hpp>

#include "privdex/mpc/backend.h"
#include "privdex/service/query_protocol.h"

using json = nlohmann::json;

namespace privdex
{

Server& Server::instance()
{
    static Server s;
    return s;
}

namespace
{

/// Acknowledge command receipt to the gateway rank so it can enter the MPC
/// collective in lockstep with the servers.
///
/// IMPORTANT: the ack must be sent BEFORE we start any Parsec collective
/// (e.g. `Secrets::boolShare`), otherwise the gateway rank would be blocked
/// on this ack and could not enter the collective, producing a deadlock.
void ack_gateway()
{
    mpc_backend::send_control_ack(2, 0);
}

} // anonymous namespace

void Server::run()
{
    int rank = mpc_backend::rank();
    std::cout << "[server " << rank << "] ready\n";

    while (true)
    {
        std::string msg;
        mpc_backend::receive_control_message(msg, 2, 0);

        // Commands come from the gateway rank of this same binary, so a
        // malformed or unknown command is a software bug. Acking and skipping
        // would diverge from the gateway (which proceeds into the MPC
        // collective) and deadlock the job; fail loudly instead.
        auto j = json::parse(msg, nullptr, false);
        if (j.is_discarded() || !j.is_object())
        {
            mpc_backend::abort_job("server received malformed command JSON");
        }

        const std::string type = j.value("type", "");
        if (type == "ready_probe")
        {
            // Pure handshake: no Parsec collective, so acking and looping is
            // safe. Reaching this point means our snapshot shares are loaded
            // and we are parked in the receive loop -- which is exactly what
            // the gateway blocks on before it opens its socket.
            ack_gateway();
            continue;
        }
        if (type == "exit")
        {
            ack_gateway();
            std::cout << "[server " << rank << "] exiting\n";
            break;
        }
        if (type == "lowered_plan")
        {
            ack_gateway();
            run_lowered_plan_server(j);
            continue;
        }

        mpc_backend::abort_job("server received unknown command type '"
                               + type + "'");
    }
}

} // namespace privdex
