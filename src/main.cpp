#include <csignal>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>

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

        blazedb::Database database;
        blazedb::rdb::load_file(config.rdb_path(), database);
        blazedb::CommandExecutor commands(database, config);

        std::unique_ptr<blazedb::aof::Writer> append_only_file;
        if (*config.find("appendonly") == "yes") {
            blazedb::aof::Manifest manifest = blazedb::aof::prepare(config);
            const blazedb::aof::ManifestEntry* incremental = manifest.incremental();
            if (incremental == nullptr) {
                throw std::runtime_error("AOF: the manifest has no incremental file (type i)");
            }
            // The manifest says which file is the log. It is not always the default name.
            append_only_file = std::make_unique<blazedb::aof::Writer>(
                blazedb::aof::directory(config) / incremental->file,
                blazedb::aof::Writer::parse_sync_policy(*config.find("appendfsync")));
            commands.set_append_only_file(append_only_file.get());
        }

        blazedb::Server server(kDefaultPort, commands);
        std::cout << "BlazeDB is listening on port " << kDefaultPort << std::endl;

        server.run();
    } catch (const std::exception& error) {
        std::cerr << "Fatal error: " << error.what() << std::endl;
        return 1;
    }

    return 0;
}
