#pragma once

#include <chrono>
#include <deque>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "sorted_set.hpp"
#include "stream.hpp"

namespace blazedb {

// A Redis list. A deque adds and removes at both ends in O(1), and it also gives
// O(1) access by index, which LRANGE needs.
using List = std::deque<std::string>;

// Each key holds exactly one type of value. Commands check the type before they use it.
using Value = std::variant<std::string, List, Stream, SortedSet>;

// The in-memory key-value store.
class Database {
public:
    // steady_clock never jumps when the user changes the system time, so expiry
    // times stay correct.
    using Clock = std::chrono::steady_clock;

    // Files and commands give expiry times as Unix time (milliseconds since 1970), but
    // the database uses Clock. These convert between them with the distance from "now".
    static Clock::time_point from_unix_milliseconds(long long unix_milliseconds);
    static long long to_unix_milliseconds(Clock::time_point time);
    static long long unix_milliseconds_now();

    // Stores `value` under `key`, and replaces any old value, type and expiry time.
    // With `expires_at`, the key disappears at that time.
    void set(std::string key, Value value, std::optional<Clock::time_point> expires_at = std::nullopt);

    // Returns the value of `key`, or nullptr if the key does not exist or has expired.
    // The pointer is valid until the next change to the database.
    Value* find(const std::string& key);

    // Returns the value of `key`. If the key does not exist, it first stores `initial` there.
    Value& find_or_insert(const std::string& key, Value initial);

    // Calls visit(key, value, expires_at) for each key that has not expired. A snapshot
    // (SAVE) uses it to write every key.
    template <typename Visitor>
    void for_each(Visitor&& visit) const {
        Clock::time_point now = Clock::now();
        for (const auto& [key, entry] : entries_) {
            if (!entry.expires_at || *entry.expires_at > now) {
                visit(key, entry.value, entry.expires_at);
            }
        }
    }

    // The names of all keys that have not expired, in no particular order.
    // It also removes the expired keys that it finds.
    std::vector<std::string> keys();

    // Removes all keys. A replica does it before it loads the master's snapshot.
    void clear() { entries_.clear(); }

    // Removes `key` and its value. Nothing happens if the key does not exist.
    void erase(const std::string& key) { entries_.erase(key); }

private:
    struct Entry {
        Value value;
        std::optional<Clock::time_point> expires_at;
    };

    std::unordered_map<std::string, Entry> entries_;
};

}  // namespace blazedb
