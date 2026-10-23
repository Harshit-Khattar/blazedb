#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace blazedb {

// The server settings. Each one has a default, and a command-line option such as
// "--dir /tmp/data" can change it. CONFIG GET reads them.
// The address of the master, from --replicaof "<host> <port>".
struct MasterAddress {
    std::string host;
    std::uint16_t port = 0;
};

class Config {
public:
    using Parameter = std::pair<std::string, std::string>;  // name, value

    // The default settings.
    Config();

    // Reads options of the form "--name value". Throws std::invalid_argument for an
    // unknown option or an option without a value.
    static Config from_arguments(int argc, char** argv);

    // All parameters, in a fixed order.
    const std::vector<Parameter>& parameters() const { return parameters_; }

    // The value of a parameter, found by its name in any letter case, or nullptr.
    const std::string* find(const std::string& name) const;

    // Where the RDB snapshot is: <dir>/<dbfilename>.
    std::filesystem::path rdb_path() const;

    // The TCP port that the server listens on.
    std::uint16_t port() const;

    // The master to copy, or nullopt if this server is a master itself.
    std::optional<MasterAddress> master_address() const;

private:
    std::string* find_mutable(const std::string& name);

    std::vector<Parameter> parameters_;
};

}  // namespace blazedb
