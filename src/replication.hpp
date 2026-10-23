#pragma once

#include <optional>
#include <string>

#include "config.hpp"

namespace blazedb {

// The replication role and position of this server.
//
// Leader-follower replication: one server, the master, takes the writes. The replicas
// keep a copy of its data, because the master sends them every change.
class ReplicationState {
public:
    explicit ReplicationState(std::optional<MasterAddress> master);

    bool is_replica() const { return master_.has_value(); }
    const std::optional<MasterAddress>& master() const { return master_; }

    // A random 40-character ID for this run of the server. A new start makes a new ID,
    // because the data history is not the same any more.
    const std::string& replication_id() const { return replication_id_; }

    // How many bytes of commands this server has sent to its replicas.
    long long offset() const { return offset_; }

private:
    std::optional<MasterAddress> master_;
    std::string replication_id_;
    long long offset_ = 0;
};

}  // namespace blazedb
