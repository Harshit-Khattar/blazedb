#include "replication.hpp"

#include <random>
#include <vector>

#include "command_helpers.hpp"
#include "commands.hpp"
#include "resp.hpp"

namespace blazedb {

namespace {

std::string random_replication_id() {
    constexpr char kHexDigits[] = "0123456789abcdef";
    std::random_device random;
    std::uniform_int_distribution<int> digit(0, 15);
    std::string id(40, '0');
    for (char& character : id) {
        character = kHexDigits[digit(random)];
    }
    return id;
}

}  // namespace

ReplicationState::ReplicationState(std::optional<MasterAddress> master)
    : master_(std::move(master)), replication_id_(random_replication_id()) {}

// INFO [section ...]
// Returns information about the server as "name:value" lines in one bulk string. Only
// the "replication" section exists for now.
std::string CommandExecutor::info(const std::vector<std::string>& arguments) {
    bool all_sections = arguments.size() == 1;
    bool wants_replication = all_sections;
    for (auto section = arguments.begin() + 1; section != arguments.end(); ++section) {
        std::string name = to_upper(*section);
        if (name == "REPLICATION" || name == "ALL" || name == "EVERYTHING" || name == "DEFAULT") {
            wants_replication = true;
        }
    }
    if (!wants_replication) {
        return resp::bulk_string("");  // Like Redis, an unknown section gives an empty text.
    }

    // Redis ends each line with \r\n.
    std::string text = "# Replication\r\n";
    text += std::string("role:") + (replication_.is_replica() ? "slave" : "master") + "\r\n";
    if (replication_.is_replica()) {
        text += "master_host:" + replication_.master()->host + "\r\n";
        text += "master_port:" + std::to_string(replication_.master()->port) + "\r\n";
    }
    text += "master_replid:" + replication_.replication_id() + "\r\n";
    text += "master_repl_offset:" + std::to_string(replication_.offset()) + "\r\n";
    return resp::bulk_string(text);
}

}  // namespace blazedb
