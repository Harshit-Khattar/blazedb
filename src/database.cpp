#include "database.hpp"

#include <utility>

namespace blazedb {

void Database::set(std::string key, std::string value, std::optional<Clock::time_point> expires_at) {
    entries_.insert_or_assign(std::move(key), Entry{std::move(value), expires_at});
}

std::optional<std::string> Database::get(const std::string& key) {
    auto entry = entries_.find(key);
    if (entry == entries_.end()) {
        return std::nullopt;
    }

    // Lazy expiry: we remove an expired key when someone asks for it.
    // Real Redis also removes expired keys in the background; we can add that later.
    const std::optional<Clock::time_point>& expires_at = entry->second.expires_at;
    if (expires_at && Clock::now() >= *expires_at) {
        entries_.erase(entry);
        return std::nullopt;
    }

    return entry->second.value;
}

}  // namespace blazedb
