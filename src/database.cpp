#include "database.hpp"

#include <algorithm>
#include <utility>

namespace blazedb {

namespace {

// steady_clock counts nanoseconds in 64 bits, so it reaches only about 292 years from
// the boot. A Unix time far in the future is limited to about 100 years from now, which
// in practice means "never expires".
constexpr long long kMaxDistanceMilliseconds = 100LL * 365 * 24 * 60 * 60 * 1000;

}  // namespace

long long Database::unix_milliseconds_now() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

Database::Clock::time_point Database::from_unix_milliseconds(long long unix_milliseconds) {
    long long distance = std::clamp(unix_milliseconds - unix_milliseconds_now(), -kMaxDistanceMilliseconds,
                                    kMaxDistanceMilliseconds);
    return Clock::now() + std::chrono::milliseconds(distance);
}

long long Database::to_unix_milliseconds(Clock::time_point time) {
    auto distance = std::chrono::duration_cast<std::chrono::milliseconds>(time - Clock::now());
    return unix_milliseconds_now() + distance.count();
}

void Database::set(std::string key, Value value, std::optional<Clock::time_point> expires_at) {
    entries_.insert_or_assign(std::move(key), Entry{std::move(value), expires_at});
}

Value* Database::find(const std::string& key) {
    auto entry = entries_.find(key);
    if (entry == entries_.end()) {
        return nullptr;
    }

    // Lazy expiry: we remove an expired key when someone asks for it.
    // Real Redis also removes expired keys in the background; we can add that later.
    const std::optional<Clock::time_point>& expires_at = entry->second.expires_at;
    if (expires_at && Clock::now() >= *expires_at) {
        entries_.erase(entry);
        return nullptr;
    }

    return &entry->second.value;
}

std::vector<std::string> Database::keys() {
    std::vector<std::string> names;
    names.reserve(entries_.size());
    Clock::time_point now = Clock::now();

    for (auto entry = entries_.begin(); entry != entries_.end();) {
        const std::optional<Clock::time_point>& expires_at = entry->second.expires_at;
        if (expires_at && now >= *expires_at) {
            entry = entries_.erase(entry);
            continue;
        }
        names.push_back(entry->first);
        ++entry;
    }
    return names;
}

Value& Database::find_or_insert(const std::string& key, Value initial) {
    if (Value* existing = find(key)) {
        return *existing;
    }
    return entries_.insert_or_assign(key, Entry{std::move(initial), std::nullopt}).first->second.value;
}

}  // namespace blazedb
