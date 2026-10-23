#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "access_control.hpp"
#include "aof.hpp"
#include "blocked_clients.hpp"
#include "command_handler.hpp"
#include "config.hpp"
#include "database.hpp"
#include "replication.hpp"

namespace blazedb {

// Runs Redis commands against the database and makes their RESP replies.
class CommandExecutor : public CommandHandler {
public:
    CommandExecutor(Database& database, const Config& config);

    // `arguments[0]` is the command name (any letter case).
    std::optional<std::string> execute(ClientId client, const std::vector<std::string>& arguments) override;
    std::vector<DeferredReply> take_unblocked_replies(Clock::time_point now) override;
    std::vector<DeferredReply> take_outgoing() override;
    void count_processed_bytes(ClientId client, std::size_t bytes) override;

    // From now on, every command that changes data is also written to `log`.
    // Without a log (the default), nothing is written.
    void set_append_only_file(aof::Writer* log) { append_only_file_ = log; }

    ReplicationState& replication() { return replication_; }

    // A replica: `client` is the connection to the master. Its commands run, but get no
    // reply, except REPLCONF GETACK.
    void set_master_link(ClientId client) { master_link_ = client; }
    std::optional<Clock::time_point> next_timeout() const override;
    void add_client(ClientId client) override;
    void forget_client(ClientId client) override;

private:
    // One stream in an XREAD command: read the entries of `key` with an ID after `after`.
    struct StreamRead {
        std::string key;
        StreamId after;
    };

    // Queues the command if the client is in a transaction, or else runs it now.
    std::optional<std::string> queue_or_run(ClientId client, const std::string& name,
                                            const std::vector<std::string>& arguments);

    // Runs one command now. `name` is the command name in capital letters.
    std::optional<std::string> run_command(ClientId client, const std::string& name,
                                           const std::vector<std::string>& arguments);

    std::string multi(ClientId client, const std::vector<std::string>& arguments);
    std::string exec(ClientId client, const std::vector<std::string>& arguments);
    std::string discard(ClientId client, const std::vector<std::string>& arguments);
    std::string watch(ClientId client, const std::vector<std::string>& arguments);
    std::string unwatch(ClientId client, const std::vector<std::string>& arguments);

    // Removes all the keys that `client` watches.
    void unwatch_all(ClientId client);

    // True if a key that `client` watches changed since WATCH.
    bool watched_keys_changed(ClientId client);

    // Records a command that changed data, in a form that gives the same result when it
    // runs again later, for example at startup from the AOF file. Redis calls this
    // "propagation". Examples: SET ... PX 100 is recorded as SET ... PXAT <Unix time>,
    // and XADD with "*" is recorded with the ID that it got.
    void propagate(std::vector<std::string> command);

    // Writes the recorded commands to the AOF file, and empties the record.
    void flush_propagated();

    // Call after a command changed `key`. Every client that watches the key is marked,
    // so that its next EXEC fails. Redis calls this signalModifiedKey().
    void touch(const std::string& key);

    std::string ping(const std::vector<std::string>& arguments);
    std::string echo(const std::vector<std::string>& arguments);
    std::string set(const std::vector<std::string>& arguments);
    std::string get(const std::vector<std::string>& arguments);
    std::string type(const std::vector<std::string>& arguments);
    std::string keys(const std::vector<std::string>& arguments);
    std::string config(const std::vector<std::string>& arguments);
    std::string info(const std::vector<std::string>& arguments);
    std::string save(const std::vector<std::string>& arguments);
    std::string bgsave(const std::vector<std::string>& arguments);

    // Collects the BGSAVE child process when it has finished, and logs the result.
    void check_background_save();
    std::string replconf(ClientId client, const std::vector<std::string>& arguments);
    std::string psync(ClientId client, const std::vector<std::string>& arguments);
    std::optional<std::string> wait(ClientId client, const std::vector<std::string>& arguments);

    // A master: sends bytes to every replica, and counts them in the offset.
    void send_to_replicas(const std::string& bytes);

    // The WAIT clients that can stop waiting now: enough confirmations, or a timeout.
    void take_finished_waits(Clock::time_point now, std::vector<DeferredReply>& replies);
    std::string incr(const std::vector<std::string>& arguments);
    std::string rpush(const std::vector<std::string>& arguments);
    std::string lrange(const std::vector<std::string>& arguments);
    std::string lpush(const std::vector<std::string>& arguments);
    std::string llen(const std::vector<std::string>& arguments);
    std::string lpop(const std::vector<std::string>& arguments);
    std::optional<std::string> blpop(ClientId client, const std::vector<std::string>& arguments);
    std::string xadd(const std::vector<std::string>& arguments);
    std::string zadd(const std::vector<std::string>& arguments);
    std::string zrank(const std::vector<std::string>& arguments);
    std::string zrange(const std::vector<std::string>& arguments);
    std::string zcard(const std::vector<std::string>& arguments);
    std::string zscore(const std::vector<std::string>& arguments);
    std::string zrem(const std::vector<std::string>& arguments);
    std::string acl(ClientId client, const std::vector<std::string>& arguments);
    std::string auth(ClientId client, const std::vector<std::string>& arguments);
    std::string geoadd(const std::vector<std::string>& arguments);
    std::string geopos(const std::vector<std::string>& arguments);
    std::string geodist(const std::vector<std::string>& arguments);
    std::string geosearch(const std::vector<std::string>& arguments);
    std::string xrange(const std::vector<std::string>& arguments);
    std::optional<std::string> xread(ClientId client, const std::vector<std::string>& arguments);

    // The XREAD reply for `reads`, or nullopt if no stream has new entries.
    std::optional<std::string> read_streams(const std::vector<StreamRead>& reads);

    // Call after an element was added to the list at `key`, so that a waiting client can take it.
    void notify_list_push(const std::string& key);

    // Call after an entry was added to the stream at `key`, so that waiting readers get it.
    void notify_stream_add(const std::string& key);

    // Removes the first element of the list at `key` and returns the BLPOP reply [key, element].
    std::string pop_for_blocked_client(const std::string& key, List& list);

    Database& database_;
    const Config& config_;
    ReplicationState replication_;

    // The two kinds of waiting are separate. BLPOP gives each element to ONE client.
    // XREAD does not remove entries, so a new entry wakes ALL the readers of the stream.
    BlockedClients list_waiters_;
    BlockedClients stream_waiters_;

    // What each waiting XREAD client wants to read, so that we can make its reply later.
    std::unordered_map<ClientId, std::vector<StreamRead>> blocked_reads_;

    // An open transaction: the commands that wait for EXEC.
    struct Transaction {
        std::vector<std::vector<std::string>> commands;
        // Memory that the queue uses. It has a limit, because queued commands are no
        // longer in the input buffer, where the server's memory limit counts them.
        std::size_t bytes = 0;
        // True after a command could not be queued. Then EXEC runs nothing.
        bool failed = false;
    };

    // Clients that sent MULTI and not yet EXEC. Each client has its own queue, so many
    // transactions can be open at the same time.
    std::unordered_map<ClientId, Transaction> transactions_;

    // The keys that one client watches (WATCH), for optimistic locking.
    struct WatchState {
        // Each watched key, and whether it existed when the client watched it.
        std::unordered_map<std::string, bool> existed;
        // True after a command changed one of the keys. Then EXEC runs nothing.
        bool modified = false;
    };

    std::unordered_map<ClientId, WatchState> watches_;

    // The other direction: for each watched key, the clients that watch it. A write to
    // a key must find its watchers quickly, without a search through all clients.
    std::unordered_map<std::string, std::unordered_set<ClientId>> watchers_;

    // Users and passwords, and the user that each client is logged in as.
    AccessControl access_control_;
    std::unordered_map<ClientId, std::string> users_;

    aof::Writer* append_only_file_ = nullptr;

    // The process id of the running BGSAVE, or -1.
    int background_save_pid_ = -1;

    // A replica: the connection to the master, or -1.
    ClientId master_link_ = -1;
    // A master: the stream of changes for the replicas, until the server sends it.
    std::vector<DeferredReply> outgoing_;

    // A master: the clients that wait in WAIT.
    struct ReplicaWait {
        ClientId client;
        long long target_offset;  // The master's offset when WAIT started.
        long long needed;         // How many replicas must confirm it.
        std::optional<Clock::time_point> deadline;
    };
    std::vector<ReplicaWait> waiting_for_replicas_;
    long long last_getack_offset_ = -1;  // The offset of the last GETACK that we sent.
    std::vector<std::vector<std::string>> propagated_;

    // Keys that got new elements or entries while clients wait for them.
    std::vector<std::string> ready_lists_;
    std::vector<std::string> ready_streams_;
};

}  // namespace blazedb
