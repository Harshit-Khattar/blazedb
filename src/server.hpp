#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "connection.hpp"
#include "file_descriptor.hpp"
#include "resp.hpp"

namespace blazedb {

// Takes one command (name and arguments) and returns the RESP reply.
using CommandHandler = std::function<std::string(const std::vector<std::string>& arguments)>;

class Server {
public:
    // Creates a TCP socket on all network interfaces, binds it to `port`,
    // and starts listening. Throws std::system_error if any step fails.
    explicit Server(std::uint16_t port);

    // Runs the event loop forever. One thread serves all clients: poll() tells us
    // which sockets are ready, and we serve only those sockets.
    void run(const CommandHandler& handle_command);

private:
    void accept_client();
    void serve_client(int client_fd, short ready_events, const CommandHandler& handle_command);
    // Returns true if it stopped because too many replies wait to be sent.
    bool run_commands(Connection& connection, resp::CommandParser& parser, const CommandHandler& handle_command);
    void remove_client(int client_fd, std::string_view reason);

    FileDescriptor listen_socket_;

    struct Client {
        Connection connection;
        resp::CommandParser parser;
    };

    // All connected clients, by their file descriptor.
    std::unordered_map<int, Client> clients_;

    // True after accept() failed because the process has no free file descriptors.
    bool accept_paused_ = false;
};

}  // namespace blazedb
