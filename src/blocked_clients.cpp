#include "blocked_clients.hpp"

#include <algorithm>

namespace blazedb {

void BlockedClients::block(ClientId client, const std::vector<std::string>& keys,
                           std::optional<Clock::time_point> deadline) {
    for (const std::string& key : keys) {
        queues_[key].push_back(client);
    }
    if (deadline) {
        deadlines_.emplace(*deadline, client);
    }
    waiters_[client] = Waiter{keys, deadline};
}

void BlockedClients::unblock(ClientId client) {
    auto waiter = waiters_.find(client);
    if (waiter == waiters_.end()) {
        return;
    }

    for (const std::string& key : waiter->second.keys) {
        auto queue = queues_.find(key);
        if (queue == queues_.end()) {
            continue;
        }
        std::erase(queue->second, client);
        if (queue->second.empty()) {
            queues_.erase(queue);
        }
    }
    if (waiter->second.deadline) {
        deadlines_.erase({*waiter->second.deadline, client});
    }
    waiters_.erase(waiter);
}

bool BlockedClients::has_waiters(const std::string& key) const {
    return queues_.contains(key);
}

std::vector<ClientId> BlockedClients::waiters(const std::string& key) const {
    auto queue = queues_.find(key);
    if (queue == queues_.end()) {
        return {};
    }
    return {queue->second.begin(), queue->second.end()};
}

std::vector<ClientId> BlockedClients::timed_out(Clock::time_point now) const {
    std::vector<ClientId> clients;
    for (const auto& [deadline, client] : deadlines_) {
        if (deadline > now) {
            break;
        }
        clients.push_back(client);
    }
    return clients;
}

std::optional<BlockedClients::Clock::time_point> BlockedClients::next_deadline() const {
    if (deadlines_.empty()) {
        return std::nullopt;
    }
    return deadlines_.begin()->first;
}

}  // namespace blazedb
