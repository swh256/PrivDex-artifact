#pragma once

#include <string>

namespace privdex
{

/// Compute server logic running on rank 0 or rank 1.
/// Loops waiting for JSON commands from the gateway rank via MPI,
/// dispatches them, and sends acknowledgment back.
class Server
{
public:
    static Server& instance();

    /// Enter the main server loop.  Blocks until an "exit" command is received.
    void run();

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

private:
    Server() = default;
};

} // namespace privdex
