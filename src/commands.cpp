#include "commands.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <optional>
#include <string_view>
#include <system_error>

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
            return resp::error("ERR value is not an integer or out of range");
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

    std::optional<std::string> value = database_.get(arguments[1]);
    if (!value) {
        return resp::null_bulk_string();
    }
    return resp::bulk_string(*value);
}

}  // namespace blazedb
