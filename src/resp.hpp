#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

// RESP (REdis Serialization Protocol) is the text format that Redis clients and
// servers use. This file reads client commands and writes server replies.
namespace blazedb::resp {

enum class ParseStatus {
    kComplete,    // One full command was parsed.
    kIncomplete,  // The buffer ends in the middle of a command. Wait for more bytes.
    kError,       // The bytes are not valid RESP.
};

struct ParseResult {
    ParseStatus status = ParseStatus::kIncomplete;
    std::vector<std::string> arguments;  // kComplete: the command name, then its arguments.
    std::size_t bytes_consumed = 0;      // kComplete: how many bytes of the buffer the command used.
    std::string error;                   // kError: what is wrong, for the reply to the client.
};

// Parses one command from the start of `buffer`. Clients send each command as an
// array of bulk strings. For example, ECHO hey is "*2\r\n$4\r\nECHO\r\n$3\r\nhey\r\n".
ParseResult parse_command(std::string_view buffer);

// Reply encoders.
std::string simple_string(std::string_view text);  // +OK\r\n
std::string error(std::string_view message);       // -ERR something\r\n
std::string bulk_string(std::string_view data);    // $3\r\nhey\r\n
std::string null_bulk_string();                    // $-1\r\n  (the "nil" reply)

}  // namespace blazedb::resp
