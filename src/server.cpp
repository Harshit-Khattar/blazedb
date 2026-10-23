#include "server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "errors.hpp"
#include "resp.hpp"

namespace blazedb {

namespace {

// How many finished connections the OS keeps in its queue until accept() takes them.
constexpr int kListenBacklog = 128;

// The same default as Redis "maxclients".
constexpr std::size_t kMaxClients = 10'000;

// The same default as Redis "client-query-buffer-limit". A client whose unfinished
// commands use more memory than this is disconnected.
constexpr std::size_t kMaxInputBufferSize = 1024 * 1024 * 1024;

// If this many reply bytes wait for a client, we stop reading its new commands until
// it reads its replies. Thus, a client that never reads cannot fill our memory.
constexpr std::size_t kMaxPendingOutput = 1024 * 1024;

// Like the Redis default for replicas: a replica with more unsent data than this does not
// read fast enough, so the master closes its connection. It can connect again and get a
// new full copy.
constexpr std::size_t kMaxReplicaOutput = 256 * 1024 * 1024;

// While accept is paused, poll() wakes up after this time so that we can try again.
constexpr int kAcceptRetryDelayMs = 100;

}  // namespace

Server::Server(std::uint16_t port, CommandHandler& commands)
    : listen_socket_(::socket(AF_INET, SOCK_STREAM, 0)), commands_(commands) {
    if (!listen_socket_.is_valid()) {
        throw_errno("socket");
    }

    // Without this, a restart can fail with "Address already in use" while the
    // OS still holds the port from the previous run.
    int enable = 1;
    if (::setsockopt(listen_socket_.get(), SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable)) < 0) {
        throw_errno("setsockopt(SO_REUSEADDR)");
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);

    if (::bind(listen_socket_.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) {
        throw_errno("bind");
    }

    if (::listen(listen_socket_.get(), kListenBacklog) < 0) {
        throw_errno("listen");
    }

    // A client can disconnect between poll() and accept(). In blocking mode,
    // accept() would then wait for the next client and stop the whole loop.
    listen_socket_.set_non_blocking();
}

void Server::run() {
    std::vector<pollfd> watched_sockets;

    while (true) {
        // Build the list of sockets for poll().
        // POLLIN = "tell me when I can read", POLLOUT = "tell me when I can write".
        watched_sockets.clear();
        if (!accept_paused_) {
            watched_sockets.push_back({listen_socket_.get(), POLLIN, 0});
        }
        for (const auto& [client_fd, client] : clients_) {
            const Connection& connection = client.connection;
            short events = 0;
            if (!connection.is_closing() && connection.pending_output_size() < kMaxPendingOutput) {
                events |= POLLIN;
            }
            if (connection.has_pending_output()) {
                events |= POLLOUT;
            }
            watched_sockets.push_back({client_fd, events, 0});
        }

        // Sleep until at least one socket is ready, or until the next BLPOP timeout.
        if (::poll(watched_sockets.data(), watched_sockets.size(), poll_timeout_ms()) < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw_errno("poll");
        }
        accept_paused_ = false;

        // poll() wrote the result of each socket into its `revents` field.
        // 0 means "nothing happened on this socket".
        for (const pollfd& socket : watched_sockets) {
            if (socket.revents == 0) {
                continue;
            }
            if (socket.fd == listen_socket_.get()) {
                accept_client();
            } else {
                serve_client(socket.fd, socket.revents);
            }
        }

        // poll() can also wake up because a BLPOP timeout ended. Those clients get
        // their null reply here. Then we continue each client that stopped waiting.
        deliver_unblocked_replies();
        deliver_outgoing();
        while (!clients_to_resume_.empty()) {
            int client_fd = clients_to_resume_.front();
            clients_to_resume_.pop_front();
            process_client(client_fd);
        }

        // The safe point: no command is running now.
        for (auto& [client_fd, reason] : std::exchange(clients_to_drop_, {})) {
            if (clients_.contains(client_fd)) {
                remove_client(client_fd, reason);
            }
        }
    }
}

int Server::poll_timeout_ms() const {
    int timeout = -1;  // -1 = sleep until a socket is ready, with no time limit.

    if (std::optional<CommandHandler::Clock::time_point> deadline = commands_.next_timeout()) {
        // Round up, so that we do not wake up a little before the deadline.
        auto wait = std::chrono::ceil<std::chrono::milliseconds>(*deadline - CommandHandler::Clock::now());
        timeout = static_cast<int>(std::clamp<long long>(wait.count(), 0, INT_MAX));
    }
    if (accept_paused_) {
        timeout = timeout < 0 ? kAcceptRetryDelayMs : std::min(timeout, kAcceptRetryDelayMs);
    }
    return timeout;
}

void Server::accept_client() {
    // We do not need the client's address yet, so we pass nullptr for it.
    FileDescriptor socket(::accept(listen_socket_.get(), nullptr, nullptr));
    if (!socket.is_valid()) {
        if (errno == EMFILE || errno == ENFILE) {
            // No free file descriptors. The waiting client stays in the queue, so the
            // listening socket stays "ready". Without a pause, poll() would wake up
            // again at once, and the loop would use 100% CPU.
            std::cerr << "accept: no free file descriptors, pausing for "
                      << kAcceptRetryDelayMs << " ms" << std::endl;
            accept_paused_ = true;
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != ECONNABORTED && errno != EINTR) {
            std::cerr << "accept failed: " << std::system_category().message(errno) << std::endl;
        }
        return;
    }

    if (clients_.size() >= kMaxClients) {
        // Same as Redis: tell the client why, then close the connection.
        // This is a best-effort send, so we do not check the result.
        constexpr std::string_view kReply = "-ERR max number of clients reached\r\n";
        ::send(socket.get(), kReply.data(), kReply.size(), 0);
        return;
    }

    int client_fd = socket.get();
    clients_.emplace(client_fd, Client{Connection(std::move(socket)), resp::CommandParser()});
    commands_.add_client(client_fd);
    std::cout << "Client connected (fd " << client_fd << ")" << std::endl;
}

void Server::serve_client(int client_fd, short ready_events) {
    auto found = clients_.find(client_fd);
    if (found == clients_.end()) {
        return;
    }
    Connection& connection = found->second.connection;

    // We also read from a waiting client. Its new commands stay in the buffer, but
    // we must see when it disconnects, so that BLPOP does not give it an element.
    bool can_read = (ready_events & (POLLIN | POLLHUP | POLLERR)) != 0;
    if (can_read && !connection.is_closing()) {
        try {
            if (!connection.receive()) {
                remove_client(client_fd, "disconnected");
                return;
            }
        } catch (const std::system_error& error) {
            remove_client(client_fd, error.what());
            return;
        }
    }

    process_client(client_fd);
}

void Server::process_client(int client_fd) {
    auto found = clients_.find(client_fd);
    if (found == clients_.end()) {
        return;
    }
    Client& client = found->second;
    Connection& connection = client.connection;

    try {
        // Run the commands and send the replies. If the OS takes all replies at once,
        // we can continue with the commands that waited for the reply limit.
        while (true) {
            bool waiting_for_output = run_commands(client_fd, client);

            // We check after the parser ran, because the parser makes copies of the new
            // bytes. We count the raw bytes and these copies, so that the limit is true.
            if (connection.input().size() + client.parser.buffered_bytes() > kMaxInputBufferSize) {
                connection.queue_reply(resp::error("ERR Protocol error: request is too big"));
                connection.close_after_flush();
            }

            connection.flush();
            if (!waiting_for_output || connection.has_pending_output()) {
                break;
            }
        }

        if (connection.is_closing() && !connection.has_pending_output()) {
            remove_client(client_fd, "closed after an error");
        }
    } catch (const std::system_error& error) {
        // A problem with one client (for example, "Connection reset by peer")
        // must not stop the server for all other clients.
        remove_client(client_fd, error.what());
    }
}

bool Server::run_commands(int client_fd, Client& client) {
    Connection& connection = client.connection;

    // TCP is a stream: the input buffer can hold zero, one, or many commands,
    // and the last command can be incomplete. We run each complete command.
    while (!connection.is_closing() && !client.blocked) {
        // A client can pipeline many commands with large replies in one small packet.
        // We stop here, and continue when the client has read its replies.
        if (connection.pending_output_size() >= kMaxPendingOutput) {
            return true;
        }

        resp::ParseResult parsed = client.parser.parse(connection.input());

        if (parsed.status == resp::ParseStatus::kIncomplete) {
            break;
        }
        if (parsed.status == resp::ParseStatus::kError) {
            // After bad bytes, we cannot know where the next command starts.
            // Redis sends the error and closes the connection, and so do we.
            connection.queue_reply(resp::error("ERR " + parsed.error));
            connection.close_after_flush();
            break;
        }

        connection.consume_input(parsed.bytes_consumed);
        std::optional<std::string> reply = commands_.execute(client_fd, parsed.arguments);
        commands_.count_processed_bytes(client_fd, parsed.bytes_consumed);
        if (reply) {
            connection.queue_reply(*reply);
        } else {
            client.blocked = true;
        }

        // Like Redis, we give pushed elements to waiting clients after each command,
        // so that the next command in this pipeline sees the list after that.
        deliver_unblocked_replies();
        deliver_outgoing();
    }
    return false;
}

void Server::add_master_link(FileDescriptor socket, std::string_view received) {
    int fd = socket.get();
    auto [entry, added] = clients_.emplace(fd, Client{Connection(std::move(socket)), resp::CommandParser()});
    entry->second.connection.add_input(received);
    std::cout << "Connected to the master (fd " << fd << ")" << std::endl;
    process_client(fd);  // Run the commands that arrived during the handshake.
}

void Server::deliver_outgoing() {
    for (DeferredReply& message : commands_.take_outgoing()) {
        auto found = clients_.find(message.client);
        if (found == clients_.end()) {
            continue;
        }
        Connection& connection = found->second.connection;
        if (connection.is_closing()) {
            continue;  // Already marked to be dropped.
        }
        connection.queue_reply(message.reply);
        if (connection.pending_output_size() > kMaxReplicaOutput) {
            connection.close_after_flush();  // Stop reading from it, and send nothing more.
            clients_to_drop_.emplace_back(message.client, "dropped: the replica does not read fast enough");
            continue;
        }
        try {
            connection.flush();  // Send now. What the OS does not take waits for POLLOUT.
        } catch (const std::system_error& error) {
            // Not now: this can be the client whose command is running.
            connection.close_after_flush();
            clients_to_drop_.emplace_back(message.client, error.what());
        }
    }
}

void Server::deliver_unblocked_replies() {
    for (DeferredReply& unblocked : commands_.take_unblocked_replies(CommandHandler::Clock::now())) {
        auto found = clients_.find(unblocked.client);
        if (found == clients_.end()) {
            continue;
        }
        found->second.blocked = false;
        found->second.connection.queue_reply(unblocked.reply);
        clients_to_resume_.push_back(unblocked.client);
    }
}

void Server::remove_client(int client_fd, std::string_view reason) {
    commands_.forget_client(client_fd);
    // Erasing the Connection runs its destructor, which closes the socket.
    clients_.erase(client_fd);
    std::cout << "Client " << reason << " (fd " << client_fd << ")" << std::endl;
}

}  // namespace blazedb
