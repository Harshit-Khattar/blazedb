#include "config.hpp"

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <stdexcept>
#include <string_view>

namespace blazedb {

namespace {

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

std::filesystem::path Config::rdb_path() const {
    return std::filesystem::path(*find("dir")) / *find("dbfilename");
}

}  // namespace blazedb
