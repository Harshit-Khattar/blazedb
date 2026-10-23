#pragma once

#include <optional>
#include <string>
#include <string_view>

// Small helpers that many commands share.
namespace blazedb {

// Command names and options are case-insensitive, so commands compare them in capitals.
std::string to_upper(std::string_view text);

// Parses `text` as a 64-bit integer with the same rules as Redis: an optional "-", then
// digits with no leading zero. "0" is valid, but "07", "-0", "+5" and " 5" are not.
std::optional<long long> parse_integer(std::string_view text);

// Error replies with the same text as real Redis, so clients and libraries see what
// they expect.
std::string wrong_number_of_arguments(std::string_view command);
std::string wrong_type();
std::string not_an_integer();

// Parses a timeout in milliseconds (XREAD BLOCK, WAIT), for example "0" or "1000".
// 0 means "wait forever". On success, writes the time into `milliseconds` and returns
// nullopt. On failure, returns the error reply.
std::optional<std::string> parse_block_timeout(const std::string& text, long long& milliseconds);

}  // namespace blazedb
