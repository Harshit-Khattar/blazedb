#include "config.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <initializer_list>
#include <stdexcept>
#include <string_view>
#include <system_error>

namespace blazedb {

namespace {

// Parses a TCP port number (1 to 65535), or returns nullopt.
std::optional<std::uint16_t> parse_port(std::string_view text) {
    unsigned value = 0;
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value == 0 || value > 65535) {
        return std::nullopt;
    }
    return static_cast<std::uint16_t>(value);
}

// "<host> <port>" -> {host, port}. Returns nullopt if the text has another form.
std::optional<MasterAddress> parse_master_address(std::string_view text) {
    std::size_t space = text.find(' ');
    if (space == std::string_view::npos || space == 0) {
        return std::nullopt;
    }
    std::optional<std::uint16_t> port = parse_port(text.substr(space + 1));
    if (!port) {
        return std::nullopt;
    }
    return MasterAddress{std::string(text.substr(0, space)), *port};
}

bool equal_ignoring_case(std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, [](unsigned char x, unsigned char y) { return std::tolower(x) == std::tolower(y); });
}

}  // namespace

Config::Config()
    : parameters_{
          // Like Redis, the default directory is the one where the server starts.
          {"dir", std::filesystem::current_path().string()},
          {"dbfilename", "dump.rdb"},
          // AOF (append-only file): "yes" makes the server write each change to a log.
          {"appendonly", "no"},
          {"appenddirname", "appendonlydir"},  // A directory inside `dir`.
          {"appendfilename", "appendonly.aof"},
          // When the log is forced to the disk: "always" (after each write),
          // "everysec" (at most once per second), or "no" (the OS decides).
          {"appendfsync", "everysec"},
          {"port", "6379"},
          // "<host> <port>" of the master. Empty means that this server is a master.
          {"replicaof", ""},
      } {}

Config Config::from_arguments(int argc, char** argv) {
    Config config;
    for (int i = 1; i < argc; i += 2) {
        std::string_view option = argv[i];
        if (!option.starts_with("--")) {
            throw std::invalid_argument("expected an option like --dir, but got '" + std::string(option) + "'");
        }
        std::string name(option.substr(2));
        std::string* value = config.find_mutable(name);
        if (value == nullptr) {
            throw std::invalid_argument("unknown option '" + std::string(option) + "'");
        }
        if (i + 1 >= argc) {
            throw std::invalid_argument("option '" + std::string(option) + "' needs a value");
        }
        *value = argv[i + 1];
    }

    // Some settings permit only a few values. Like Redis, we stop at startup for any
    // other value, so that a typing mistake does not silently change how data is saved.
    auto require_one_of = [&config](const std::string& name, std::initializer_list<std::string_view> allowed) {
        const std::string& value = *config.find(name);
        if (std::ranges::find(allowed, value) == allowed.end()) {
            throw std::invalid_argument("'" + value + "' is not a valid value for --" + name);
        }
    };
    require_one_of("appendonly", {"yes", "no"});
    require_one_of("appendfsync", {"always", "everysec", "no"});
    if (!parse_port(*config.find("port"))) {
        throw std::invalid_argument("'" + *config.find("port") + "' is not a valid --port (1 to 65535)");
    }
    const std::string& replicaof = *config.find("replicaof");
    if (!replicaof.empty() && !parse_master_address(replicaof)) {
        throw std::invalid_argument("--replicaof needs \"<host> <port>\", but got '" + replicaof + "'");
    }
    return config;
}

const std::string* Config::find(const std::string& name) const {
    for (const auto& [parameter, value] : parameters_) {
        if (equal_ignoring_case(parameter, name)) {
            return &value;
        }
    }
    return nullptr;
}

std::string* Config::find_mutable(const std::string& name) {
    return const_cast<std::string*>(std::as_const(*this).find(name));
}

std::uint16_t Config::port() const {
    return *parse_port(*find("port"));
}

std::optional<MasterAddress> Config::master_address() const {
    const std::string& replicaof = *find("replicaof");
    if (replicaof.empty()) {
        return std::nullopt;
    }
    return parse_master_address(replicaof);
}

std::filesystem::path Config::rdb_path() const {
    return std::filesystem::path(*find("dir")) / *find("dbfilename");
}

}  // namespace blazedb
