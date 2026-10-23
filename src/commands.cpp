#include "commands.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <iostream>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include "command_helpers.hpp"
#include "glob.hpp"
#include "rdb.hpp"
#include "resp.hpp"

namespace blazedb {

namespace {

// The most memory that the commands of one transaction can use. The same as the
// server's limit for unprocessed input of one client.
constexpr std::size_t kMaxTransactionBytes = 1024 * 1024 * 1024;

// Memory of one queued command: its text, plus the bookkeeping of each std::string,
// so that many tiny arguments also count.
std::size_t queued_size(const std::vector<std::string>& command) {
    std::size_t bytes = sizeof(command);
    for (const std::string& argument : command) {
        bytes += sizeof(std::string) + argument.size();
    }
    return bytes;
}

// steady_clock keeps nanoseconds in a 64-bit integer (about 292 years).
// We refuse expiry times that could overflow it.
constexpr long long kMaxExpireMilliseconds =
    std::chrono::duration_cast<std::chrono::milliseconds>(Database::Clock::duration::max()).count() / 2;

// Parses a BLPOP timeout in seconds, for example "0", "0.5" or "10". 0 means "wait forever".
// On success, writes the time into `seconds` and returns nullopt. On failure, returns the error reply.
std::optional<std::string> parse_timeout(const std::string& text, double& seconds) {
    // strtod also accepts leading spaces and "nan". Redis rejects them, and so do we.
    char* end = nullptr;
    errno = 0;
    double value = text.empty() || std::isspace(static_cast<unsigned char>(text.front()))
                       ? NAN
                       : std::strtod(text.c_str(), &end);
    if (std::isnan(value) || end != text.c_str() + text.size()) {
        return resp::error("ERR timeout is not a float or out of range");
    }
    if (value < 0) {
        return resp::error("ERR timeout is negative");
    }
    // "inf" and numbers that are too large for a double (ERANGE) are valid numbers, but too large.
    if (errno == ERANGE || std::isinf(value) || value * 1000 > static_cast<double>(kMaxExpireMilliseconds)) {
        return resp::error("ERR timeout is out of range");
    }
    seconds = value;
    return std::nullopt;
}

// Encodes stream entries for XRANGE and XREAD. Each entry is an array of two items:
// the ID, and an array of all fields and values: [id, [field, value, field, value ...]].
std::string encode_stream_entries(std::span<const StreamEntry> entries) {
    std::string reply = resp::array_header(entries.size());
    for (const StreamEntry& entry : entries) {
        reply += resp::array_header(2);
        reply += resp::bulk_string(entry.id.to_string());
        reply += resp::array_header(entry.fields.size() * 2);
        for (const auto& [field, value] : entry.fields) {
            reply += resp::bulk_string(field);
            reply += resp::bulk_string(value);
        }
    }
    return reply;
}

}  // namespace

CommandExecutor::CommandExecutor(Database& database, const Config& config)
    : database_(database), config_(config), replication_(config.master_address()) {}

std::optional<std::string> CommandExecutor::execute(ClientId client, const std::vector<std::string>& arguments) {
    // Command names are case-insensitive: PING, ping and PiNg are the same command.
    std::string name = to_upper(arguments.front());

    // A client that is not logged in can only log in. The master's link is trusted:
    // this server opened it.
    if (!users_.contains(client) && client != master_link_ && name != "AUTH") {
        return resp::error("NOAUTH Authentication required.");
    }
    std::optional<std::string> reply = queue_or_run(client, name, arguments);

    // A replica never answers its master, whatever the reply is (also QUEUED or an
    // error): the master does not read answers, and a real Redis master closes the
    // connection if it gets one. The one exception is REPLCONF GETACK, which asks for
    // the replica's position.
    bool asks_for_position = name == "REPLCONF" && arguments.size() > 1 && to_upper(arguments[1]) == "GETACK";
    if (client == master_link_ && !asks_for_position) {
        return "";
    }
    return reply;
}

std::optional<std::string> CommandExecutor::queue_or_run(ClientId client, const std::string& name,
                                                         const std::vector<std::string>& arguments) {
    // Inside a transaction, commands wait in the client's queue until EXEC. Only the
    // commands that control the transaction run at once.
    auto transaction = transactions_.find(client);
    bool controls_transaction = name == "EXEC" || name == "MULTI" || name == "DISCARD" || name == "WATCH";
    if (transaction != transactions_.end() && !controls_transaction) {
        Transaction& queue = transaction->second;
        if (queue.failed) {
            // Like Redis, later commands still reply QUEUED, but EXEC will not run them.
            return resp::simple_string("QUEUED");
        }
        std::size_t size = queued_size(arguments);
        if (queue.bytes + size > kMaxTransactionBytes) {
            queue.failed = true;
            queue.commands = {};  // Free the memory at once.
            queue.bytes = 0;
            return resp::error("ERR transaction is too big");
        }
        queue.commands.push_back(arguments);
        queue.bytes += size;
        return resp::simple_string("QUEUED");
    }

    std::optional<std::string> reply = run_command(client, name, arguments);
    // The changes are in the log before the client gets the reply. With appendfsync
    // always, they are also on the disk.
    flush_propagated();
    return reply;
}

std::optional<std::string> CommandExecutor::run_command(ClientId client, const std::string& name,
                                                        const std::vector<std::string>& arguments) {
    if (name == "MULTI") {
        return multi(client, arguments);
    }
    if (name == "EXEC") {
        return exec(client, arguments);
    }
    if (name == "DISCARD") {
        return discard(client, arguments);
    }
    if (name == "WATCH") {
        return watch(client, arguments);
    }
    if (name == "UNWATCH") {
        return unwatch(client, arguments);
    }
    if (name == "AUTH") {
        return auth(client, arguments);
    }
    if (name == "ACL") {
        return acl(client, arguments);
    }
    if (name == "PING") {
        return ping(arguments);
    }
    if (name == "ECHO") {
        return echo(arguments);
    }
    if (name == "SET") {
        return set(arguments);
    }
    if (name == "GET") {
        return get(arguments);
    }
    if (name == "TYPE") {
        return type(arguments);
    }
    if (name == "KEYS") {
        return keys(arguments);
    }
    if (name == "CONFIG") {
        return config(arguments);
    }
    if (name == "INFO") {
        return info(arguments);
    }
    if (name == "SAVE") {
        return save(arguments);
    }
    if (name == "BGSAVE") {
        return bgsave(arguments);
    }
    if (name == "REPLCONF") {
        return replconf(client, arguments);
    }
    if (name == "PSYNC") {
        return psync(client, arguments);
    }
    if (name == "WAIT") {
        return wait(client, arguments);
    }
    if (name == "INCR") {
        return incr(arguments);
    }
    if (name == "RPUSH") {
        return rpush(arguments);
    }
    if (name == "LRANGE") {
        return lrange(arguments);
    }
    if (name == "LPUSH") {
        return lpush(arguments);
    }
    if (name == "LLEN") {
        return llen(arguments);
    }
    if (name == "LPOP") {
        return lpop(arguments);
    }
    if (name == "BLPOP") {
        return blpop(client, arguments);
    }
    if (name == "XADD") {
        return xadd(arguments);
    }
    if (name == "ZADD") {
        return zadd(arguments);
    }
    if (name == "ZRANK") {
        return zrank(arguments);
    }
    if (name == "ZRANGE") {
        return zrange(arguments);
    }
    if (name == "ZCARD") {
        return zcard(arguments);
    }
    if (name == "ZSCORE") {
        return zscore(arguments);
    }
    if (name == "ZREM") {
        return zrem(arguments);
    }
    if (name == "GEOADD") {
        return geoadd(arguments);
    }
    if (name == "GEOPOS") {
        return geopos(arguments);
    }
    if (name == "GEODIST") {
        return geodist(arguments);
    }
    if (name == "GEOSEARCH") {
        return geosearch(arguments);
    }
    if (name == "XRANGE") {
        return xrange(arguments);
    }
    if (name == "XREAD") {
        return xread(client, arguments);
    }
    return resp::error("ERR unknown command '" + arguments.front() + "'");
}

std::vector<DeferredReply> CommandExecutor::take_unblocked_replies(Clock::time_point now) {
    // The server calls this once in each loop iteration, so it is a good place to check.
    check_background_save();
    std::vector<DeferredReply> replies;

    // 1. New list elements: give each one to a waiting client, the longest-waiting first.
    for (const std::string& key : std::exchange(ready_lists_, {})) {
        while (list_waiters_.has_waiters(key)) {
            Value* value = database_.find(key);
            List* list = value ? std::get_if<List>(value) : nullptr;
            if (!list) {
                // Another command took all the elements, or replaced the list. Keep waiting.
                break;
            }
            ClientId client = list_waiters_.oldest_waiter(key);
            list_waiters_.unblock(client);
            replies.push_back({client, pop_for_blocked_client(key, *list)});
        }
    }

    // 2. New stream entries: every reader of the stream can get them.
    for (const std::string& key : std::exchange(ready_streams_, {})) {
        for (ClientId client : stream_waiters_.waiters(key)) {
            auto reads = blocked_reads_.find(client);
            if (reads == blocked_reads_.end()) {
                continue;  // Already served, because it waits for this key more than once.
            }
            // The new entry can still be older than the ID that the client asked for.
            std::optional<std::string> reply = read_streams(reads->second);
            if (!reply) {
                continue;
            }
            stream_waiters_.unblock(client);
            blocked_reads_.erase(reads);
            replies.push_back({client, std::move(*reply)});
        }
    }

    // 3. Timeouts: the clients that waited too long get a null array.
    for (ClientId client : list_waiters_.timed_out(now)) {
        list_waiters_.unblock(client);
        replies.push_back({client, resp::null_array()});
    }
    for (ClientId client : stream_waiters_.timed_out(now)) {
        stream_waiters_.unblock(client);
        blocked_reads_.erase(client);
        replies.push_back({client, resp::null_array()});
    }

    take_finished_waits(now, replies);
    flush_propagated();
    return replies;
}

void CommandExecutor::take_finished_waits(Clock::time_point now, std::vector<DeferredReply>& replies) {
    std::erase_if(waiting_for_replicas_, [&](const ReplicaWait& wait) {
        std::size_t confirmed = replication_.replicas_at(wait.target_offset);
        bool enough = static_cast<long long>(confirmed) >= wait.needed;
        bool timed_out = wait.deadline && now >= *wait.deadline;
        if (enough || timed_out) {
            replies.push_back({wait.client, resp::integer(static_cast<long long>(confirmed))});
            return true;
        }
        return false;
    });
}

std::optional<CommandHandler::Clock::time_point> CommandExecutor::next_timeout() const {
    std::optional<Clock::time_point> earliest = list_waiters_.next_deadline();
    auto consider = [&earliest](std::optional<Clock::time_point> deadline) {
        if (deadline && (!earliest || *deadline < *earliest)) {
            earliest = deadline;
        }
    };
    consider(stream_waiters_.next_deadline());
    // While a BGSAVE runs, wake up regularly to collect the child process when it ends.
    if (background_save_pid_ > 0) {
        consider(Clock::now() + std::chrono::milliseconds(100));
    }
    for (const ReplicaWait& wait : waiting_for_replicas_) {
        consider(wait.deadline);
    }
    return earliest;
}

void CommandExecutor::add_client(ClientId client) {
    // Like Redis, a new connection is logged in as "default" while that user has no
    // password. A connection that is already logged in stays logged in when a password
    // is set later.
    const AccessControl::User* user = access_control_.find_user(AccessControl::kDefaultUser);
    if (user != nullptr && user->nopass) {
        users_[client] = std::string(AccessControl::kDefaultUser);
    }
}

void CommandExecutor::forget_client(ClientId client) {
    list_waiters_.unblock(client);
    stream_waiters_.unblock(client);
    blocked_reads_.erase(client);
    transactions_.erase(client);
    users_.erase(client);
    unwatch_all(client);
    replication_.forget_client(client);
    std::erase_if(waiting_for_replicas_, [client](const ReplicaWait& wait) { return wait.client == client; });
    if (client == master_link_) {
        master_link_ = -1;
        replication_.set_master_link_up(false);
        std::cerr << "replication: the connection to the master was closed" << std::endl;
    }
}

void CommandExecutor::notify_list_push(const std::string& key) {
    if (list_waiters_.has_waiters(key)) {
        ready_lists_.push_back(key);
    }
}

void CommandExecutor::notify_stream_add(const std::string& key) {
    if (stream_waiters_.has_waiters(key)) {
        ready_streams_.push_back(key);
    }
}

std::string CommandExecutor::pop_for_blocked_client(const std::string& key, List& list) {
    std::string element = std::move(list.front());
    list.pop_front();
    touch(key);
    // A BLPOP that got an element is the same as an LPOP. A replay must never wait.
    propagate({"LPOP", key});
    std::vector<std::string> reply{key, std::move(element)};
    if (list.empty()) {
        database_.erase(key);
    }
    return resp::array(reply);
}

// MULTI
// Starts a transaction: the client's next commands are queued, and EXEC runs them all
// together, with no other client's command between them.
std::string CommandExecutor::multi(ClientId client, const std::vector<std::string>& arguments) {
    if (arguments.size() != 1) {
        return wrong_number_of_arguments("multi");
    }
    if (transactions_.contains(client)) {
        // The transaction stays open. Redis does the same.
        return resp::error("ERR MULTI calls can not be nested");
    }
    transactions_[client];
    return resp::simple_string("OK");
}

// EXEC
// Runs all the commands of the client's transaction, and returns an array with their replies.
// If a key that the client watches changed since WATCH, nothing runs and the reply is nil.
std::string CommandExecutor::exec(ClientId client, const std::vector<std::string>& arguments) {
    if (arguments.size() != 1) {
        // Redis ends the transaction for this error, also when there is no transaction.
        if (transactions_.erase(client) > 0) {
            unwatch_all(client);
        }
        return resp::error("EXECABORT Transaction discarded because of: wrong number of arguments for 'exec' command");
    }

    auto transaction = transactions_.find(client);
    if (transaction == transactions_.end()) {
        return resp::error("ERR EXEC without MULTI");
    }
    Transaction finished = std::move(transaction->second);
    transactions_.erase(transaction);

    // WATCH protects one transaction only. After this EXEC, the client watches nothing,
    // also when the transaction does not run.
    bool watched_key_changed = watched_keys_changed(client);
    unwatch_all(client);

    if (finished.failed) {
        return resp::error("EXECABORT Transaction discarded because of previous errors.");
    }
    if (watched_key_changed) {
        // Optimistic locking: another command changed a watched key, so the commands
        // were planned with old data. Nothing runs, and the client can try again.
        return resp::null_array();
    }
    const std::vector<std::vector<std::string>>& queued = finished.commands;

    // The server has one thread, so no other client's command can run between these
    // commands. That is what makes the transaction atomic.
    std::size_t first_propagated = propagated_.size();
    std::string reply = resp::array_header(queued.size());
    for (const std::vector<std::string>& command : queued) {
        std::string command_name = to_upper(command.front());
        std::optional<std::string> result = run_command(client, command_name, command);
        if (!result && command_name == "WAIT") {
            // WAIT cannot wait inside a transaction either. Like Redis, it replies at once
            // with the number of replicas that have confirmed so far.
            ReplicaWait wait = waiting_for_replicas_.back();
            waiting_for_replicas_.pop_back();
            result = resp::integer(static_cast<long long>(replication_.replicas_at(wait.target_offset)));
        }
        if (!result) {
            // A blocking command (BLPOP, XREAD BLOCK) cannot wait inside a transaction,
            // because the other commands would wait too. Like Redis, it replies nil at once.
            list_waiters_.unblock(client);
            stream_waiters_.unblock(client);
            blocked_reads_.erase(client);
            result = resp::null_array();
        }
        reply += *result;
    }

    // In the log, the changes of the transaction are wrapped in MULTI and EXEC, so that a
    // replay also runs them all together, or none of them.
    if (propagated_.size() > first_propagated) {
        propagated_.insert(propagated_.begin() + static_cast<std::ptrdiff_t>(first_propagated), {"MULTI"});
        propagated_.push_back({"EXEC"});
    }
    return reply;
}

// DISCARD
// Ends the client's transaction without running its queued commands, and ends its watches.
std::string CommandExecutor::discard(ClientId client, const std::vector<std::string>& arguments) {
    auto transaction = transactions_.find(client);
    if (arguments.size() != 1) {
        // Inside a transaction, Redis also marks it as failed, so EXEC will run nothing.
        if (transaction != transactions_.end()) {
            transaction->second = Transaction{.failed = true};
        }
        return wrong_number_of_arguments("discard");
    }
    if (transaction == transactions_.end()) {
        return resp::error("ERR DISCARD without MULTI");
    }
    transactions_.erase(transaction);
    // Like EXEC, DISCARD ends the watches, so they cannot affect a later transaction.
    unwatch_all(client);
    return resp::simple_string("OK");
}

// WATCH key [key ...]
// Optimistic locking: if another command changes one of these keys before this client's
// next EXEC, that EXEC runs nothing and replies nil.
std::string CommandExecutor::watch(ClientId client, const std::vector<std::string>& arguments) {
    if (arguments.size() < 2) {
        return wrong_number_of_arguments("watch");
    }
    if (transactions_.contains(client)) {
        // WATCH must come before MULTI. The transaction stays open, as in Redis.
        return resp::error("ERR WATCH inside MULTI is not allowed");
    }

    WatchState& state = watches_[client];
    for (auto key = arguments.begin() + 1; key != arguments.end(); ++key) {
        // Watching the same key again changes nothing.
        if (state.existed.try_emplace(*key, database_.find(*key) != nullptr).second) {
            watchers_[*key].insert(client);
        }
    }
    return resp::simple_string("OK");
}

void CommandExecutor::propagate(std::vector<std::string> command) {
    propagated_.push_back(std::move(command));
}

void CommandExecutor::flush_propagated() {
    if (propagated_.empty()) {
        return;
    }
    if (append_only_file_ != nullptr) {
        append_only_file_->append(propagated_);
    }

    // The same changes go to every replica, in the same RESP form. The master's offset
    // counts these bytes, and the replicas count the same bytes on their side.
    if (!replication_.is_replica() && replication_.replica_count() > 0) {
        std::string stream;
        for (const std::vector<std::string>& command : propagated_) {
            stream += resp::array(command);
        }
        send_to_replicas(stream);
    }
    propagated_.clear();
}

std::vector<DeferredReply> CommandExecutor::take_outgoing() {
    return std::exchange(outgoing_, {});
}

void CommandExecutor::count_processed_bytes(ClientId client, std::size_t bytes) {
    if (client == master_link_) {
        replication_.add_to_offset(static_cast<long long>(bytes));
    }
}

bool CommandExecutor::watched_keys_changed(ClientId client) {
    auto state = watches_.find(client);
    if (state == watches_.end()) {
        return false;
    }
    if (state->second.modified) {
        return true;
    }
    // An expiry does not go through touch(), but Redis counts it as a change too. A key
    // that existed at WATCH and is gone now has expired.
    for (const auto& [key, existed] : state->second.existed) {
        if (existed && database_.find(key) == nullptr) {
            return true;
        }
    }
    return false;
}

void CommandExecutor::touch(const std::string& key) {
    auto clients = watchers_.find(key);
    if (clients == watchers_.end()) {
        return;
    }
    for (ClientId client : clients->second) {
        watches_[client].modified = true;
    }
}

// UNWATCH
// Stops watching all keys. Inside MULTI it is queued like other commands, as in Redis.
std::string CommandExecutor::unwatch(ClientId client, const std::vector<std::string>& arguments) {
    if (arguments.size() != 1) {
        return wrong_number_of_arguments("unwatch");
    }
    unwatch_all(client);
    return resp::simple_string("OK");
}

void CommandExecutor::unwatch_all(ClientId client) {
    auto state = watches_.find(client);
    if (state == watches_.end()) {
        return;
    }
    for (const auto& [key, existed] : state->second.existed) {
        auto clients = watchers_.find(key);
        clients->second.erase(client);
        if (clients->second.empty()) {
            watchers_.erase(clients);
        }
    }
    watches_.erase(state);
}

// PING [message]
std::string CommandExecutor::ping(const std::vector<std::string>& arguments) {
    if (arguments.size() == 1) {
        return resp::simple_string("PONG");
    }
    if (arguments.size() == 2) {
        return resp::bulk_string(arguments[1]);
    }
    return wrong_number_of_arguments("ping");
}

// ECHO message
std::string CommandExecutor::echo(const std::vector<std::string>& arguments) {
    if (arguments.size() != 2) {
        return wrong_number_of_arguments("echo");
    }
    return resp::bulk_string(arguments[1]);
}

// SET key value [EX seconds | PX milliseconds | EXAT unix-seconds | PXAT unix-milliseconds]
// EX and PX give the lifetime of the key. EXAT and PXAT give the Unix time when it expires.
std::string CommandExecutor::set(const std::vector<std::string>& arguments) {
    if (arguments.size() < 3) {
        return wrong_number_of_arguments("set");
    }

    // The expiry as a Unix time in milliseconds, for all four options.
    std::optional<long long> expires_at_unix_ms;

    for (std::size_t i = 3; i < arguments.size(); ++i) {
        std::string option = to_upper(arguments[i]);
        bool is_expiry_option = option == "EX" || option == "PX" || option == "EXAT" || option == "PXAT";
        bool has_value = i + 1 < arguments.size();
        if (!is_expiry_option || !has_value || expires_at_unix_ms) {
            return resp::error("ERR syntax error");
        }

        std::optional<long long> amount = parse_integer(arguments[++i]);
        if (!amount) {
            return not_an_integer();
        }

        bool in_seconds = option == "EX" || option == "EXAT";
        bool is_lifetime = option == "EX" || option == "PX";
        long long limit = is_lifetime ? kMaxExpireMilliseconds : std::numeric_limits<long long>::max();
        if (*amount <= 0 || (in_seconds && *amount > limit / 1000) || *amount > limit) {
            return resp::error("ERR invalid expire time in 'set' command");
        }

        long long milliseconds = in_seconds ? *amount * 1000 : *amount;
        expires_at_unix_ms = is_lifetime ? Database::unix_milliseconds_now() + milliseconds : milliseconds;
    }

    std::optional<Database::Clock::time_point> expires_at;
    if (expires_at_unix_ms) {
        // A time in the past is valid. The key is then already expired, as in Redis.
        expires_at = Database::from_unix_milliseconds(*expires_at_unix_ms);
    }
    database_.set(arguments[1], arguments[2], expires_at);
    touch(arguments[1]);
    // A lifetime (EX/PX) is recorded as a fixed time (PXAT). Otherwise a replay after a
    // restart would give the key a new, full lifetime.
    if (expires_at_unix_ms) {
        propagate({"SET", arguments[1], arguments[2], "PXAT", std::to_string(*expires_at_unix_ms)});
    } else {
        propagate({"SET", arguments[1], arguments[2]});
    }
    return resp::simple_string("OK");
}

// GET key
std::string CommandExecutor::get(const std::vector<std::string>& arguments) {
    if (arguments.size() != 2) {
        return wrong_number_of_arguments("get");
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::null_bulk_string();
    }
    auto* text = std::get_if<std::string>(value);
    if (!text) {
        return wrong_type();
    }
    return resp::bulk_string(*text);
}

// TYPE key
std::string CommandExecutor::type(const std::vector<std::string>& arguments) {
    if (arguments.size() != 2) {
        return wrong_number_of_arguments("type");
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::simple_string("none");
    }
    if (std::holds_alternative<List>(*value)) {
        return resp::simple_string("list");
    }
    if (std::holds_alternative<Stream>(*value)) {
        return resp::simple_string("stream");
    }
    if (std::holds_alternative<SortedSet>(*value)) {
        return resp::simple_string("zset");  // The Redis name for a sorted set.
    }
    return resp::simple_string("string");
}

// KEYS pattern
// Returns all the keys whose name matches the glob pattern, for example "*" or "user:*".
// It looks at every key, so it is slow on a large database. Redis warns about this too.
std::string CommandExecutor::keys(const std::vector<std::string>& arguments) {
    if (arguments.size() != 2) {
        return wrong_number_of_arguments("keys");
    }

    const std::string& pattern = arguments[1];
    std::vector<std::string> matches;
    for (std::string& key : database_.keys()) {
        if (glob_match(pattern, key)) {
            matches.push_back(std::move(key));
        }
    }
    return resp::array(matches);
}

// CONFIG GET parameter [parameter ...]
// Returns the name and the value of each matching setting: [name, value, name, value ...].
std::string CommandExecutor::config(const std::vector<std::string>& arguments) {
    if (arguments.size() < 2) {
        return wrong_number_of_arguments("config");
    }
    std::string subcommand = to_upper(arguments[1]);
    if (subcommand != "GET") {
        return resp::error("ERR unknown subcommand '" + arguments[1] + "'. Try CONFIG HELP.");
    }
    if (arguments.size() < 3) {
        return wrong_number_of_arguments("config|get");
    }

    std::vector<std::string> reply;
    std::vector<const std::string*> added;  // Each setting appears once, also if two patterns match it.
    auto add = [&](const std::string& name, const std::string& value) {
        if (std::ranges::find(added, &value) == added.end()) {
            added.push_back(&value);
            reply.push_back(name);
            reply.push_back(value);
        }
    };

    for (auto argument = arguments.begin() + 2; argument != arguments.end(); ++argument) {
        bool is_pattern = argument->find_first_of("*?[") != std::string::npos;
        if (!is_pattern) {
            // Like Redis, an exact name is found in any letter case, and the reply repeats
            // the name as the client wrote it.
            if (const std::string* value = config_.find(*argument)) {
                add(*argument, *value);
            }
            continue;
        }
        for (const auto& [name, value] : config_.parameters()) {
            if (glob_match(*argument, name, /*ignore_case=*/true)) {
                add(name, value);
            }
        }
    }
    return resp::array(reply);
}

// SAVE
// Writes a snapshot of all the data to <dir>/<dbfilename>. The server waits until the
// file is complete (BGSAVE does it in the background).
std::string CommandExecutor::save(const std::vector<std::string>& arguments) {
    if (arguments.size() != 1) {
        return wrong_number_of_arguments("save");
    }
    if (background_save_pid_ > 0) {
        return resp::error("ERR Background save already in progress");
    }
    try {
        rdb::save_file(config_.rdb_path(), database_);
    } catch (const std::exception& error) {
        return resp::error(std::string("ERR ") + error.what());
    }
    return resp::simple_string("OK");
}

// BGSAVE
// Writes the snapshot in a child process, so that the server continues to serve clients.
std::string CommandExecutor::bgsave(const std::vector<std::string>& arguments) {
    if (arguments.size() != 1) {
        return wrong_number_of_arguments("bgsave");
    }
    if (background_save_pid_ > 0) {
        return resp::error("ERR Background save already in progress");
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        return resp::error(std::string("ERR cannot start a background save: ") + std::strerror(errno));
    }
    if (pid == 0) {
        // The child process: a copy of the server's memory at this moment. The OS shares
        // the memory pages and copies a page only when the parent changes it
        // ("copy-on-write"), so the fork is fast even for a large database. The child
        // only writes the file. _exit() stops it without running the parent's cleanup.
        try {
            rdb::save_file(config_.rdb_path(), database_);
            ::_exit(0);
        } catch (const std::exception& error) {
            std::cerr << "BGSAVE: " << error.what() << std::endl;
            ::_exit(1);
        }
    }

    background_save_pid_ = pid;
    std::cout << "BGSAVE: started in process " << pid << std::endl;
    return resp::simple_string("Background saving started");
}

void CommandExecutor::check_background_save() {
    if (background_save_pid_ <= 0) {
        return;
    }
    int status = 0;
    pid_t finished = ::waitpid(background_save_pid_, &status, WNOHANG);
    if (finished == 0) {
        return;  // Still running.
    }
    bool succeeded = finished > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    std::cout << "BGSAVE: " << (succeeded ? "done" : "failed") << std::endl;
    background_save_pid_ = -1;
}

// INCR key
// Adds 1 to the number at `key` and returns the new number. Redis keeps numbers as
// strings, so "41" becomes "42". A missing key counts as 0, so the result is 1.
std::string CommandExecutor::incr(const std::vector<std::string>& arguments) {
    if (arguments.size() != 2) {
        return wrong_number_of_arguments("incr");
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        database_.set(arguments[1], std::string("1"));
        touch(arguments[1]);
        propagate(arguments);
        return resp::integer(1);
    }
    auto* text = std::get_if<std::string>(value);
    if (!text) {
        return wrong_type();
    }

    std::optional<long long> number = parse_integer(*text);
    if (!number) {
        return not_an_integer();
    }
    if (*number == std::numeric_limits<long long>::max()) {
        return resp::error("ERR increment or decrement would overflow");
    }

    // We change the string in place, so the key keeps its expiry time, as in Redis.
    long long result = *number + 1;
    *text = std::to_string(result);
    touch(arguments[1]);
    propagate(arguments);
    return resp::integer(result);
}

// RPUSH key element [element ...]
std::string CommandExecutor::rpush(const std::vector<std::string>& arguments) {
    if (arguments.size() < 3) {
        return wrong_number_of_arguments("rpush");
    }

    // RPUSH creates the list if the key does not exist.
    auto* list = std::get_if<List>(&database_.find_or_insert(arguments[1], List{}));
    if (!list) {
        return wrong_type();
    }

    list->insert(list->end(), arguments.begin() + 2, arguments.end());
    auto length = static_cast<long long>(list->size());
    notify_list_push(arguments[1]);
    touch(arguments[1]);
    propagate(arguments);
    return resp::integer(length);
}

// LRANGE key start stop
std::string CommandExecutor::lrange(const std::vector<std::string>& arguments) {
    if (arguments.size() != 4) {
        return wrong_number_of_arguments("lrange");
    }

    std::optional<long long> start = parse_integer(arguments[2]);
    std::optional<long long> stop = parse_integer(arguments[3]);
    if (!start || !stop) {
        return not_an_integer();
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::array(List{});
    }
    auto* list = std::get_if<List>(value);
    if (!list) {
        return wrong_type();
    }

    // A negative index counts from the end: -1 is the last element. After that,
    // we limit both indexes to the list. Both indexes are inclusive.
    auto length = static_cast<long long>(list->size());
    long long first = *start < 0 ? std::max(length + *start, 0LL) : *start;
    long long last = *stop < 0 ? length + *stop : std::min(*stop, length - 1);
    if (first > last || first >= length) {
        return resp::array(List{});
    }

    return resp::array(std::ranges::subrange(list->begin() + first, list->begin() + last + 1));
}

// LPUSH key element [element ...]
std::string CommandExecutor::lpush(const std::vector<std::string>& arguments) {
    if (arguments.size() < 3) {
        return wrong_number_of_arguments("lpush");
    }

    auto* list = std::get_if<List>(&database_.find_or_insert(arguments[1], List{}));
    if (!list) {
        return wrong_type();
    }

    // Redis adds the elements one at a time at the front, so "LPUSH key a b c"
    // makes the list [c, b, a].
    for (auto element = arguments.begin() + 2; element != arguments.end(); ++element) {
        list->push_front(*element);
    }
    auto length = static_cast<long long>(list->size());
    notify_list_push(arguments[1]);
    touch(arguments[1]);
    propagate(arguments);
    return resp::integer(length);
}

// LLEN key
std::string CommandExecutor::llen(const std::vector<std::string>& arguments) {
    if (arguments.size() != 2) {
        return wrong_number_of_arguments("llen");
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::integer(0);
    }
    auto* list = std::get_if<List>(value);
    if (!list) {
        return wrong_type();
    }
    return resp::integer(static_cast<long long>(list->size()));
}

// LPOP key [count]
// Without count: returns one element. With count: returns an array of up to count elements.
std::string CommandExecutor::lpop(const std::vector<std::string>& arguments) {
    if (arguments.size() != 2 && arguments.size() != 3) {
        return wrong_number_of_arguments("lpop");
    }

    bool has_count = arguments.size() == 3;
    long long count = 1;
    if (has_count) {
        // Redis uses this one message for a negative count and for a count that is not a number.
        std::optional<long long> parsed = parse_integer(arguments[2]);
        if (!parsed || *parsed < 0) {
            return resp::error("ERR value is out of range, must be positive");
        }
        count = *parsed;
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        return has_count ? resp::null_array() : resp::null_bulk_string();
    }
    auto* list = std::get_if<List>(value);
    if (!list) {
        return wrong_type();
    }

    auto take = static_cast<std::size_t>(std::min(count, static_cast<long long>(list->size())));
    List popped(std::make_move_iterator(list->begin()), std::make_move_iterator(list->begin() + take));
    list->erase(list->begin(), list->begin() + take);
    if (take > 0) {
        touch(arguments[1]);
        propagate(arguments);
    }

    // Redis never keeps an empty list: the key disappears with its last element.
    if (list->empty()) {
        database_.erase(arguments[1]);
    }

    if (!has_count) {
        return resp::bulk_string(popped.front());
    }
    return resp::array(popped);
}

// BLPOP key [key ...] timeout
// Like LPOP, but if all the lists are empty, the client waits until another client
// pushes an element, or until the timeout ends.
std::optional<std::string> CommandExecutor::blpop(ClientId client, const std::vector<std::string>& arguments) {
    if (arguments.size() < 3) {
        return wrong_number_of_arguments("blpop");
    }

    double timeout_seconds = 0;
    if (std::optional<std::string> error = parse_timeout(arguments.back(), timeout_seconds)) {
        return error;
    }

    std::vector<std::string> keys(arguments.begin() + 1, arguments.end() - 1);

    // If one of the lists has an element now, BLPOP works like LPOP and does not wait.
    // Redis checks the keys in the given order.
    for (const std::string& key : keys) {
        Value* value = database_.find(key);
        if (!value) {
            continue;
        }
        auto* list = std::get_if<List>(value);
        if (!list) {
            return wrong_type();
        }
        return pop_for_blocked_client(key, *list);
    }

    std::optional<Clock::time_point> deadline;
    if (timeout_seconds > 0) {
        deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                      std::chrono::duration<double>(timeout_seconds));
    }
    list_waiters_.block(client, keys, deadline);
    return std::nullopt;
}

// XADD key id field value [field value ...]
// Adds one entry to the stream at `key`, and makes the stream if it does not exist.
// The ID can be explicit ("5-3"), or the server can choose the sequence number ("5-*"),
// or the full ID from the current time ("*").
std::string CommandExecutor::xadd(const std::vector<std::string>& arguments) {
    // The key, the ID, and at least one field-value pair.
    if (arguments.size() < 5) {
        return wrong_number_of_arguments("xadd");
    }

    // Redis checks the ID before it checks that the fields come in pairs.
    std::optional<RequestedId> requested = parse_requested_id(arguments[2]);
    if (!requested) {
        return resp::error("ERR Invalid stream ID specified as stream command argument");
    }
    if ((arguments.size() - 3) % 2 != 0) {
        return wrong_number_of_arguments("xadd");
    }
    // An explicit 0-0 is never valid. We check it before we look at the key, so that
    // a failed XADD does not make an empty stream.
    if (requested->milliseconds == 0 && requested->sequence == 0) {
        return resp::error("ERR The ID specified in XADD must be greater than 0-0");
    }

    auto* stream = std::get_if<Stream>(&database_.find_or_insert(arguments[1], Stream{}));
    if (!stream) {
        return wrong_type();
    }

    constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
    if (stream->last_id == StreamId{kMax, kMax}) {
        return resp::error("ERR The stream has exhausted the last possible ID, unable to add more items");
    }

    // IDs only grow. This keeps the entries sorted, and readers can continue
    // from the last ID that they saw.
    // "*" uses the Unix time (system_clock), not steady_clock, because the ID is a real
    // date and time that clients can read.
    auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch());
    std::optional<StreamId> id =
        next_entry_id(stream->last_id, *requested, static_cast<std::uint64_t>(now.count()));
    if (!id) {
        return resp::error("ERR The ID specified in XADD is equal or smaller than the target stream top item");
    }

    StreamFields fields;
    for (std::size_t i = 3; i < arguments.size(); i += 2) {
        fields.emplace_back(arguments[i], arguments[i + 1]);
    }
    stream->entries.push_back(StreamEntry{*id, std::move(fields)});
    stream->last_id = *id;
    notify_stream_add(arguments[1]);
    touch(arguments[1]);
    // With the real ID, not "*" or "5-*": a replay must make the same ID again.
    std::vector<std::string> logged{"XADD", arguments[1], id->to_string()};
    logged.insert(logged.end(), arguments.begin() + 3, arguments.end());
    propagate(std::move(logged));

    return resp::bulk_string(id->to_string());
}

// XRANGE key start end
// Returns the entries with an ID from `start` to `end`, both included, oldest first.
// "-" as the start means the first entry, and "+" as the end means the last entry.
std::string CommandExecutor::xrange(const std::vector<std::string>& arguments) {
    if (arguments.size() < 4) {
        return wrong_number_of_arguments("xrange");
    }

    std::optional<StreamId> start = parse_range_id(arguments[2], RangeEnd::kStart);
    std::optional<StreamId> end = parse_range_id(arguments[3], RangeEnd::kEnd);
    if (!start || !end) {
        return resp::error("ERR Invalid stream ID specified as stream command argument");
    }
    // Redis also has the COUNT option here. We do not support it yet.
    if (arguments.size() > 4) {
        return resp::error("ERR syntax error");
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::array_header(0);
    }
    auto* stream = std::get_if<Stream>(value);
    if (!stream) {
        return wrong_type();
    }

    return encode_stream_entries(stream->range(*start, *end));
}

// XREAD [BLOCK milliseconds] STREAMS key [key ...] id [id ...]
// For each stream, returns the entries with an ID greater than the given ID.
// The keys come first, and then one ID for each key, in the same order.
// With BLOCK, if no stream has new entries, the client waits for the next XADD.
// The ID "$" means "only entries that are added from now on".
std::optional<std::string> CommandExecutor::xread(ClientId client, const std::vector<std::string>& arguments) {
    if (arguments.size() < 4) {
        return wrong_number_of_arguments("xread");
    }

    // The options come before the STREAMS keyword. Everything after it is the keys and the IDs.
    std::optional<long long> block_milliseconds;
    std::size_t first_key = 0;
    for (std::size_t i = 1; i < arguments.size(); ++i) {
        std::string option = to_upper(arguments[i]);
        bool has_value = i + 1 < arguments.size();
        if (option == "BLOCK" && has_value) {
            long long milliseconds = 0;
            if (std::optional<std::string> error = parse_block_timeout(arguments[++i], milliseconds)) {
                return error;
            }
            block_milliseconds = milliseconds;
            continue;
        }
        if (option == "STREAMS") {
            first_key = i + 1;
            break;
        }
        return resp::error("ERR syntax error");
    }
    if (first_key == 0) {
        return resp::error("ERR syntax error");
    }
    if ((arguments.size() - first_key) % 2 != 0) {
        // The same text as Redis 8, which also accepts "+" as an ID. We do not support "+" yet.
        return resp::error(
            "ERR Unbalanced 'xread' list of streams: for each stream key an ID, '+', or '$' must be specified.");
    }
    std::size_t stream_count = (arguments.size() - first_key) / 2;

    std::vector<StreamRead> reads;
    std::vector<std::string> keys;
    for (std::size_t i = 0; i < stream_count; ++i) {
        const std::string& key = arguments[first_key + i];
        const std::string& id_text = arguments[first_key + stream_count + i];

        Value* value = database_.find(key);
        if (value && !std::holds_alternative<Stream>(*value)) {
            return wrong_type();
        }

        // "$" means "only entries that are added after this command". We replace it now
        // with the stream's newest ID, so that a later wait compares with this ID.
        if (id_text == "$") {
            StreamId newest = value ? std::get<Stream>(*value).last_id : StreamId{0, 0};
            reads.push_back({key, newest});
            keys.push_back(key);
            continue;
        }

        std::optional<StreamId> after = parse_stream_id(id_text);
        if (!after) {
            return resp::error("ERR Invalid stream ID specified as stream command argument");
        }
        reads.push_back({key, *after});
        keys.push_back(key);
    }

    if (std::optional<std::string> reply = read_streams(reads)) {
        return reply;
    }
    if (!block_milliseconds) {
        // No new entries in any stream, and no BLOCK: the reply is a null array.
        return resp::null_array();
    }

    // Wait. The next XADD to one of the keys wakes the client (see take_unblocked_replies).
    std::optional<Clock::time_point> deadline;
    if (*block_milliseconds > 0) {
        deadline = Clock::now() + std::chrono::milliseconds(*block_milliseconds);
    }
    stream_waiters_.block(client, keys, deadline);
    blocked_reads_[client] = std::move(reads);
    return std::nullopt;
}

std::optional<std::string> CommandExecutor::read_streams(const std::vector<StreamRead>& reads) {
    // The reply has one item for each stream with new entries: [key, [entry, entry, ...]].
    // Streams with no new entries are not in the reply.
    std::string streams;
    std::size_t streams_with_entries = 0;

    for (const StreamRead& read : reads) {
        Value* value = database_.find(read.key);
        const Stream* stream = value ? std::get_if<Stream>(value) : nullptr;
        if (!stream) {
            continue;
        }
        std::span<const StreamEntry> entries = stream->entries_after(read.after);
        if (entries.empty()) {
            continue;
        }
        streams += resp::array_header(2);
        streams += resp::bulk_string(read.key);
        streams += encode_stream_entries(entries);
        ++streams_with_entries;
    }

    if (streams_with_entries == 0) {
        return std::nullopt;
    }
    return resp::array_header(streams_with_entries) + streams;
}

// ZADD key score member [score member ...]
// Adds members with scores, or changes the score of existing members. Returns how many
// members are new.
std::string CommandExecutor::zadd(const std::vector<std::string>& arguments) {
    if (arguments.size() < 4) {
        return wrong_number_of_arguments("zadd");
    }
    if ((arguments.size() - 2) % 2 != 0) {
        return resp::error("ERR syntax error");
    }

    // Like Redis, all scores are checked first, so that a bad score changes nothing.
    std::vector<std::pair<double, const std::string*>> pairs;
    for (std::size_t i = 2; i < arguments.size(); i += 2) {
        std::optional<double> score = parse_double(arguments[i]);
        if (!score) {
            return resp::error("ERR value is not a valid float");
        }
        pairs.emplace_back(*score, &arguments[i + 1]);
    }

    auto* set = std::get_if<SortedSet>(&database_.find_or_insert(arguments[1], SortedSet{}));
    if (!set) {
        return wrong_type();
    }

    long long added = 0;
    bool changed = false;
    for (const auto& [score, member] : pairs) {
        std::optional<double> old_score = set->score(*member);
        if (set->add(*member, score)) {
            ++added;
        }
        changed = changed || !old_score || *old_score != score;
    }
    // A ZADD that changes nothing (the same scores again) is not a write.
    if (changed) {
        touch(arguments[1]);
        propagate(arguments);
    }
    return resp::integer(added);
}

// ZRANK key member [WITHSCORE]
// Returns the 0-based position of `member` in score order, or nil.
std::string CommandExecutor::zrank(const std::vector<std::string>& arguments) {
    bool with_score = arguments.size() == 4 && to_upper(arguments[3]) == "WITHSCORE";
    if (arguments.size() < 3 || arguments.size() > 4) {
        return wrong_number_of_arguments("zrank");
    }
    if (arguments.size() == 4 && !with_score) {
        return resp::error("ERR syntax error");
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        return with_score ? resp::null_array() : resp::null_bulk_string();
    }
    auto* set = std::get_if<SortedSet>(value);
    if (!set) {
        return wrong_type();
    }
    std::optional<std::size_t> rank = set->rank(arguments[2]);
    if (!rank) {
        return with_score ? resp::null_array() : resp::null_bulk_string();
    }
    if (!with_score) {
        return resp::integer(static_cast<long long>(*rank));
    }
    return resp::array_header(2) + resp::integer(static_cast<long long>(*rank)) +
           resp::bulk_string(format_double(*set->score(arguments[2])));
}

// ZRANGE key start stop [WITHSCORES]
// Returns the members at positions start to stop (both included), in score order.
// Negative positions count from the end, as in LRANGE.
std::string CommandExecutor::zrange(const std::vector<std::string>& arguments) {
    if (arguments.size() < 4) {
        return wrong_number_of_arguments("zrange");
    }
    bool with_scores = false;
    for (std::size_t i = 4; i < arguments.size(); ++i) {
        if (to_upper(arguments[i]) != "WITHSCORES") {
            return resp::error("ERR syntax error");  // BYSCORE, BYLEX, REV and LIMIT are not supported yet.
        }
        with_scores = true;
    }
    std::optional<long long> start = parse_integer(arguments[2]);
    std::optional<long long> stop = parse_integer(arguments[3]);
    if (!start || !stop) {
        return not_an_integer();
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::array_header(0);
    }
    auto* set = std::get_if<SortedSet>(value);
    if (!set) {
        return wrong_type();
    }

    auto length = static_cast<long long>(set->size());
    long long first = *start < 0 ? std::max(length + *start, 0LL) : *start;
    long long last = *stop < 0 ? length + *stop : std::min(*stop, length - 1);
    if (first > last || first >= length) {
        return resp::array_header(0);
    }

    std::vector<SortedSet::Entry> entries =
        set->range_by_rank(static_cast<std::size_t>(first), static_cast<std::size_t>(last));
    std::string reply = resp::array_header(entries.size() * (with_scores ? 2 : 1));
    for (const auto& [member, score] : entries) {
        reply += resp::bulk_string(member);
        if (with_scores) {
            reply += resp::bulk_string(format_double(score));
        }
    }
    return reply;
}

// ZCARD key
// Returns the number of members, or 0 if the key does not exist.
std::string CommandExecutor::zcard(const std::vector<std::string>& arguments) {
    if (arguments.size() != 2) {
        return wrong_number_of_arguments("zcard");
    }
    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::integer(0);
    }
    auto* set = std::get_if<SortedSet>(value);
    if (!set) {
        return wrong_type();
    }
    return resp::integer(static_cast<long long>(set->size()));
}

// ZSCORE key member
// Returns the score of `member` as a bulk string, or nil.
std::string CommandExecutor::zscore(const std::vector<std::string>& arguments) {
    if (arguments.size() != 3) {
        return wrong_number_of_arguments("zscore");
    }
    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::null_bulk_string();
    }
    auto* set = std::get_if<SortedSet>(value);
    if (!set) {
        return wrong_type();
    }
    std::optional<double> score = set->score(arguments[2]);
    if (!score) {
        return resp::null_bulk_string();
    }
    return resp::bulk_string(format_double(*score));
}

// ZREM key member [member ...]
// Removes the members and returns how many were in the set.
std::string CommandExecutor::zrem(const std::vector<std::string>& arguments) {
    if (arguments.size() < 3) {
        return wrong_number_of_arguments("zrem");
    }
    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::integer(0);
    }
    auto* set = std::get_if<SortedSet>(value);
    if (!set) {
        return wrong_type();
    }

    long long removed = 0;
    for (auto member = arguments.begin() + 2; member != arguments.end(); ++member) {
        if (set->remove(*member)) {
            ++removed;
        }
    }
    if (removed > 0) {
        // Like lists, an empty sorted set does not stay: the key disappears.
        if (set->empty()) {
            database_.erase(arguments[1]);
        }
        touch(arguments[1]);
        propagate(arguments);
    }
    return resp::integer(removed);
}

}  // namespace blazedb
