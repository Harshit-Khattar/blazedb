#include "database.hpp"

#include <utility>

namespace blazedb {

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

Value& Database::find_or_insert(const std::string& key, Value initial) {
    if (Value* existing = find(key)) {
        return *existing;
    }
    return entries_.insert_or_assign(key, Entry{std::move(initial), std::nullopt}).first->second.value;
}

}  // namespace blazedb
