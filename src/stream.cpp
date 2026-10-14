#include "stream.hpp"

#include <charconv>
#include <system_error>

namespace blazedb {

namespace {

// Parses the whole of `text` as an unsigned decimal number. Like Redis, we accept
// one "+" in front. A "-", spaces and empty text are not valid.
std::optional<std::uint64_t> parse_unsigned(std::string_view text) {
    if (text.starts_with('+')) {
        text.remove_prefix(1);
    }
    if (text.empty() || text.front() < '0' || text.front() > '9') {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    const char* end = text.data() + text.size();
    auto [parsed_end, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || parsed_end != end) {
        return std::nullopt;
    }
    return value;
}

}  // namespace

std::string StreamId::to_string() const {
    return std::to_string(milliseconds) + "-" + std::to_string(sequence);
}

std::optional<StreamId> parse_stream_id(std::string_view text) {
    std::size_t dash = text.find('-');

    std::optional<std::uint64_t> milliseconds = parse_unsigned(text.substr(0, dash));
    if (!milliseconds) {
        return std::nullopt;
    }
    if (dash == std::string_view::npos) {
        return StreamId{*milliseconds, 0};
    }

    std::optional<std::uint64_t> sequence = parse_unsigned(text.substr(dash + 1));
    if (!sequence) {
        return std::nullopt;
    }
    return StreamId{*milliseconds, *sequence};
}

}  // namespace blazedb
