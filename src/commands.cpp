#include "commands.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include "resp.hpp"

namespace blazedb {

namespace {

// steady_clock keeps nanoseconds in a 64-bit integer (about 292 years).
// We refuse expiry times that could overflow it.
constexpr long long kMaxExpireMilliseconds =
    std::chrono::duration_cast<std::chrono::milliseconds>(Database::Clock::duration::max()).count() / 2;

std::string to_upper(std::string_view text) {
    std::string upper(text);
    std::transform(upper.begin(), upper.end(), upper.begin(),
                   [](unsigned char letter) { return static_cast<char>(std::toupper(letter)); });
    return upper;
}

std::optional<long long> parse_integer(std::string_view text) {
    long long value = 0;
    const char* end = text.data() + text.size();
    auto [parsed_end, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || parsed_end != end) {
        return std::nullopt;
    }
    return value;
}

// The error texts are the same as in real Redis, so clients and libraries see what they expect.
std::string wrong_number_of_arguments(std::string_view command) {
    return resp::error("ERR wrong number of arguments for '" + std::string(command) + "' command");
}

std::string wrong_type() {
    return resp::error("WRONGTYPE Operation against a key holding the wrong kind of value");
}

std::string not_an_integer() {
    return resp::error("ERR value is not an integer or out of range");
}

// Parses a BLPOP timeout in seconds, for example "0", "0.5" or "10". 0 means "wait forever".
// On success, writes the time into `seconds` and returns nullopt. On failure, returns the error reply.
std::optional<std::string> parse_timeout(const std::string& text, double& seconds) {
    // strtod also accepts leading spaces and "nan". Redis rejects them, and so do we.
    char* end = nullptr;
    errno = 0;
    double value = text.empty() || std::isspace(static_cast<unsigned char>(text.front()))
                       ? NAN
                       : std::strtod(text.c_str(), &end);
    if (std::isnan(value) || end != text.c_str() + text.size()) {
        return resp::error("ERR timeout is not a float or out of range");
    }
    if (value < 0) {
        return resp::error("ERR timeout is negative");
    }
    // "inf" and numbers that are too large for a double (ERANGE) are valid numbers, but too large.
    if (errno == ERANGE || std::isinf(value) || value * 1000 > static_cast<double>(kMaxExpireMilliseconds)) {
        return resp::error("ERR timeout is out of range");
    }
    seconds = value;
    return std::nullopt;
}

// Encodes stream entries for XRANGE and XREAD. Each entry is an array of two items:
// the ID, and an array of all fields and values: [id, [field, value, field, value ...]].
std::string encode_stream_entries(std::span<const StreamEntry> entries) {
    std::string reply = resp::array_header(entries.size());
    for (const StreamEntry& entry : entries) {
        reply += resp::array_header(2);
        reply += resp::bulk_string(entry.id.to_string());
        reply += resp::array_header(entry.fields.size() * 2);
        for (const auto& [field, value] : entry.fields) {
            reply += resp::bulk_string(field);
            reply += resp::bulk_string(value);
        }
    }
    return reply;
}

}  // namespace

CommandExecutor::CommandExecutor(Database& database) : database_(database) {}

std::optional<std::string> CommandExecutor::execute(ClientId client, const std::vector<std::string>& arguments) {
    // Command names are case-insensitive: PING, ping and PiNg are the same command.
    std::string name = to_upper(arguments.front());

    if (name == "PING") {
        return ping(arguments);
    }
    if (name == "ECHO") {
        return echo(arguments);
    }
    if (name == "SET") {
        return set(arguments);
    }
    if (name == "GET") {
        return get(arguments);
    }
    if (name == "TYPE") {
        return type(arguments);
    }
    if (name == "RPUSH") {
        return rpush(arguments);
    }
    if (name == "LRANGE") {
        return lrange(arguments);
    }
    if (name == "LPUSH") {
        return lpush(arguments);
    }
    if (name == "LLEN") {
        return llen(arguments);
    }
    if (name == "LPOP") {
        return lpop(arguments);
    }
    if (name == "BLPOP") {
        return blpop(client, arguments);
    }
    if (name == "XADD") {
        return xadd(arguments);
    }
    if (name == "XRANGE") {
        return xrange(arguments);
    }
    if (name == "XREAD") {
        return xread(arguments);
    }
    return resp::error("ERR unknown command '" + arguments.front() + "'");
}

std::vector<DeferredReply> CommandExecutor::take_unblocked_replies(Clock::time_point now) {
    std::vector<DeferredReply> replies;

    // 1. New elements: give them to the waiting clients, the longest-waiting client first.
    for (const std::string& key : std::exchange(ready_keys_, {})) {
        while (blocked_.has_waiters(key)) {
            Value* value = database_.find(key);
            List* list = value ? std::get_if<List>(value) : nullptr;
            if (!list) {
                // Another command took all the elements, or replaced the list. Keep waiting.
                break;
            }
            ClientId client = blocked_.oldest_waiter(key);
            blocked_.unblock(client);
            replies.push_back({client, pop_for_blocked_client(key, *list)});
        }
    }

    // 2. Timeouts: the clients that waited too long get a null array.
    for (ClientId client : blocked_.timed_out(now)) {
        blocked_.unblock(client);
        replies.push_back({client, resp::null_array()});
    }

    return replies;
}

std::optional<CommandHandler::Clock::time_point> CommandExecutor::next_timeout() const {
    return blocked_.next_deadline();
}

void CommandExecutor::forget_client(ClientId client) {
    blocked_.unblock(client);
}

void CommandExecutor::notify_list_push(const std::string& key) {
    if (blocked_.has_waiters(key)) {
        ready_keys_.push_back(key);
    }
}

std::string CommandExecutor::pop_for_blocked_client(const std::string& key, List& list) {
    std::string element = std::move(list.front());
    list.pop_front();
    std::vector<std::string> reply{key, std::move(element)};
    if (list.empty()) {
        database_.erase(key);
    }
    return resp::array(reply);
}

// PING [message]
std::string CommandExecutor::ping(const std::vector<std::string>& arguments) {
    if (arguments.size() == 1) {
        return resp::simple_string("PONG");
    }
    if (arguments.size() == 2) {
        return resp::bulk_string(arguments[1]);
    }
    return wrong_number_of_arguments("ping");
}

// ECHO message
std::string CommandExecutor::echo(const std::vector<std::string>& arguments) {
    if (arguments.size() != 2) {
        return wrong_number_of_arguments("echo");
    }
    return resp::bulk_string(arguments[1]);
}

// SET key value [EX seconds | PX milliseconds]
std::string CommandExecutor::set(const std::vector<std::string>& arguments) {
    if (arguments.size() < 3) {
        return wrong_number_of_arguments("set");
    }

    std::optional<Database::Clock::time_point> expires_at;

    for (std::size_t i = 3; i < arguments.size(); ++i) {
        std::string option = to_upper(arguments[i]);
        bool is_expiry_option = option == "EX" || option == "PX";
        bool has_value = i + 1 < arguments.size();
        if (!is_expiry_option || !has_value || expires_at) {
            return resp::error("ERR syntax error");
        }

        std::optional<long long> amount = parse_integer(arguments[++i]);
        if (!amount) {
            return not_an_integer();
        }

        long long limit = option == "EX" ? kMaxExpireMilliseconds / 1000 : kMaxExpireMilliseconds;
        if (*amount <= 0 || *amount > limit) {
            return resp::error("ERR invalid expire time in 'set' command");
        }

        long long milliseconds = option == "EX" ? *amount * 1000 : *amount;
        expires_at = Database::Clock::now() + std::chrono::milliseconds(milliseconds);
    }

    database_.set(arguments[1], arguments[2], expires_at);
    return resp::simple_string("OK");
}

// GET key
std::string CommandExecutor::get(const std::vector<std::string>& arguments) {
    if (arguments.size() != 2) {
        return wrong_number_of_arguments("get");
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::null_bulk_string();
    }
    auto* text = std::get_if<std::string>(value);
    if (!text) {
        return wrong_type();
    }
    return resp::bulk_string(*text);
}

// TYPE key
std::string CommandExecutor::type(const std::vector<std::string>& arguments) {
    if (arguments.size() != 2) {
        return wrong_number_of_arguments("type");
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::simple_string("none");
    }
    if (std::holds_alternative<List>(*value)) {
        return resp::simple_string("list");
    }
    if (std::holds_alternative<Stream>(*value)) {
        return resp::simple_string("stream");
    }
    return resp::simple_string("string");
}

// RPUSH key element [element ...]
std::string CommandExecutor::rpush(const std::vector<std::string>& arguments) {
    if (arguments.size() < 3) {
        return wrong_number_of_arguments("rpush");
    }

    // RPUSH creates the list if the key does not exist.
    auto* list = std::get_if<List>(&database_.find_or_insert(arguments[1], List{}));
    if (!list) {
        return wrong_type();
    }

    list->insert(list->end(), arguments.begin() + 2, arguments.end());
    auto length = static_cast<long long>(list->size());
    notify_list_push(arguments[1]);
    return resp::integer(length);
}

// LRANGE key start stop
std::string CommandExecutor::lrange(const std::vector<std::string>& arguments) {
    if (arguments.size() != 4) {
        return wrong_number_of_arguments("lrange");
    }

    std::optional<long long> start = parse_integer(arguments[2]);
    std::optional<long long> stop = parse_integer(arguments[3]);
    if (!start || !stop) {
        return not_an_integer();
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::array(List{});
    }
    auto* list = std::get_if<List>(value);
    if (!list) {
        return wrong_type();
    }

    // A negative index counts from the end: -1 is the last element. After that,
    // we limit both indexes to the list. Both indexes are inclusive.
    auto length = static_cast<long long>(list->size());
    long long first = *start < 0 ? std::max(length + *start, 0LL) : *start;
    long long last = *stop < 0 ? length + *stop : std::min(*stop, length - 1);
    if (first > last || first >= length) {
        return resp::array(List{});
    }

    return resp::array(std::ranges::subrange(list->begin() + first, list->begin() + last + 1));
}

// LPUSH key element [element ...]
std::string CommandExecutor::lpush(const std::vector<std::string>& arguments) {
    if (arguments.size() < 3) {
        return wrong_number_of_arguments("lpush");
    }

    auto* list = std::get_if<List>(&database_.find_or_insert(arguments[1], List{}));
    if (!list) {
        return wrong_type();
    }

    // Redis adds the elements one at a time at the front, so "LPUSH key a b c"
    // makes the list [c, b, a].
    for (auto element = arguments.begin() + 2; element != arguments.end(); ++element) {
        list->push_front(*element);
    }
    auto length = static_cast<long long>(list->size());
    notify_list_push(arguments[1]);
    return resp::integer(length);
}

// LLEN key
std::string CommandExecutor::llen(const std::vector<std::string>& arguments) {
    if (arguments.size() != 2) {
        return wrong_number_of_arguments("llen");
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::integer(0);
    }
    auto* list = std::get_if<List>(value);
    if (!list) {
        return wrong_type();
    }
    return resp::integer(static_cast<long long>(list->size()));
}

// LPOP key [count]
// Without count: returns one element. With count: returns an array of up to count elements.
std::string CommandExecutor::lpop(const std::vector<std::string>& arguments) {
    if (arguments.size() != 2 && arguments.size() != 3) {
        return wrong_number_of_arguments("lpop");
    }

    bool has_count = arguments.size() == 3;
    long long count = 1;
    if (has_count) {
        // Redis uses this one message for a negative count and for a count that is not a number.
        std::optional<long long> parsed = parse_integer(arguments[2]);
        if (!parsed || *parsed < 0) {
            return resp::error("ERR value is out of range, must be positive");
        }
        count = *parsed;
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        return has_count ? resp::null_array() : resp::null_bulk_string();
    }
    auto* list = std::get_if<List>(value);
    if (!list) {
        return wrong_type();
    }

    auto take = static_cast<std::size_t>(std::min(count, static_cast<long long>(list->size())));
    List popped(std::make_move_iterator(list->begin()), std::make_move_iterator(list->begin() + take));
    list->erase(list->begin(), list->begin() + take);

    // Redis never keeps an empty list: the key disappears with its last element.
    if (list->empty()) {
        database_.erase(arguments[1]);
    }

    if (!has_count) {
        return resp::bulk_string(popped.front());
    }
    return resp::array(popped);
}

// BLPOP key [key ...] timeout
// Like LPOP, but if all the lists are empty, the client waits until another client
// pushes an element, or until the timeout ends.
std::optional<std::string> CommandExecutor::blpop(ClientId client, const std::vector<std::string>& arguments) {
    if (arguments.size() < 3) {
        return wrong_number_of_arguments("blpop");
    }

    double timeout_seconds = 0;
    if (std::optional<std::string> error = parse_timeout(arguments.back(), timeout_seconds)) {
        return error;
    }

    std::vector<std::string> keys(arguments.begin() + 1, arguments.end() - 1);

    // If one of the lists has an element now, BLPOP works like LPOP and does not wait.
    // Redis checks the keys in the given order.
    for (const std::string& key : keys) {
        Value* value = database_.find(key);
        if (!value) {
            continue;
        }
        auto* list = std::get_if<List>(value);
        if (!list) {
            return wrong_type();
        }
        return pop_for_blocked_client(key, *list);
    }

    std::optional<Clock::time_point> deadline;
    if (timeout_seconds > 0) {
        deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                      std::chrono::duration<double>(timeout_seconds));
    }
    blocked_.block(client, keys, deadline);
    return std::nullopt;
}

// XADD key id field value [field value ...]
// Adds one entry to the stream at `key`, and makes the stream if it does not exist.
// The ID can be explicit ("5-3"), or the server can choose the sequence number ("5-*"),
// or the full ID from the current time ("*").
std::string CommandExecutor::xadd(const std::vector<std::string>& arguments) {
    // The key, the ID, and at least one field-value pair.
    if (arguments.size() < 5) {
        return wrong_number_of_arguments("xadd");
    }

    // Redis checks the ID before it checks that the fields come in pairs.
    std::optional<RequestedId> requested = parse_requested_id(arguments[2]);
    if (!requested) {
        return resp::error("ERR Invalid stream ID specified as stream command argument");
    }
    if ((arguments.size() - 3) % 2 != 0) {
        return wrong_number_of_arguments("xadd");
    }
    // An explicit 0-0 is never valid. We check it before we look at the key, so that
    // a failed XADD does not make an empty stream.
    if (requested->milliseconds == 0 && requested->sequence == 0) {
        return resp::error("ERR The ID specified in XADD must be greater than 0-0");
    }

    auto* stream = std::get_if<Stream>(&database_.find_or_insert(arguments[1], Stream{}));
    if (!stream) {
        return wrong_type();
    }

    constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
    if (stream->last_id == StreamId{kMax, kMax}) {
        return resp::error("ERR The stream has exhausted the last possible ID, unable to add more items");
    }

    // IDs only grow. This keeps the entries sorted, and readers can continue
    // from the last ID that they saw.
    // "*" uses the Unix time (system_clock), not steady_clock, because the ID is a real
    // date and time that clients can read.
    auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch());
    std::optional<StreamId> id =
        next_entry_id(stream->last_id, *requested, static_cast<std::uint64_t>(now.count()));
    if (!id) {
        return resp::error("ERR The ID specified in XADD is equal or smaller than the target stream top item");
    }

    StreamFields fields;
    for (std::size_t i = 3; i < arguments.size(); i += 2) {
        fields.emplace_back(arguments[i], arguments[i + 1]);
    }
    stream->entries.push_back(StreamEntry{*id, std::move(fields)});
    stream->last_id = *id;

    return resp::bulk_string(id->to_string());
}

// XRANGE key start end
// Returns the entries with an ID from `start` to `end`, both included, oldest first.
// "-" as the start means the first entry, and "+" as the end means the last entry.
std::string CommandExecutor::xrange(const std::vector<std::string>& arguments) {
    if (arguments.size() < 4) {
        return wrong_number_of_arguments("xrange");
    }

    std::optional<StreamId> start = parse_range_id(arguments[2], RangeEnd::kStart);
    std::optional<StreamId> end = parse_range_id(arguments[3], RangeEnd::kEnd);
    if (!start || !end) {
        return resp::error("ERR Invalid stream ID specified as stream command argument");
    }
    // Redis also has the COUNT option here. We do not support it yet.
    if (arguments.size() > 4) {
        return resp::error("ERR syntax error");
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::array_header(0);
    }
    auto* stream = std::get_if<Stream>(value);
    if (!stream) {
        return wrong_type();
    }

    return encode_stream_entries(stream->range(*start, *end));
}

// XREAD STREAMS key [key ...] id [id ...]
// For each stream, returns the entries with an ID greater than the given ID.
// The keys come first, and then one ID for each key, in the same order.
std::string CommandExecutor::xread(const std::vector<std::string>& arguments) {
    if (arguments.size() < 4) {
        return wrong_number_of_arguments("xread");
    }

    // Find the STREAMS keyword. Everything after it is the keys and the IDs.
    std::size_t first_key = 0;
    for (std::size_t i = 1; i < arguments.size(); ++i) {
        if (to_upper(arguments[i]) == "STREAMS") {
            first_key = i + 1;
            break;
        }
        return resp::error("ERR syntax error");
    }
    if (first_key == 0) {
        return resp::error("ERR syntax error");
    }
    if ((arguments.size() - first_key) % 2 != 0) {
        // The same text as Redis 8, which also accepts "+" as an ID. We do not support "+" yet.
        return resp::error(
            "ERR Unbalanced 'xread' list of streams: for each stream key an ID, '+', or '$' must be specified.");
    }
    std::size_t stream_count = (arguments.size() - first_key) / 2;

    std::vector<StreamRead> reads;
    for (std::size_t i = 0; i < stream_count; ++i) {
        const std::string& key = arguments[first_key + i];
        const std::string& id_text = arguments[first_key + stream_count + i];

        Value* value = database_.find(key);
        if (value && !std::holds_alternative<Stream>(*value)) {
            return wrong_type();
        }
        std::optional<StreamId> after = parse_stream_id(id_text);
        if (!after) {
            return resp::error("ERR Invalid stream ID specified as stream command argument");
        }
        reads.push_back({key, *after});
    }

    // No new entries in any stream: the reply is a null array.
    return read_streams(reads).value_or(resp::null_array());
}

std::optional<std::string> CommandExecutor::read_streams(const std::vector<StreamRead>& reads) {
    // The reply has one item for each stream with new entries: [key, [entry, entry, ...]].
    // Streams with no new entries are not in the reply.
    std::string streams;
    std::size_t streams_with_entries = 0;

    for (const StreamRead& read : reads) {
        Value* value = database_.find(read.key);
        const Stream* stream = value ? std::get_if<Stream>(value) : nullptr;
        if (!stream) {
            continue;
        }
        std::span<const StreamEntry> entries = stream->entries_after(read.after);
        if (entries.empty()) {
            continue;
        }
        streams += resp::array_header(2);
        streams += resp::bulk_string(read.key);
        streams += encode_stream_entries(entries);
        ++streams_with_entries;
    }

    if (streams_with_entries == 0) {
        return std::nullopt;
    }
    return resp::array_header(streams_with_entries) + streams;
}

}  // namespace blazedb
