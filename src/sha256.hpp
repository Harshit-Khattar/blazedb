#pragma once

#include <string>
#include <string_view>

namespace blazedb {

// The SHA-256 hash of `data`, as 64 lowercase hex digits. ACL keeps only this hash of
// each password, like Redis, so the passwords themselves are never in memory for long.
std::string sha256_hex(std::string_view data);

}  // namespace blazedb
