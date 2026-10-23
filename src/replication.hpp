#pragma once

#include <optional>
#include <string>

#include "config.hpp"

#include <cstdint>

#include "file_descriptor.hpp"

namespace blazedb {

// The connection of a replica to its master, after a successful handshake.
struct MasterLink {
    FileDescriptor socket;
    std::string master_replication_id;  // From "+FULLRESYNC <id> <offset>".
    long long master_offset = 0;
};

// Connects to the master and does the replication handshake:
//   PING -> +PONG, REPLCONF listening-port <port> -> +OK, REPLCONF capa psync2 -> +OK,
//   PSYNC ? -1 -> +FULLRESYNC <id> <offset>
// It waits for each answer (at most a few seconds). Throws std::runtime_error on failure.
MasterLink connect_to_master(const MasterAddress& master, std::uint16_t own_port);

// The replication role and position of this server.
//
// Leader-follower replication: one server, the master, takes the writes. The replicas
// keep a copy of its data, because the master sends them every change.
class ReplicationState {
public:
    explicit ReplicationState(std::optional<MasterAddress> master);

    bool is_replica() const { return master_.has_value(); }

    // A replica: true while the connection to its master works.
    bool master_link_up() const { return master_link_up_; }
    void set_master_link_up(bool up) { master_link_up_ = up; }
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
    bool master_link_up_ = false;
};

}  // namespace blazedb
