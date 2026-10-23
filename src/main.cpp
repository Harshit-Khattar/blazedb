#include <csignal>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>

#include "aof.hpp"
#include "commands.hpp"
#include "config.hpp"
#include "database.hpp"
#include "rdb.hpp"
#include "replication.hpp"
#include "server.hpp"

int main(int argc, char** argv) {
    // By default, the OS kills a process that writes to a socket the client already
    // closed. We want send() to return an error that we can handle instead.
    std::signal(SIGPIPE, SIG_IGN);

    try {
        blazedb::Config config = blazedb::Config::from_arguments(argc, argv);

        blazedb::Database database;
        blazedb::CommandExecutor commands(database, config);

        // Like Redis: with AOF on, the AOF files are the data, and the RDB file is not read.
        std::unique_ptr<blazedb::aof::Writer> append_only_file;
        if (*config.find("appendonly") != "yes") {
            blazedb::rdb::load_file(config.rdb_path(), database);
        } else {
            blazedb::aof::Manifest manifest = blazedb::aof::prepare(config);
            std::size_t replayed = blazedb::aof::replay(config, manifest, database, commands);
            std::cout << "AOF: replayed " << replayed << " commands" << std::endl;

            const blazedb::aof::ManifestEntry* incremental = manifest.incremental();
            if (incremental == nullptr) {
                throw std::runtime_error("AOF: the manifest has no incremental file (type i)");
            }
            // The replay runs without a log, so that it does not write the commands again.
            // The manifest says which file is the log. It is not always the default name.
            append_only_file = std::make_unique<blazedb::aof::Writer>(
                blazedb::aof::directory(config) / incremental->file,
                blazedb::aof::Writer::parse_sync_policy(*config.find("appendfsync")));
            commands.set_append_only_file(append_only_file.get());
        }

        blazedb::Server server(config.port(), commands);
        std::cout << "BlazeDB is listening on port " << config.port() << std::endl;

        // A replica connects to its master after its own port is open, as in Redis.
        // If the master does not answer, the replica still serves its clients.
        std::optional<blazedb::MasterLink> master_link;
        if (std::optional<blazedb::MasterAddress> master = config.master_address()) {
            try {
                master_link = blazedb::connect_to_master(*master, config.port());
                commands.replication().set_master_link_up(true);
                std::cout << "Replica of " << master->host << ":" << master->port << ", handshake done" << std::endl;
            } catch (const std::runtime_error& error) {
                std::cerr << error.what() << std::endl;
            }
        }

        server.run();
    } catch (const std::exception& error) {
        std::cerr << "Fatal error: " << error.what() << std::endl;
        return 1;
    }

    return 0;
}
