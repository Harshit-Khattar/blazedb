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
    return link;
}

ReplicationState::ReplicationState(std::optional<MasterAddress> master)
    : master_(std::move(master)), replication_id_(random_replication_id()) {}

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
    text += "master_replid:" + replication_.replication_id() + "\r\n";
    text += "master_repl_offset:" + std::to_string(replication_.offset()) + "\r\n";
    return resp::bulk_string(text);
}

}  // namespace blazedb
