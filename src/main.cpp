#include <csignal>
#include <cstdint>
#include <exception>
#include <iostream>

#include "aof.hpp"
#include "commands.hpp"
#include "config.hpp"
#include "database.hpp"
#include "rdb.hpp"
#include "server.hpp"

namespace {

constexpr std::uint16_t kDefaultPort = 6379;

}  // namespace

int main(int argc, char** argv) {
    // By default, the OS kills a process that writes to a socket the client already
    // closed. We want send() to return an error that we can handle instead.
    std::signal(SIGPIPE, SIG_IGN);

    try {
        blazedb::Config config = blazedb::Config::from_arguments(argc, argv);

        if (*config.find("appendonly") == "yes") {
            blazedb::aof::prepare(config);
        }

        blazedb::Database database;
        blazedb::rdb::load_file(config.rdb_path(), database);
        blazedb::CommandExecutor commands(database, config);

        blazedb::Server server(kDefaultPort, commands);
        std::cout << "BlazeDB is listening on port " << kDefaultPort << std::endl;

        server.run();
    } catch (const std::exception& error) {
        std::cerr << "Fatal error: " << error.what() << std::endl;
        return 1;
    }

    return 0;
}
