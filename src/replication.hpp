#pragma once

#include <optional>
#include <string>

#include "config.hpp"

#include <cstdint>
#include <map>
#include <unordered_map>

#include "command_handler.hpp"
#include "file_descriptor.hpp"

namespace blazedb {

// The connection of a replica to its master, after a successful handshake.
struct MasterLink {
    FileDescriptor socket;
    std::string master_replication_id;  // From "+FULLRESYNC <id> <offset>".
    long long master_offset = 0;
    std::string snapshot;  // The RDB file that the master sent after FULLRESYNC.
    std::string received;  // Bytes after the snapshot: the first commands of the stream.
};

// Connects to the master and does the replication handshake:
//   PING -> +PONG, REPLCONF listening-port <port> -> +OK, REPLCONF capa psync2 -> +OK,
//   PSYNC ? -1 -> +FULLRESYNC <id> <offset>
// Then it reads the RDB snapshot. It waits for each answer (at most a few seconds).
// Throws std::runtime_error on failure.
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

    // A master: how many bytes of commands it has sent to its replicas.
    // A replica: how many bytes of commands it has processed from its master.
    long long offset() const { return offset_; }
    void add_to_offset(long long bytes) { offset_ += bytes; }

    // A replica: after the handshake, it takes over the master's ID and offset.
    void start_following(std::string master_replication_id, long long master_offset);

    // A master: the replicas that finished the handshake, with the port that each one
    // gave in REPLCONF listening-port (only for INFO).
    void add_replica(ClientId client);
    void remove_replica(ClientId client) { replicas_.erase(client); }
    bool is_replica_connection(ClientId client) const { return replicas_.contains(client); }
    std::size_t replica_count() const { return replicas_.size(); }

    // A master: REPLCONF listening-port arrives before PSYNC, so we keep it until then.
    void remember_listening_port(ClientId client, std::string port) { listening_ports_[client] = std::move(port); }
    void forget_client(ClientId client);

    struct Replica {
        std::string listening_port;
        // The replica's position in the stream of commands, from its last REPLCONF ACK.
        long long acknowledged_offset = 0;
    };

    // A master: a replica reported (REPLCONF ACK) that it has processed this many bytes.
    void record_acknowledgement(ClientId client, long long offset);

    // A master: how many replicas have confirmed that they processed `offset` bytes.
    std::size_t replicas_at(long long offset) const;
    const std::map<ClientId, Replica>& replicas() const { return replicas_; }

private:
    std::optional<MasterAddress> master_;
    std::string replication_id_;
    long long offset_ = 0;
    bool master_link_up_ = false;

    std::map<ClientId, Replica> replicas_;  // Sorted, so INFO lists them in a fixed order.
    std::unordered_map<ClientId, std::string> listening_ports_;
};

}  // namespace blazedb
