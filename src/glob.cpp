#include "glob.hpp"

#include <cctype>
#include <cstddef>
#include <utility>

namespace blazedb {

namespace {

bool same_character(char a, char b, bool ignore_case) {
    if (ignore_case) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    }
    return a == b;
}

// Matches the pattern item at `position` (anything except '*') against one character.
// On return, `next` is the position after the item.
bool match_item(std::string_view pattern, std::size_t position, char character, bool ignore_case,
                std::size_t& next) {
    char item = pattern[position];

    if (item == '?') {
        next = position + 1;
        return true;
    }
    if (item == '\\' && position + 1 < pattern.size()) {
        next = position + 2;
        return same_character(pattern[position + 1], character, ignore_case);
    }
    if (item == '[') {
        std::size_t i = position + 1;
        bool negated = i < pattern.size() && pattern[i] == '^';
        if (negated) {
            ++i;
        }
        bool found = false;
        while (i < pattern.size() && pattern[i] != ']') {
            if (pattern[i] == '\\' && i + 1 < pattern.size()) {
                found = found || same_character(pattern[i + 1], character, ignore_case);
                i += 2;
            } else if (i + 2 < pattern.size() && pattern[i + 1] == '-' && pattern[i + 2] != ']') {
                char low = pattern[i];
                char high = pattern[i + 2];
                if (low > high) {
                    std::swap(low, high);
                }
                char value = character;
                if (ignore_case) {
                    value = static_cast<char>(std::tolower(static_cast<unsigned char>(value)));
                    low = static_cast<char>(std::tolower(static_cast<unsigned char>(low)));
                    high = static_cast<char>(std::tolower(static_cast<unsigned char>(high)));
                }
                found = found || (low <= value && value <= high);
                i += 3;
            } else {
                found = found || same_character(pattern[i], character, ignore_case);
                ++i;
            }
        }
        // Like Redis, a missing ']' ends the set at the end of the pattern.
        next = i < pattern.size() ? i + 1 : i;
        return found != negated;
    }

    next = position + 1;
    return same_character(item, character, ignore_case);
}

}  // namespace

bool glob_match(std::string_view pattern, std::string_view text, bool ignore_case) {
    std::size_t p = 0;
    std::size_t t = 0;

    // When a match fails after a '*', we go back and let the '*' take one more character.
    // Only the last '*' needs to be remembered, so this is O(pattern x text) at most,
    // never exponential.
    constexpr std::size_t kNoStar = std::string_view::npos;
    std::size_t after_star = kNoStar;
    std::size_t star_text = 0;

    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            after_star = ++p;
            star_text = t;
            continue;
        }
        std::size_t next = 0;
        if (p < pattern.size() && match_item(pattern, p, text[t], ignore_case, next)) {
            p = next;
            ++t;
            continue;
        }
        if (after_star == kNoStar) {
            return false;
        }
        p = after_star;
        t = ++star_text;
    }

    while (p < pattern.size() && pattern[p] == '*') {
        ++p;
    }
    return p == pattern.size();
}

}  // namespace blazedb
