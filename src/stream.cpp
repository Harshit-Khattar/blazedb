#include "stream.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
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

std::optional<StreamId> parse_range_id(std::string_view text, RangeEnd end) {
    constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
    // Both symbols are valid at both ends. For example, "XRANGE key + -" is an empty range.
    if (text == "-") {
        return StreamId{0, 0};
    }
    if (text == "+") {
        return StreamId{kMax, kMax};
    }

    std::optional<StreamId> id = parse_stream_id(text);
    if (id && end == RangeEnd::kEnd && text.find('-') == std::string_view::npos) {
        id->sequence = kMax;
    }
    return id;
}

std::optional<RequestedId> parse_requested_id(std::string_view text) {
    if (text == "*") {
        return RequestedId{std::nullopt, std::nullopt};
    }

    std::size_t dash = text.find('-');

    std::optional<std::uint64_t> milliseconds = parse_unsigned(text.substr(0, dash));
    if (!milliseconds) {
        return std::nullopt;
    }
    // "5" alone means 5-0. "5-*" means that the server chooses the sequence number.
    if (dash == std::string_view::npos) {
        return RequestedId{*milliseconds, 0};
    }
    if (text.substr(dash + 1) == "*") {
        return RequestedId{*milliseconds, std::nullopt};
    }

    std::optional<std::uint64_t> sequence = parse_unsigned(text.substr(dash + 1));
    if (!sequence) {
        return std::nullopt;
    }
    return RequestedId{*milliseconds, *sequence};
}

std::optional<StreamId> next_entry_id(const StreamId& last_id, const RequestedId& requested,
                                      std::uint64_t now_milliseconds) {
    constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();

    if (!requested.milliseconds) {
        // "*": the current time, with sequence 0. If the newest entry is from the same
        // millisecond or later (for example, the clock went back), we continue after it.
        if (now_milliseconds > last_id.milliseconds) {
            return StreamId{now_milliseconds, 0};
        }
        if (last_id.sequence < kMax) {
            return StreamId{last_id.milliseconds, last_id.sequence + 1};
        }
        if (last_id.milliseconds < kMax) {
            return StreamId{last_id.milliseconds + 1, 0};
        }
        return std::nullopt;
    }

    StreamId id{*requested.milliseconds, 0};

    if (requested.sequence) {
        id.sequence = *requested.sequence;
    } else if (id.milliseconds == last_id.milliseconds) {
        // The newest entry has the same milliseconds, so we take the next sequence number.
        // This also makes "0-*" on an empty stream give 0-1, because 0-0 is not valid.
        if (last_id.sequence == kMax) {
            return std::nullopt;
        }
        id.sequence = last_id.sequence + 1;
    }
    // Otherwise the milliseconds are new for this stream, and the sequence starts at 0.

    if (id <= last_id) {
        return std::nullopt;
    }
    return id;
}

std::span<const StreamEntry> Stream::range(const StreamId& first, const StreamId& last) const {
    if (last < first) {
        return {};
    }
    // lower_bound: the first entry with id >= first. upper_bound: the first entry with id > last.
    auto begin = std::ranges::lower_bound(entries, first, {}, &StreamEntry::id);
    auto end = std::ranges::upper_bound(begin, entries.end(), last, {}, &StreamEntry::id);
    return {begin, end};
}

std::span<const StreamEntry> Stream::entries_after(const StreamId& id) const {
    auto begin = std::ranges::upper_bound(entries, id, {}, &StreamEntry::id);
    return {begin, entries.end()};
}

}  // namespace blazedb
