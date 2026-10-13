#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "connection.hpp"
#include "file_descriptor.hpp"

namespace blazedb {

// Takes the bytes that one client sent and returns the bytes to send back.
using RequestHandler = std::function<std::string(std::string_view request)>;

class Server {
public:
    // Creates a TCP socket on all network interfaces, binds it to `port`,
    // and starts listening. Throws std::system_error if any step fails.
    explicit Server(std::uint16_t port);

    // Runs the event loop forever. One thread serves all clients: poll() tells us
    // which sockets are ready, and we serve only those sockets.
    void run(const RequestHandler& handle_request);

private:
    void accept_client();
    void serve_client(int client_fd, const RequestHandler& handle_request);

    FileDescriptor listen_socket_;

    // All connected clients, by their file descriptor.
    std::unordered_map<int, Connection> clients_;
};

}  // namespace blazedb
