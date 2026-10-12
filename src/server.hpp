#pragma once

#include <cstdint>

#include "file_descriptor.hpp"

namespace blazedb {

class Server {
public:
    // Creates a TCP socket on all network interfaces, binds it to `port`,
    // and starts listening. Throws std::system_error if any step fails.
    explicit Server(std::uint16_t port);

    // Blocks until a client connects, then returns the client's connection.
    FileDescriptor accept_client();

private:
    FileDescriptor listen_socket_;
};

}  // namespace blazedb
