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

// Reads commands from one client. Clients send each command as an array of bulk
// strings. For example, ECHO hey is "*2\r\n$4\r\nECHO\r\n$3\r\nhey\r\n".
//
// A large command can arrive in many small pieces. The parser remembers how far it
// got, so each new piece costs only the new bytes and not the whole command again.
class CommandParser {
public:
    // Parses the next command. `buffer` must start at the first byte of the command,
    // and between calls it can only grow at its end. After kComplete, the caller
    // removes `bytes_consumed` bytes from the front of the buffer.
    ParseResult parse(std::string_view buffer);

    // Bytes of the current, unfinished command that the parser holds as copies.
    // They are in addition to the bytes in the input buffer, so memory limits must count them.
    std::size_t buffered_bytes() const { return buffered_bytes_; }

private:
    void reset();

    std::size_t position_ = 0;            // Where the next unread part of the command starts.
    long long expected_arguments_ = 0;    // From the "*<count>" header. 0 = header not read yet.
    std::vector<std::string> arguments_;  // The strings of the current command, parsed so far.
    std::size_t buffered_bytes_ = 0;      // Total size of `arguments_`.
};

// Reply encoders.
std::string simple_string(std::string_view text);  // +OK\r\n
std::string error(std::string_view message);       // -ERR something\r\n
std::string bulk_string(std::string_view data);    // $3\r\nhey\r\n
std::string null_bulk_string();                    // $-1\r\n  (the "nil" reply)
std::string integer(long long value);              // :5\r\n
std::string null_array();                          // *-1\r\n  (a "nil" where an array is expected)

// The start of an array with `count` items: *<count>\r\n. The items follow it. We use
// it for nested arrays, where each item is itself an array.
std::string array_header(std::size_t count);

// An array of bulk strings, for example ["a", "b"] is *2\r\n$1\r\na\r\n$1\r\nb\r\n.
template <typename Strings>
std::string array(const Strings& items) {
    std::string reply = array_header(items.size());
    for (const auto& item : items) {
        reply += bulk_string(item);
    }
    return reply;
}

}  // namespace blazedb::resp
