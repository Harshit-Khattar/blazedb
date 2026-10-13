#include "server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>

#include <cerrno>
#include <iostream>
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

// While accept is paused, poll() wakes up after this time so that we can try again.
constexpr int kAcceptRetryDelayMs = 100;

}  // namespace

Server::Server(std::uint16_t port) : listen_socket_(::socket(AF_INET, SOCK_STREAM, 0)) {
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

void Server::run(const CommandHandler& handle_command) {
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

        // Sleep until at least one socket is ready. -1 means "no timeout".
        int timeout = accept_paused_ ? kAcceptRetryDelayMs : -1;
        if (::poll(watched_sockets.data(), watched_sockets.size(), timeout) < 0) {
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
                serve_client(socket.fd, socket.revents, handle_command);
            }
        }
    }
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
    std::cout << "Client connected (fd " << client_fd << ")" << std::endl;
}

void Server::serve_client(int client_fd, short ready_events, const CommandHandler& handle_command) {
    auto found = clients_.find(client_fd);
    if (found == clients_.end()) {
        return;
    }
    Connection& connection = found->second.connection;
    resp::CommandParser& parser = found->second.parser;

    try {
        bool can_read = (ready_events & (POLLIN | POLLHUP | POLLERR)) != 0;
        if (can_read && !connection.is_closing()) {
            if (!connection.receive()) {
                remove_client(client_fd, "disconnected");
                return;
            }
        }

        // Run the commands and send the replies. If the OS takes all replies at once,
        // we can continue with the commands that waited for the reply limit.
        while (true) {
            bool waiting_for_output = run_commands(connection, parser, handle_command);

            // We check after the parser ran, because the parser makes copies of the new
            // bytes. We count the raw bytes and these copies, so that the limit is true.
            if (connection.input().size() + parser.buffered_bytes() > kMaxInputBufferSize) {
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

bool Server::run_commands(Connection& connection, resp::CommandParser& parser, const CommandHandler& handle_command) {
    // TCP is a stream: the input buffer can hold zero, one, or many commands,
    // and the last command can be incomplete. We run each complete command.
    while (!connection.is_closing()) {
        // A client can pipeline many commands with large replies in one small packet.
        // We stop here, and continue when the client has read its replies.
        if (connection.pending_output_size() >= kMaxPendingOutput) {
            return true;
        }

        resp::ParseResult parsed = parser.parse(connection.input());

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
        connection.queue_reply(handle_command(parsed.arguments));
    }
    return false;
}

void Server::remove_client(int client_fd, std::string_view reason) {
    // Erasing the Connection runs its destructor, which closes the socket.
    clients_.erase(client_fd);
    std::cout << "Client " << reason << " (fd " << client_fd << ")" << std::endl;
}

}  // namespace blazedb
