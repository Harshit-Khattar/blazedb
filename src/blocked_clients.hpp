#pragma once

#include <chrono>
#include <deque>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "command_handler.hpp"

namespace blazedb {

// Keeps track of the clients that wait in a blocking command (BLPOP, XREAD BLOCK): which keys each client waits for,
// in which order the clients started to wait, and when each one times out.
class BlockedClients {
public:
    using Clock = std::chrono::steady_clock;

    // Makes `client` wait for an element in any of `keys`. Without a deadline, it waits forever.
    void block(ClientId client, const std::vector<std::string>& keys, std::optional<Clock::time_point> deadline);

    // Ends the wait of `client` on all its keys. Nothing happens if it does not wait.
    void unblock(ClientId client);

    bool has_waiters(const std::string& key) const;

    // The client that has waited longest for `key`. Call only if has_waiters(key) is true.
    ClientId oldest_waiter(const std::string& key) const { return queues_.at(key).front(); }

    // All the clients that wait for `key`, the longest-waiting first. It is a copy, so the
    // caller can unblock clients while it goes through the result.
    std::vector<ClientId> waiters(const std::string& key) const;

    // The clients whose deadline is at or before `now`.
    std::vector<ClientId> timed_out(Clock::time_point now) const;

    std::optional<Clock::time_point> next_deadline() const;

private:
    struct Waiter {
        std::vector<std::string> keys;
        std::optional<Clock::time_point> deadline;
    };

    std::unordered_map<ClientId, Waiter> waiters_;

    // For each key, the waiting clients, in the order in which they started to wait.
    // Redis gives a new element to the client that has waited longest.
    std::unordered_map<std::string, std::deque<ClientId>> queues_;

    // All deadlines, sorted by time, so the earliest one is always first.
    std::set<std::pair<Clock::time_point, ClientId>> deadlines_;
};

}  // namespace blazedb
