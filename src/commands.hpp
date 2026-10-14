#pragma once

#include <string>
#include <vector>

#include "database.hpp"

namespace blazedb {

// Runs Redis commands against the database and makes their RESP replies.
class CommandExecutor {
public:
    explicit CommandExecutor(Database& database);

    // `arguments[0]` is the command name (any letter case). Returns the RESP reply.
    std::string execute(const std::vector<std::string>& arguments);

private:
    std::string ping(const std::vector<std::string>& arguments);
    std::string echo(const std::vector<std::string>& arguments);
    std::string set(const std::vector<std::string>& arguments);
    std::string get(const std::vector<std::string>& arguments);
    std::string rpush(const std::vector<std::string>& arguments);
    std::string lrange(const std::vector<std::string>& arguments);
    std::string lpush(const std::vector<std::string>& arguments);
    std::string llen(const std::vector<std::string>& arguments);
    std::string lpop(const std::vector<std::string>& arguments);

    Database& database_;
};

}  // namespace blazedb
