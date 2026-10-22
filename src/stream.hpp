#pragma once

#include <compare>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace blazedb {

// The ID of a stream entry, written as "<milliseconds>-<sequence>", for example
// "1526919030474-0". Usually the first part is the time when the entry was added,
// and the second part separates entries that were added in the same millisecond.
struct StreamId {
    std::uint64_t milliseconds = 0;
    std::uint64_t sequence = 0;

    // IDs compare by milliseconds first, then by sequence. "5-3" < "6-0" < "6-1".
    auto operator<=>(const StreamId&) const = default;

    std::string to_string() const;
};

// Parses "<milliseconds>-<sequence>", or only "<milliseconds>" (then the sequence is 0).
// Both parts must be unsigned decimal numbers (a "+" in front is permitted, as in Redis).
// Returns nullopt if the text is not an ID.
std::optional<StreamId> parse_stream_id(std::string_view text);

// Which end of a range an ID belongs to.
enum class RangeEnd { kStart, kEnd };

// Parses one end of an XRANGE range. An ID without a sequence ("5") covers the whole
// millisecond: it means 5-0 as the start, and 5-<largest sequence> as the end.
// "-" is the smallest possible ID, and "+" is the largest.
std::optional<StreamId> parse_range_id(std::string_view text, RangeEnd end);

// The ID that a client gives to XADD. A part is nullopt when the server must choose it:
//   "5-3" -> {5, 3}      "5" -> {5, 0}      "5-*" -> {5, nullopt}      "*" -> {nullopt, nullopt}
struct RequestedId {
    std::optional<std::uint64_t> milliseconds;
    std::optional<std::uint64_t> sequence;
};

// Parses an XADD ID. Returns nullopt if the text is not a valid ID.
std::optional<RequestedId> parse_requested_id(std::string_view text);

// Chooses the ID of a new entry, after the stream's newest ID `last_id`. For "*",
// `now_milliseconds` (the current Unix time) is the time part.
// Returns nullopt if that ID would not be greater than `last_id`.
std::optional<StreamId> next_entry_id(const StreamId& last_id, const RequestedId& requested,
                                      std::uint64_t now_milliseconds);

// The field-value pairs of one entry, in the order the client gave them.
using StreamFields = std::vector<std::pair<std::string, std::string>>;

struct StreamEntry {
    StreamId id;
    StreamFields fields;
};

// A Redis stream: an append-only log of entries, sorted by ID.
struct Stream {
    // New entries always have a larger ID than all older ones, so we only append.
    // The vector stays sorted, and a range query can use binary search.
    std::vector<StreamEntry> entries;

    // The ID of the newest entry that was ever added.
    StreamId last_id;

    // The entries with an ID from `first` to `last`, both included.
    // Binary search on the sorted vector: O(log n) to find the start and the end.
    std::span<const StreamEntry> range(const StreamId& first, const StreamId& last) const;

    // The entries with an ID greater than `id` (not included). XREAD uses it.
    std::span<const StreamEntry> entries_after(const StreamId& id) const;
};

}  // namespace blazedb
