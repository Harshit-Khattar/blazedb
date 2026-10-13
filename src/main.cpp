#include <csignal>
#include <cstdint>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>

#include "server.hpp"

namespace {

constexpr std::uint16_t kDefaultPort = 6379;

// "PONG" in the Redis protocol (RESP): '+' marks a simple string, "\r\n" ends it.
constexpr const char* kPongReply = "+PONG\r\n";

// For now, every request gets PONG. We parse the requests in a later stage.
std::string handle_request(std::string_view /*request*/) {
    return kPongReply;
}

}  // namespace

int main() {
    // By default, the OS kills a process that writes to a socket the client already
    // closed. We want send() to return an error that we can handle instead.
    std::signal(SIGPIPE, SIG_IGN);

    try {
        blazedb::Server server(kDefaultPort);
        std::cout << "BlazeDB is listening on port " << kDefaultPort << std::endl;

        server.run(handle_request);
    } catch (const std::exception& error) {
        std::cerr << "Fatal error: " << error.what() << std::endl;
        return 1;
    }

    return 0;
}
