#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include "database.hpp"

// RDB is the file format of a Redis snapshot: all the keys and values of the database,
// written to disk at one moment. A server loads it at startup to get its data back.
namespace blazedb::rdb {

// Loads the RDB file at `path` into `database`. If the file does not exist, nothing
// happens and the database stays empty, as in Redis. Throws std::runtime_error if the
// file is damaged, or if it uses a feature that BlazeDB does not support.
void load_file(const std::filesystem::path& path, Database& database);

// Loads RDB data that is already in memory.
void load(std::string_view data, Database& database);

// A valid RDB file with no keys: the header, the end marker, and the checksum. A master
// sends it to a new replica when it has no data to copy.
std::string empty_snapshot();

}  // namespace blazedb::rdb
