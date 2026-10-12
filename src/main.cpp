#include <csignal>
#include <cstdint>
#include <exception>
#include <iostream>
#include <string>

#include "connection.hpp"
#include "server.hpp"

namespace {

constexpr std::uint16_t kDefaultPort = 6379;

// "PONG" in the Redis protocol (RESP): '+' marks a simple string, "\r\n" ends it.
constexpr const char* kPongReply = "+PONG\r\n";

// Serves one client until it disconnects. For now, every request gets PONG.
// We parse the requests in a later stage.
void serve_client(blazedb::Connection& client) {
    while (true) {
        std::string request = client.read_some();
        if (request.empty()) {
            return;
        }
        client.write_all(kPongReply);
    }
}

}  // namespace

int main() {
    // By default, the OS kills a process that writes to a socket the client already
    // closed. We want send() to return an error that we can handle instead.
    std::signal(SIGPIPE, SIG_IGN);

    try {
        blazedb::Server server(kDefaultPort);
        std::cout << "BlazeDB is listening on port " << kDefaultPort << std::endl;

        blazedb::Connection client(server.accept_client());
        std::cout << "Client connected" << std::endl;

        serve_client(client);
        std::cout << "Client disconnected" << std::endl;
    } catch (const std::exception& error) {
        std::cerr << "Fatal error: " << error.what() << std::endl;
        return 1;
    }

    return 0;
}
