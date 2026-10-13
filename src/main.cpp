#include <csignal>
#include <cstdint>
#include <exception>
#include <iostream>
#include <string>
#include <vector>

#include "commands.hpp"
#include "database.hpp"
#include "server.hpp"

namespace {

constexpr std::uint16_t kDefaultPort = 6379;

}  // namespace

int main() {
    // By default, the OS kills a process that writes to a socket the client already
    // closed. We want send() to return an error that we can handle instead.
    std::signal(SIGPIPE, SIG_IGN);

    try {
        blazedb::Database database;
        blazedb::CommandExecutor commands(database);

        blazedb::Server server(kDefaultPort);
        std::cout << "BlazeDB is listening on port " << kDefaultPort << std::endl;

        server.run([&commands](const std::vector<std::string>& arguments) {
            return commands.execute(arguments);
        });
    } catch (const std::exception& error) {
        std::cerr << "Fatal error: " << error.what() << std::endl;
        return 1;
    }

    return 0;
}
