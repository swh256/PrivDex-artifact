#include "privdex/service/local_server.h"

#include <cstring>
#include <iostream>
#include <string>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include "privdex/service/gateway.h"

using json = nlohmann::json;

namespace privdex
{

namespace
{

/// Write the full buffer to a TCP socket. send() may legally return after
/// writing fewer bytes than requested; short writes on the 4-byte length
/// header or payload would desynchronize the length-prefixed framing.
[[nodiscard]] bool send_all(int fd, const void* data, size_t len)
{
    const char* buf = static_cast<const char*>(data);
    size_t sent = 0;
    while (sent < len)
    {
        // MSG_NOSIGNAL: a client that timed out and closed its socket must
        // surface as EPIPE here, not kill the whole MPC service with SIGPIPE.
        ssize_t n = ::send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        if (n == 0)
        {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

} // namespace

LocalServer& LocalServer::instance()
{
    static LocalServer s;
    return s;
}

LocalServer::LocalServer()
{
    // The listening socket is bound lazily in run(), once the caller has
    // resolved the port. Constructing the singleton must not bind, so the
    // port stays configurable per service instance.
}

LocalServer::~LocalServer()
{
    if (server_fd_ != -1)
    {
        close(server_fd_);
    }
}

void LocalServer::setup_server(uint16_t port)
{
    server_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd_ < 0)
    {
        std::cerr << "socket() failed: " << strerror(errno) << "\n";
        std::exit(EXIT_FAILURE);
    }

    int opt = 1;
    if (setsockopt(server_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0)
    {
        std::cerr << "setsockopt(SO_REUSEADDR) failed: " << strerror(errno) << "\n";
        close(server_fd_);
        std::exit(EXIT_FAILURE);
    }

    std::memset(&address_, 0, sizeof(address_));
    address_.sin_family = AF_INET;
    if (inet_pton(AF_INET, "127.0.0.1", &address_.sin_addr) != 1)
    {
        std::cerr << "inet_pton(127.0.0.1) failed\n";
        close(server_fd_);
        std::exit(EXIT_FAILURE);
    }
    address_.sin_port = htons(port);

    if (bind(server_fd_, reinterpret_cast<struct sockaddr*>(&address_),
             sizeof(address_)) < 0)
    {
        std::cerr << "bind() failed on port " << port << ": "
                  << strerror(errno) << "\n";
        close(server_fd_);
        std::exit(EXIT_FAILURE);
    }

    if (listen(server_fd_, 3) < 0)
    {
        std::cerr << "listen() failed: " << strerror(errno) << "\n";
        close(server_fd_);
        std::exit(EXIT_FAILURE);
    }

    std::cout << "[gateway] listening on 127.0.0.1:" << port << "\n";
}

void LocalServer::run(uint16_t port)
{
    setup_server(port);

    while (true)
    {
        struct sockaddr_in peer {};
        socklen_t peer_len = sizeof(peer);
        client_fd_ = accept(server_fd_,
                            reinterpret_cast<struct sockaddr*>(&peer),
                            &peer_len);
        if (client_fd_ < 0)
        {
            if (errno == EINTR || errno == ECONNABORTED)
            {
                continue;
            }
            // Unrecoverable accept failure: shut the server ranks down too,
            // otherwise they stay blocked in Comm::receive and the MPI job
            // never terminates.
            std::cerr << "[gateway] accept() failed: " << strerror(errno)
                      << ", shutting down\n";
            json j;
            j["type"] = "exit";
            Gateway::notify_servers_sync(j.dump());
            return;
        }

        std::cout << "[gateway] client connected\n";

        while (true)
        {
            std::string command;
            ssize_t n;

            // Read the full command from the CLI (length-prefixed protocol).
            // First 4 bytes: uint32_t network-byte-order payload length.
            // MSG_WAITALL may still return short on signal interruption or
            // peer close, so anything but the full header is a framing error.
            uint32_t net_len = 0;
            n = recv(client_fd_, &net_len, sizeof(net_len), MSG_WAITALL);
            if (n != static_cast<ssize_t>(sizeof(net_len)))
            {
                break;
            }
            uint32_t payload_len = ntohl(net_len);
            if (payload_len == 0 || payload_len > 10 * 1024 * 1024)
            {
                break;
            }

            command.resize(payload_len);
            size_t total_read = 0;
            while (total_read < payload_len)
            {
                n = recv(client_fd_, command.data() + total_read,
                         payload_len - total_read, 0);
                if (n <= 0)
                {
                    break;
                }
                total_read += static_cast<size_t>(n);
            }
            if (total_read < payload_len)
            {
                break;
            }

            // Handle exit: shut down the entire MPI service
            if (command == "exit" || command == "quit")
            {
                json j;
                j["type"] = "exit";
                Gateway::notify_servers_sync(j.dump());
                close(client_fd_);
                client_fd_ = -1;
                return;
            }

            // Dispatch the SQL to the gateway
            auto response = Gateway::instance().execute(command);
            send_response(response);
        }

        close(client_fd_);
        client_fd_ = -1;
        std::cout << "[gateway] client disconnected\n";
    }
}

void LocalServer::send_response(const std::string& msg)
{
    if (client_fd_ < 0)
    {
        return;
    }

    // Length-prefixed response
    uint32_t net_len = htonl(static_cast<uint32_t>(msg.size()));
    if (!send_all(client_fd_, &net_len, sizeof(net_len)))
    {
        std::cerr << "[gateway] send_all(header) failed: " << strerror(errno) << "\n";
        return;
    }
    if (!send_all(client_fd_, msg.c_str(), msg.size()))
    {
        std::cerr << "[gateway] send_all(payload) failed: " << strerror(errno) << "\n";
        return;
    }
}

} // namespace privdex
