#include "command_helpers.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <system_error>

#include "resp.hpp"

namespace blazedb {

std::string to_upper(std::string_view text) {
    std::string upper(text);
    std::transform(upper.begin(), upper.end(), upper.begin(),
                   [](unsigned char letter) { return static_cast<char>(std::toupper(letter)); });
    return upper;
}

std::optional<long long> parse_integer(std::string_view text) {
    std::string_view digits = text.starts_with('-') ? text.substr(1) : text;
    if (digits.empty() || (digits.front() == '0' && text.size() > 1)) {
        return std::nullopt;
    }
    long long value = 0;
    const char* end = text.data() + text.size();
    auto [parsed_end, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || parsed_end != end) {
        return std::nullopt;
    }
    return value;
}

std::string wrong_number_of_arguments(std::string_view command) {
    return resp::error("ERR wrong number of arguments for '" + std::string(command) + "' command");
}

std::string wrong_type() {
    return resp::error("WRONGTYPE Operation against a key holding the wrong kind of value");
}

std::string not_an_integer() {
    return resp::error("ERR value is not an integer or out of range");
}

// The longest timeout. steady_clock keeps nanoseconds in 64 bits, so we refuse times
// that could overflow it.
constexpr long long kMaxTimeoutMilliseconds =
    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::duration::max()).count() / 2;

std::optional<std::string> parse_block_timeout(const std::string& text, long long& milliseconds) {
    std::optional<long long> value = parse_integer(text);
    if (!value) {
        return resp::error("ERR timeout is not an integer or out of range");
    }
    if (*value < 0) {
        return resp::error("ERR timeout is negative");
    }
    if (*value > kMaxTimeoutMilliseconds) {
        return resp::error("ERR timeout is out of range");
    }
    milliseconds = *value;
    return std::nullopt;
}

}  // namespace blazedb
