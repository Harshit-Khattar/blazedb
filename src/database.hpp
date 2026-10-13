#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <unordered_map>

namespace blazedb {

// The in-memory key-value store.
class Database {
public:
    // steady_clock never jumps when the user changes the system time, so expiry
    // times stay correct.
    using Clock = std::chrono::steady_clock;

    // Stores `value` under `key`, and replaces any old value and expiry time.
    // With `expires_at`, the key disappears at that time.
    void set(std::string key, std::string value, std::optional<Clock::time_point> expires_at = std::nullopt);

    // Returns the value of `key`, or nullopt if the key does not exist or has expired.
    std::optional<std::string> get(const std::string& key);

private:
    struct Entry {
        std::string value;
        std::optional<Clock::time_point> expires_at;
    };

    std::unordered_map<std::string, Entry> entries_;
};

}  // namespace blazedb
