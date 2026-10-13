#include "server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>

#include <cerrno>
#include <iostream>
#include <system_error>
#include <utility>
#include <vector>

#include "errors.hpp"

namespace blazedb {

namespace {

// How many finished connections the OS keeps in its queue until accept() takes them.
constexpr int kListenBacklog = 128;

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
}

void Server::run(const RequestHandler& handle_request) {
    std::vector<pollfd> watched_sockets;

    while (true) {
        // Build the list of sockets for poll(): the listening socket first, then each client.
        // POLLIN means "tell me when there is something to read".
        watched_sockets.clear();
        watched_sockets.push_back({listen_socket_.get(), POLLIN, 0});
        for (const auto& [client_fd, client] : clients_) {
            watched_sockets.push_back({client_fd, POLLIN, 0});
        }

        // Sleep until at least one socket is ready. -1 means "no timeout".
        if (::poll(watched_sockets.data(), watched_sockets.size(), -1) < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw_errno("poll");
        }

        // poll() wrote the result of each socket into its `revents` field.
        // 0 means "nothing happened on this socket".
        for (const pollfd& socket : watched_sockets) {
            if (socket.revents == 0) {
                continue;
            }
            if (socket.fd == listen_socket_.get()) {
                accept_client();
            } else {
                serve_client(socket.fd, handle_request);
            }
        }
    }
}

void Server::accept_client() {
    // We do not need the client's address yet, so we pass nullptr for it.
    FileDescriptor socket(::accept(listen_socket_.get(), nullptr, nullptr));
    if (!socket.is_valid()) {
        // The client can disconnect before we accept it. That must not stop the server.
        std::cerr << "accept failed: " << std::system_category().message(errno) << std::endl;
        return;
    }

    int client_fd = socket.get();
    clients_.emplace(client_fd, Connection(std::move(socket)));
    std::cout << "Client connected (fd " << client_fd << ")" << std::endl;
}

void Server::serve_client(int client_fd, const RequestHandler& handle_request) {
    Connection& client = clients_.at(client_fd);

    try {
        std::string request = client.read_some();
        if (request.empty()) {
            // Erasing the Connection runs its destructor, which closes the socket.
            clients_.erase(client_fd);
            std::cout << "Client disconnected (fd " << client_fd << ")" << std::endl;
            return;
        }
        client.write_all(handle_request(request));
    } catch (const std::system_error& error) {
        // A problem with one client (for example, "Connection reset by peer")
        // must not stop the server for all other clients.
        std::cerr << "Dropping client (fd " << client_fd << "): " << error.what() << std::endl;
        clients_.erase(client_fd);
    }
}

}  // namespace blazedb
