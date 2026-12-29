#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <getopt.h>
#include <sys/socket.h>
#include <unistd.h>

#include <readline/history.h>
#include <readline/readline.h>

#include <nlohmann/json.hpp>

namespace
{

using json = nlohmann::json;

constexpr uint16_t kDefaultPort = 9100;
constexpr size_t kMaxPayload = 10 * 1024 * 1024;

constexpr const char* kUsage =
    "usage: privdex_cli [--port N] [--script FILE]\n"
    "Sends SQL statements to a running privdex service on this machine and prints the\n"
    "answers. Every statement ends with ';'. '--' starts a comment.\n"
    "  --port N       port of the service (default 9100)\n"
    "  --script FILE  run the statements of FILE, then read from the prompt\n"
    "  --help         print this text\n"
    "'exit' or 'quit' ends the session and the service, Ctrl-D only the session.\n";

/// Write the full buffer to a TCP socket. send() may legally return after
/// writing fewer bytes than requested; short writes on the 4-byte length
/// header or payload would desynchronize the length-prefixed framing.
[[nodiscard]] bool send_all(int fd, const void* data, size_t len)
{
    const char* buf = static_cast<const char*>(data);
    size_t sent = 0;
    while (sent < len)
    {
        // MSG_NOSIGNAL: a gateway that dropped mid-send must surface as a
        // send() error ("Connection lost"), not kill the CLI with SIGPIPE.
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

/// Render a gateway response envelope as a human-friendly block for the REPL.
///
/// The envelope is the JSON produced by `encode_query_result_envelope` in the
/// gateway-side query service:
///   ok:    {"status":"ok","result":{"columns":[...],"rows":[[...]]},
///           "elapsed_ms":N}
///   error: {"status":"error","code":"...","message":"...","elapsed_ms":N}
///
/// If the payload does not parse as JSON we fall back to printing the raw
/// response so any future protocol mismatches stay diagnosable instead of
/// silently swallowed.
std::string render_response(const std::string& raw)
{
    auto j = json::parse(raw, nullptr, false);
    if (j.is_discarded())
    {
        return "(unparseable response) " + raw;
    }

    std::ostringstream out;
    const std::string status = j.value("status", "");
    if (status == "ok")
    {
        const auto& result = j["result"];
        const auto& cols = result["columns"];
        const auto& rows = result["rows"];
        for (size_t i = 0; i < cols.size(); ++i)
        {
            if (i > 0)
            {
                out << "\t";
            }
            out << cols[i].value("name", "?");
        }
        out << "\n";
        for (const auto& row : rows)
        {
            for (size_t i = 0; i < row.size(); ++i)
            {
                if (i > 0)
                {
                    out << "\t";
                }
                if (row[i].is_string())
                {
                    out << row[i].get<std::string>();
                }
                else
                {
                    out << row[i].dump();
                }
            }
            out << "\n";
        }
    }
    else if (status == "error")
    {
        out << "Error [" << j.value("code", "?") << "]: "
            << j.value("message", "") << "\n";
    }
    else
    {
        out << "(unknown status) " << raw << "\n";
    }
    out << "(" << j.value("elapsed_ms", int64_t{0}) << " ms)";
    return out.str();
}

/// Collects input lines and cuts them into statements at each ';' that is not
/// inside a quoted text or a comment. Line breaks are kept.
class StatementReader
{
public:
    /// Add one line. Returns the statements it completes, without their ';'.
    std::vector<std::string> add_line(const std::string& line)
    {
        std::vector<std::string> done;
        for (size_t i = 0; i < line.size(); ++i)
        {
            const char ch = line[i];
            const char next = i + 1 < line.size() ? line[i + 1] : '\0';
            if (open_ != '\0')
            {
                if (ch == '*' && open_ == '*' && next == '/')
                {
                    statement_ += ch;
                    ++i;
                    statement_ += next;
                    open_ = '\0';
                    continue;
                }
                if (ch == open_ && open_ != '*')
                {
                    open_ = '\0';
                }
            }
            else if (ch == '-' && next == '-')
            {
                break;
            }
            else if (ch == ';')
            {
                if (has_code_)
                {
                    done.push_back(std::move(statement_));
                }
                statement_.clear();
                has_code_ = false;
                continue;
            }
            else if (ch == '/' && next == '*')
            {
                open_ = '*';
                statement_ += ch;
                ++i;  // the '*' of the opening must not also close the comment
                statement_ += next;
                continue;
            }
            else if (ch != ' ' && ch != '\t' && ch != '\r')
            {
                has_code_ = true;
                if (ch == '\'' || ch == '"')
                {
                    open_ = ch;
                }
            }
            statement_ += ch;
        }
        if (!statement_.empty())
        {
            statement_ += '\n';
        }
        return done;
    }

    /// True while an unfinished statement or block comment waits for its end.
    [[nodiscard]] bool pending() const
    {
        return has_code_ || open_ != '\0';
    }

private:
    std::string statement_;
    bool has_code_ = false;  // statement_ holds more than spaces and comments
    /// What closes the quoted text or block comment being read: a quote
    /// character, or '*' for a block comment; '\0' outside both.
    char open_ = '\0';
};

class Client
{
public:
    explicit Client(uint16_t port) : sock_(-1)
    {
        setup_connection(port);
    }

    ~Client()
    {
        if (sock_ != -1)
        {
            close(sock_);
        }
    }

    /// Read statements from the prompt until the session ends.
    void run()
    {
        std::cout << "PrivDex SQL client. End every statement with ';'.\n"
                  << "'exit' ends the session and the service, Ctrl-D only the session.\n\n";

        StatementReader reader;
        while (true)
        {
            char* input = readline(reader.pending() ? "    ...> " : "privdex> ");
            if (!input)
            {
                std::cout << "Goodbye! The service keeps running.\n";
                return;
            }
            const std::string line(input);
            free(input);
            if (!line.empty())
            {
                add_history(line.c_str());
            }

            if (is_exit(line))
            {
                end_service();
            }
            for (const std::string& statement : reader.add_line(line))
            {
                execute(statement);
            }
        }
    }

    /// Run the statements of a file. Returns false if the file cannot be read or its
    /// last statement is unfinished.
    [[nodiscard]] bool run_script(const std::string& script_path)
    {
        std::ifstream in(script_path);
        if (!in.is_open())
        {
            std::cerr << "failed to open script " << script_path << ": " << strerror(errno)
                      << "\n";
            return false;
        }

        StatementReader reader;
        std::string line;
        while (std::getline(in, line))
        {
            for (const std::string& statement : reader.add_line(line))
            {
                execute(statement);
            }
        }
        if (reader.pending())
        {
            std::cerr << "the last statement of " << script_path
                      << " was not run: it does not end with ';'\n";
            return false;
        }
        return true;
    }

private:
    int sock_;
    struct sockaddr_in addr_ {};

    static bool is_exit(const std::string& text)
    {
        const size_t begin = text.find_first_not_of(" \t\r\n");
        const size_t end = text.find_last_not_of(" \t\r\n");
        const std::string word =
            begin == std::string::npos ? "" : text.substr(begin, end - begin + 1);
        return word == "exit" || word == "quit";
    }

    [[noreturn]] void end_service()
    {
        if (!send_command("exit"))
        {
            fail_connection_lost();
        }
        std::cout << "Goodbye!\n";
        std::exit(EXIT_SUCCESS);
    }

    [[noreturn]] static void fail_connection_lost()
    {
        std::cerr << "Connection lost.\n";
        std::exit(EXIT_FAILURE);
    }

    /// Send one statement and print the answer. Leaves the program after `exit` and
    /// when the service is gone.
    void execute(const std::string& statement)
    {
        if (is_exit(statement))
        {
            end_service();
        }
        std::string response;
        if (!send_command(statement, &response))
        {
            fail_connection_lost();
        }
        std::cout << render_response(response) << "\n";
    }

    void setup_connection(uint16_t port)
    {
        sock_ = socket(AF_INET, SOCK_STREAM, 0);
        if (sock_ < 0)
        {
            std::cerr << "socket() failed: " << strerror(errno) << "\n";
            std::exit(EXIT_FAILURE);
        }

        addr_.sin_family = AF_INET;
        addr_.sin_port = htons(port);

        if (inet_pton(AF_INET, "127.0.0.1", &addr_.sin_addr) <= 0)
        {
            std::cerr << "invalid gateway address\n";
            std::exit(EXIT_FAILURE);
        }

        if (connect(sock_, reinterpret_cast<struct sockaddr*>(&addr_),
                    sizeof(addr_)) < 0)
        {
            std::cerr << "failed to connect to the service on 127.0.0.1:" << port << ": "
                      << strerror(errno) << "\n";
            std::exit(EXIT_FAILURE);
        }
    }

    /// Send a command string (no response expected).
    bool send_command(const std::string& cmd)
    {
        return send_command(cmd, nullptr);
    }

    /// Send a length-prefixed command and receive a length-prefixed response.
    bool send_command(const std::string& cmd, std::string* response)
    {
        // Send: 4-byte network-order length + payload
        uint32_t net_len = htonl(static_cast<uint32_t>(cmd.size()));
        if (!send_all(sock_, &net_len, sizeof(net_len)))
        {
            return false;
        }
        if (!send_all(sock_, cmd.c_str(), cmd.size()))
        {
            return false;
        }

        if (!response)
        {
            return true;
        }

        // Receive: 4-byte network-order length + payload. MSG_WAITALL may
        // still return short on signal interruption or peer close.
        uint32_t resp_net_len = 0;
        ssize_t n = recv(sock_, &resp_net_len, sizeof(resp_net_len), MSG_WAITALL);
        if (n != static_cast<ssize_t>(sizeof(resp_net_len)))
        {
            return false;
        }
        uint32_t resp_len = ntohl(resp_net_len);
        if (resp_len == 0 || resp_len > kMaxPayload)
        {
            return false;
        }

        response->resize(resp_len);
        size_t total = 0;
        while (total < resp_len)
        {
            n = recv(sock_, response->data() + total, resp_len - total, 0);
            if (n <= 0)
            {
                return false;
            }
            total += static_cast<size_t>(n);
        }
        return true;
    }
};

} // anonymous namespace

int main(int argc, char** argv)
{
    std::string script_path;
    uint16_t port = kDefaultPort;

    const option options[] = {{"port", required_argument, nullptr, 'p'},
                              {"script", required_argument, nullptr, 's'},
                              {"help", no_argument, nullptr, 'h'},
                              {nullptr, 0, nullptr, 0}};
    int opt = 0;
    while ((opt = getopt_long(argc, argv, "", options, nullptr)) != -1)
    {
        switch (opt)
        {
        case 'p':
        {
            const char* end = optarg + std::strlen(optarg);
            const auto [ptr, error] = std::from_chars(optarg, end, port);
            if (error != std::errc() || ptr != end || port == 0)
            {
                std::cerr << "privdex_cli: --port needs a number from 1 to 65535, got '"
                          << optarg << "'\n";
                return EXIT_FAILURE;
            }
            break;
        }
        case 's':
            script_path = optarg;
            break;
        case 'h':
            std::cout << kUsage;
            return EXIT_SUCCESS;
        default:
            std::cerr << kUsage;
            return EXIT_FAILURE;
        }
    }
    if (optind < argc)
    {
        std::cerr << "privdex_cli: unknown argument '" << argv[optind] << "'\n" << kUsage;
        return EXIT_FAILURE;
    }

    Client client(port);
    if (!script_path.empty() && !client.run_script(script_path))
    {
        return EXIT_FAILURE;
    }
    client.run();
    return EXIT_SUCCESS;
}
