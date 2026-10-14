#include "commands.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <charconv>
#include <chrono>
#include <optional>
#include <ranges>
#include <string_view>
#include <system_error>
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

}  // namespace

CommandExecutor::CommandExecutor(Database& database) : database_(database) {}

std::string CommandExecutor::execute(const std::vector<std::string>& arguments) {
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
    return resp::error("ERR unknown command '" + arguments.front() + "'");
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
    return resp::integer(static_cast<long long>(list->size()));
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
    return resp::integer(static_cast<long long>(list->size()));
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

}  // namespace blazedb
