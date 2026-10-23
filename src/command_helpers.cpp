#include "command_helpers.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <limits>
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

std::optional<double> parse_double(std::string_view text) {
    if (text.empty() || std::isspace(static_cast<unsigned char>(text.front()))) {
        return std::nullopt;
    }
    std::string copy(text);  // strtod needs a terminating zero.
    char* end = nullptr;
    errno = 0;
    double value = std::strtod(copy.c_str(), &end);
    bool out_of_range = errno == ERANGE && (std::isinf(value) || value == 0);
    if (end != copy.c_str() + copy.size() || out_of_range || std::isnan(value)) {
        return std::nullopt;
    }
    return value;
}

std::string format_double(double value) {
    if (std::isinf(value)) {
        return value > 0 ? "inf" : "-inf";
    }
    // Like Redis: a whole number in a safe range is printed as an integer (this also
    // makes -0 print as "0"). The range is half of the long long range.
    constexpr double kSafeIntegerLimit = static_cast<double>(std::numeric_limits<long long>::max() / 2);
    if (value >= -kSafeIntegerLimit && value <= kSafeIntegerLimit) {
        auto integer = static_cast<long long>(value);
        if (static_cast<double>(integer) == value) {
            return std::to_string(integer);
        }
    }

    // to_chars gives the shortest digits that read back as the same double, for
    // example "3.01e+01". We take the digits and the exponent from it.
    char buffer[64];
    auto [end, error] = std::to_chars(std::begin(buffer), std::end(buffer), value, std::chars_format::scientific);
    std::string_view text(buffer, static_cast<std::size_t>(end - buffer));
    bool negative = text.starts_with('-');
    if (negative) {
        text.remove_prefix(1);
    }
    std::size_t e = text.find('e');
    std::string digits;
    for (char c : text.substr(0, e)) {
        if (c != '.') {
            digits += c;
        }
    }
    int exponent = std::stoi(std::string(text.substr(e + 1)));

    // The same choice as Redis's fpconv_dtoa: the value is digits x 10^k.
    int count = static_cast<int>(digits.size());
    int k = exponent - (count - 1);
    std::string result = negative ? "-" : "";
    if (k >= 0 && exponent < count + 7) {
        // A plain integer, for example 123456789012345680.
        result += digits + std::string(static_cast<std::size_t>(k), '0');
    } else if (k < 0 && (k > -7 || std::abs(exponent) < 4)) {
        // A plain decimal, for example 30.1 or 0.001.
        int integer_digits = count + k;
        if (integer_digits <= 0) {
            result += "0." + std::string(static_cast<std::size_t>(-integer_digits), '0') + digits;
        } else {
            result += digits.substr(0, static_cast<std::size_t>(integer_digits)) + "." +
                      digits.substr(static_cast<std::size_t>(integer_digits));
        }
    } else {
        // With an exponent, for example 1e+20 or 1.5e-07.
        result += digits.substr(0, 1);
        if (count > 1) {
            result += "." + digits.substr(1);
        }
        result += exponent < 0 ? "e-" : "e+";
        result += std::to_string(std::abs(exponent));
    }
    return result;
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
