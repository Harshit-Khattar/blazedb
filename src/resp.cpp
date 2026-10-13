#include "resp.hpp"

#include <algorithm>
#include <charconv>
#include <optional>
#include <system_error>
#include <utility>

namespace blazedb::resp {

namespace {

constexpr std::string_view kLineEnd = "\r\n";

// The same limits as real Redis. They stop one request from using unlimited memory.
constexpr long long kMaxArguments = 1024 * 1024;
constexpr long long kMaxBulkLength = 512LL * 1024 * 1024;

ParseResult incomplete() {
    return ParseResult{};
}

ParseResult failure(std::string message) {
    ParseResult result;
    result.status = ParseStatus::kError;
    result.error = std::move(message);
    return result;
}

// Returns the line that starts at `position`, without its "\r\n", and moves
// `position` past it. Returns nullopt if the "\r\n" has not arrived yet.
std::optional<std::string_view> read_line(std::string_view buffer, std::size_t& position) {
    std::size_t line_end = buffer.find(kLineEnd, position);
    if (line_end == std::string_view::npos) {
        return std::nullopt;
    }
    std::string_view line = buffer.substr(position, line_end - position);
    position = line_end + kLineEnd.size();
    return line;
}

// Parses the whole of `text` as an integer. "12" is valid. "", "1x" and "x" are not.
std::optional<long long> parse_integer(std::string_view text) {
    long long value = 0;
    const char* end = text.data() + text.size();
    auto [parsed_end, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || parsed_end != end) {
        return std::nullopt;
    }
    return value;
}

std::string unexpected_byte(char expected, std::string_view line) {
    std::string got = line.empty() ? std::string("end of line") : std::string("'") + line.front() + "'";
    return std::string("Protocol error: expected '") + expected + "', got " + got;
}

}  // namespace

ParseResult parse_command(std::string_view buffer) {
    std::size_t position = 0;

    // The header line "*<count>" says how many strings the command has.
    std::optional<std::string_view> header = read_line(buffer, position);
    if (!header) {
        return incomplete();
    }
    if (header->empty() || header->front() != '*') {
        return failure(unexpected_byte('*', *header));
    }
    std::optional<long long> count = parse_integer(header->substr(1));
    if (!count || *count < 1 || *count > kMaxArguments) {
        return failure("Protocol error: invalid multibulk length");
    }

    ParseResult result;
    // Do not reserve the full count: a client can send a large count and nothing else.
    result.arguments.reserve(static_cast<std::size_t>(std::min(*count, 16LL)));

    for (long long i = 0; i < *count; ++i) {
        // Each string is "$<length>\r\n<data>\r\n".
        std::optional<std::string_view> length_line = read_line(buffer, position);
        if (!length_line) {
            return incomplete();
        }
        if (length_line->empty() || length_line->front() != '$') {
            return failure(unexpected_byte('$', *length_line));
        }
        std::optional<long long> length = parse_integer(length_line->substr(1));
        if (!length || *length < 0 || *length > kMaxBulkLength) {
            return failure("Protocol error: invalid bulk length");
        }

        auto data_length = static_cast<std::size_t>(*length);
        if (buffer.size() - position < data_length + kLineEnd.size()) {
            return incomplete();
        }
        // We use the length, not a search for "\r\n", because the data itself can contain "\r\n".
        if (buffer.substr(position + data_length, kLineEnd.size()) != kLineEnd) {
            return failure("Protocol error: bulk string does not end with CRLF");
        }
        result.arguments.emplace_back(buffer.substr(position, data_length));
        position += data_length + kLineEnd.size();
    }

    result.status = ParseStatus::kComplete;
    result.bytes_consumed = position;
    return result;
}

std::string simple_string(std::string_view text) {
    return "+" + std::string(text) + "\r\n";
}

std::string error(std::string_view message) {
    return "-" + std::string(message) + "\r\n";
}

std::string bulk_string(std::string_view data) {
    return "$" + std::to_string(data.size()) + "\r\n" + std::string(data) + "\r\n";
}

std::string null_bulk_string() {
    return "$-1\r\n";
}

}  // namespace blazedb::resp
