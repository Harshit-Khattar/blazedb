#include "replication.hpp"

#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstring>
#include <random>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "command_helpers.hpp"
#include "commands.hpp"
#include "rdb.hpp"
#include "resp.hpp"

namespace blazedb {

namespace {

std::string random_replication_id() {
    constexpr char kHexDigits[] = "0123456789abcdef";
    std::random_device random;
    std::uniform_int_distribution<int> digit(0, 15);
    std::string id(40, '0');
    for (char& character : id) {
        character = kHexDigits[digit(random)];
    }
    return id;
}

[[noreturn]] void fail(const std::string& message) {
    throw std::runtime_error("replication: " + message);
}

// Connects a TCP socket to host:port. "localhost" can mean an IPv6 and an IPv4 address,
// so we try each address until one works.
FileDescriptor connect_tcp(const std::string& host, std::uint16_t port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* addresses = nullptr;
    std::string port_text = std::to_string(port);
    if (int error = ::getaddrinfo(host.c_str(), port_text.c_str(), &hints, &addresses); error != 0) {
        fail("cannot find the address of " + host + ": " + ::gai_strerror(error));
    }

    FileDescriptor socket;
    for (addrinfo* address = addresses; address != nullptr; address = address->ai_next) {
        FileDescriptor candidate(::socket(address->ai_family, address->ai_socktype, address->ai_protocol));
        if (candidate.is_valid() && ::connect(candidate.get(), address->ai_addr, address->ai_addrlen) == 0) {
            socket = std::move(candidate);
            break;
        }
    }
    ::freeaddrinfo(addresses);
    if (!socket.is_valid()) {
        fail("cannot connect to the master at " + host + ":" + port_text);
    }
    return socket;
}

// Reads the master's answers during the handshake, with a time limit for each one.
// The socket is still in blocking mode here, and poll() gives the time limit.
class HandshakeReader {
public:
    explicit HandshakeReader(int socket) : socket_(socket) {}

    // Reads one line, without its "\r\n".
    std::string read_line() {
        while (true) {
            std::size_t end = buffer_.find("\r\n");
            if (end != std::string::npos) {
                std::string line = buffer_.substr(0, end);
                buffer_.erase(0, end + 2);
                return line;
            }
            receive_more();
        }
    }

    // Reads exactly `count` bytes.
    std::string read_bytes(std::size_t count) {
        while (buffer_.size() < count) {
            receive_more();
        }
        std::string bytes = buffer_.substr(0, count);
        buffer_.erase(0, count);
        return bytes;
    }

    // Bytes that arrived after the last line that was read.
    std::string take_remaining() { return std::exchange(buffer_, {}); }

private:
    void receive_more() {
        constexpr int kTimeoutMs = 5000;
        pollfd ready{socket_, POLLIN, 0};
        int result = ::poll(&ready, 1, kTimeoutMs);
        if (result == 0) {
            fail("the master did not answer within 5 seconds");
        }
        char chunk[4096];
        ssize_t received = result < 0 ? -1 : ::recv(socket_, chunk, sizeof(chunk), 0);
        if (received < 0 && errno == EINTR) {
            return;
        }
        if (received <= 0) {
            fail("the master closed the connection during the handshake");
        }
        buffer_.append(chunk, static_cast<std::size_t>(received));
    }

    int socket_;
    std::string buffer_;
};

void send_command(int socket, const std::vector<std::string>& command) {
    std::string bytes = resp::array(command);
    std::string_view rest = bytes;
    while (!rest.empty()) {
        ssize_t sent = ::send(socket, rest.data(), rest.size(), 0);
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        if (sent <= 0) {
            fail(std::string("cannot send to the master: ") + std::strerror(errno));
        }
        rest.remove_prefix(static_cast<std::size_t>(sent));
    }
}

// Sends one handshake command and checks that the answer starts as expected.
std::string exchange(int socket, HandshakeReader& reader, const std::vector<std::string>& command,
                     std::string_view expected_start) {
    send_command(socket, command);
    std::string answer = reader.read_line();
    if (!answer.starts_with(expected_start)) {
        fail("the master answered '" + answer + "' to " + command.front() + ", expected '" +
             std::string(expected_start) + "'");
    }
    return answer;
}

}  // namespace

MasterLink connect_to_master(const MasterAddress& master, std::uint16_t own_port) {
    MasterLink link;
    link.socket = connect_tcp(master.host, master.port);
    int socket = link.socket.get();
    HandshakeReader reader(socket);

    exchange(socket, reader, {"PING"}, "+PONG");
    // The port is only for the master's logs: the master sends its data on this connection.
    exchange(socket, reader, {"REPLCONF", "listening-port", std::to_string(own_port)}, "+OK");
    // "psync2": this replica understands the current version of the PSYNC protocol.
    exchange(socket, reader, {"REPLCONF", "capa", "psync2"}, "+OK");

    // "?" and -1: this replica has no data from this master yet, so it asks for all of it.
    std::string answer = exchange(socket, reader, {"PSYNC", "?", "-1"}, "+FULLRESYNC ");
    std::string_view rest = std::string_view(answer).substr(std::string_view("+FULLRESYNC ").size());
    std::size_t space = rest.find(' ');
    if (space == std::string_view::npos) {
        fail("the FULLRESYNC answer is not valid: '" + answer + "'");
    }
    link.master_replication_id = std::string(rest.substr(0, space));
    std::optional<long long> offset = parse_integer(rest.substr(space + 1));
    if (!offset) {
        fail("the FULLRESYNC offset is not valid: '" + answer + "'");
    }
    link.master_offset = *offset;

    // The snapshot: "$<length>\r\n" and then the bytes, without "\r\n" at the end.
    std::string header = reader.read_line();
    std::optional<long long> length = header.starts_with('$') ? parse_integer(header.substr(1)) : std::nullopt;
    if (!length || *length < 0) {
        fail("the snapshot header is not valid: '" + header + "'");
    }
    link.snapshot = reader.read_bytes(static_cast<std::size_t>(*length));
    link.received = reader.take_remaining();
    return link;
}

ReplicationState::ReplicationState(std::optional<MasterAddress> master)
    : master_(std::move(master)), replication_id_(random_replication_id()) {}

void ReplicationState::start_following(std::string master_replication_id, long long master_offset) {
    replication_id_ = std::move(master_replication_id);
    offset_ = master_offset;
    master_link_up_ = true;
}

void ReplicationState::add_replica(ClientId client) {
    auto port = listening_ports_.find(client);
    replicas_[client] = Replica{port != listening_ports_.end() ? port->second : ""};
    listening_ports_.erase(client);
}

void ReplicationState::record_acknowledgement(ClientId client, long long offset) {
    if (auto replica = replicas_.find(client); replica != replicas_.end()) {
        replica->second.acknowledged_offset = offset;
    }
}

std::size_t ReplicationState::replicas_at(long long offset) const {
    std::size_t count = 0;
    for (const auto& [client, replica] : replicas_) {
        if (replica.acknowledged_offset >= offset) {
            ++count;
        }
    }
    return count;
}

void ReplicationState::forget_client(ClientId client) {
    replicas_.erase(client);
    listening_ports_.erase(client);
}

// REPLCONF option value [option value ...]
// A replica sends it during the handshake to describe itself. The master answers OK.
// After the handshake, a replica sends "REPLCONF ACK <offset>" to report how much of
// the command stream it has processed. That one never gets a reply.
std::string CommandExecutor::replconf(ClientId client, const std::vector<std::string>& arguments) {
    if (arguments.size() == 1) {
        return resp::simple_string("OK");  // No options: nothing to do, as in Redis.
    }
    if (arguments.size() % 2 == 0) {
        return resp::error("ERR syntax error");  // The options come in pairs.
    }
    // From here, there are at least 3 words, so arguments[1] and arguments[2] exist.
    if (to_upper(arguments[1]) == "GETACK") {
        // The master asks for our position. Only the master gets an answer.
        if (client != master_link_) {
            return "";
        }
        return resp::array(std::vector<std::string>{"REPLCONF", "ACK", std::to_string(replication_.offset())});
    }
    if (to_upper(arguments[1]) == "ACK") {
        if (std::optional<long long> offset = parse_integer(arguments[2])) {
            replication_.record_acknowledgement(client, *offset);
        }
        return "";  // An empty reply: nothing is sent back.
    }
    for (std::size_t i = 1; i < arguments.size(); i += 2) {
        std::string option = to_upper(arguments[i]);
        const std::string& value = arguments[i + 1];
        if (option == "LISTENING-PORT") {
            if (!parse_integer(value)) {
                return not_an_integer();
            }
            replication_.remember_listening_port(client, value);
        } else if (option != "CAPA") {
            // "capa" lists features of the replica, for example "psync2". We accept them all.
            return resp::error("ERR Unrecognized REPLCONF option: " + arguments[i]);
        }
    }
    return resp::simple_string("OK");
}

// PSYNC replication-id offset
// The last step of the handshake. BlazeDB keeps no history of old commands, so it
// always answers with a full copy: FULLRESYNC, and then an RDB snapshot of the data.
// The snapshot and the offset are taken at the same moment (no other command runs in
// between), and every write after this moment goes to the replica as a command.
std::string CommandExecutor::psync(ClientId client, const std::vector<std::string>& arguments) {
    if (arguments.size() != 3) {
        return wrong_number_of_arguments("psync");
    }
    if (replication_.is_replica()) {
        return resp::error("ERR BlazeDB cannot be the master of a replica while it is a replica itself");
    }

    std::string reply = resp::simple_string("FULLRESYNC " + replication_.replication_id() + " " +
                                            std::to_string(replication_.offset()));
    // The snapshot looks like a bulk string, but without the "\r\n" at the end.
    std::string snapshot = rdb::snapshot(database_);
    reply += "$" + std::to_string(snapshot.size()) + "\r\n" + snapshot;

    replication_.add_replica(client);
    return reply;
}

// INFO [section ...]
// Returns information about the server as "name:value" lines in one bulk string. Only
// the "replication" section exists for now.
std::string CommandExecutor::info(const std::vector<std::string>& arguments) {
    bool all_sections = arguments.size() == 1;
    bool wants_replication = all_sections;
    for (auto section = arguments.begin() + 1; section != arguments.end(); ++section) {
        std::string name = to_upper(*section);
        if (name == "REPLICATION" || name == "ALL" || name == "EVERYTHING" || name == "DEFAULT") {
            wants_replication = true;
        }
    }
    if (!wants_replication) {
        return resp::bulk_string("");  // Like Redis, an unknown section gives an empty text.
    }

    // Redis ends each line with \r\n.
    std::string text = "# Replication\r\n";
    text += std::string("role:") + (replication_.is_replica() ? "slave" : "master") + "\r\n";
    if (replication_.is_replica()) {
        text += "master_host:" + replication_.master()->host + "\r\n";
        text += "master_port:" + std::to_string(replication_.master()->port) + "\r\n";
        text += std::string("master_link_status:") + (replication_.master_link_up() ? "up" : "down") + "\r\n";
    }
    if (!replication_.is_replica()) {
        text += "connected_slaves:" + std::to_string(replication_.replica_count()) + "\r\n";
        std::size_t index = 0;
        for (const auto& [replica, details] : replication_.replicas()) {
            text += "slave" + std::to_string(index++) + ":port=" + details.listening_port + ",state=online\r\n";
        }
    }
    text += "master_replid:" + replication_.replication_id() + "\r\n";
    text += "master_repl_offset:" + std::to_string(replication_.offset()) + "\r\n";
    return resp::bulk_string(text);
}

// WAIT numreplicas timeout
// Waits until at least `numreplicas` replicas have processed every write that the master
// sent so far, or until `timeout` milliseconds have passed (0 = no limit). Replies with
// the number of replicas that confirmed. A client uses it to know that a write is
// stored on more than one server.
std::optional<std::string> CommandExecutor::wait(ClientId client, const std::vector<std::string>& arguments) {
    if (arguments.size() != 3) {
        return wrong_number_of_arguments("wait");
    }
    if (replication_.is_replica()) {
        return resp::error(
            "ERR WAIT cannot be used with replica instances. Please also note that since Redis 4.0 if a replica is "
            "configured to be writable (which is not the default) writes to replicas are just local and are not "
            "propagated.");
    }
    std::optional<long long> needed = parse_integer(arguments[1]);
    if (!needed) {
        return not_an_integer();
    }
    long long timeout_ms = 0;
    if (std::optional<std::string> error = parse_block_timeout(arguments[2], timeout_ms)) {
        return error;
    }

    // Every write until now is before this offset.
    long long target = replication_.offset();
    std::size_t confirmed = replication_.replicas_at(target);
    if (static_cast<long long>(confirmed) >= *needed) {
        return resp::integer(static_cast<long long>(confirmed));
    }

    // Not enough confirmations yet: ask the replicas for their position, and wait.
    // Only one GETACK for each offset, also when many clients wait.
    if (replication_.replica_count() > 0 && last_getack_offset_ != target) {
        last_getack_offset_ = target;
        send_to_replicas(resp::array(std::vector<std::string>{"REPLCONF", "GETACK", "*"}));
    }
    std::optional<Clock::time_point> deadline;
    if (timeout_ms > 0) {
        deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    }
    waiting_for_replicas_.push_back({client, target, *needed, deadline});
    return std::nullopt;
}

void CommandExecutor::send_to_replicas(const std::string& bytes) {
    for (const auto& [replica, details] : replication_.replicas()) {
        outgoing_.push_back({replica, bytes});
    }
    // The replicas count these bytes too, so the master's offset must count them.
    replication_.add_to_offset(static_cast<long long>(bytes.size()));
}

}  // namespace blazedb
