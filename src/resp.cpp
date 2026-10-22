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
constexpr std::size_t kMaxLineLength = 64 * 1024;

ParseResult incomplete() {
    return ParseResult{};
}

ParseResult failure(std::string message) {
    ParseResult result;
    result.status = ParseStatus::kError;
    result.error = std::move(message);
    return result;
}

enum class LineStatus { kComplete, kIncomplete, kTooLong };

// Finds the line that starts at `position`. On kComplete, `line` is the line without
// its "\r\n", and `position` moves past it. We search at most kMaxLineLength bytes,
// so a client cannot make us search a huge buffer again and again.
LineStatus read_line(std::string_view buffer, std::size_t& position, std::string_view& line) {
    std::string_view search_area = buffer.substr(position, kMaxLineLength + kLineEnd.size());
    std::size_t line_length = search_area.find(kLineEnd);
    if (line_length == std::string_view::npos) {
        return search_area.size() > kMaxLineLength ? LineStatus::kTooLong : LineStatus::kIncomplete;
    }
    line = search_area.substr(0, line_length);
    position += line_length + kLineEnd.size();
    return LineStatus::kComplete;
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

ParseResult CommandParser::parse(std::string_view buffer) {
    std::string_view line;

    // The header line "*<count>" says how many strings the command has.
    if (expected_arguments_ == 0) {
        LineStatus status = read_line(buffer, position_, line);
        if (status == LineStatus::kIncomplete) {
            return incomplete();
        }
        if (status == LineStatus::kTooLong) {
            return failure("Protocol error: too big multibulk count");
        }
        if (line.empty() || line.front() != '*') {
            return failure(unexpected_byte('*', line));
        }
        std::optional<long long> count = parse_integer(line.substr(1));
        if (!count || *count < 1 || *count > kMaxArguments) {
            return failure("Protocol error: invalid multibulk length");
        }
        expected_arguments_ = *count;
        // Do not reserve the full count: a client can send a large count and nothing else.
        arguments_.reserve(static_cast<std::size_t>(std::min(*count, 16LL)));
    }

    while (static_cast<long long>(arguments_.size()) < expected_arguments_) {
        // Each string is "$<length>\r\n<data>\r\n". We save the position only after the
        // whole string is there. Then an incomplete string is read again from its "$" line,
        // which is short.
        std::size_t position = position_;
        LineStatus status = read_line(buffer, position, line);
        if (status == LineStatus::kIncomplete) {
            return incomplete();
        }
        if (status == LineStatus::kTooLong) {
            return failure("Protocol error: too big bulk count string");
        }
        if (line.empty() || line.front() != '$') {
            return failure(unexpected_byte('$', line));
        }
        std::optional<long long> length = parse_integer(line.substr(1));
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
        arguments_.emplace_back(buffer.substr(position, data_length));
        buffered_bytes_ += data_length;
        position_ = position + data_length + kLineEnd.size();
    }

    ParseResult result;
    result.status = ParseStatus::kComplete;
    result.arguments = std::move(arguments_);
    result.bytes_consumed = position_;
    reset();
    return result;
}

void CommandParser::reset() {
    position_ = 0;
    expected_arguments_ = 0;
    arguments_ = {};
    buffered_bytes_ = 0;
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

std::string integer(long long value) {
    return ":" + std::to_string(value) + "\r\n";
}

std::string array_header(std::size_t count) {
    return "*" + std::to_string(count) + "\r\n";
}

std::string null_array() {
    return "*-1\r\n";
}

}  // namespace blazedb::resp
