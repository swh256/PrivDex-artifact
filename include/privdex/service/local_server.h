#pragma once

#include <cstdint>
#include <string>

#include <netinet/in.h>

namespace privdex
{

/// TCP server running on the gateway rank (rank 2).
/// Accepts connections from the external CLI and forwards SQL commands
/// into the MPI-based query pipeline.
class LocalServer
{
public:
    static constexpr uint16_t kDefaultPort = 9100;

    static LocalServer& instance();

    /// Start accepting client connections.  Blocks until the service shuts down.
    /// `port` is the loopback TCP port the gateway binds; distinct ports let
    /// independent MPC service instances run concurrently. Only the gateway
    /// rank binds a port — the two compute parties talk over MPI_COMM_WORLD,
    /// which is already isolated per `mpirun` invocation.
    void run(uint16_t port = kDefaultPort);

    /// Send a response string back to the currently connected CLI client.
    void send_response(const std::string& msg);

    LocalServer(const LocalServer&) = delete;
    LocalServer& operator=(const LocalServer&) = delete;

private:
    LocalServer();
    ~LocalServer();

    void setup_server(uint16_t port);

    int server_fd_ = -1;
    int client_fd_ = -1;
    struct sockaddr_in address_ {};
};

} // namespace privdex
