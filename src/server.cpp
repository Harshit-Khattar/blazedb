#include "server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cerrno>
#include <system_error>

namespace blazedb {

namespace {

// How many finished connections the OS keeps in its queue until accept() takes them.
constexpr int kListenBacklog = 128;

[[noreturn]] void throw_errno(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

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

FileDescriptor Server::accept_client() {
    // We do not need the client's address yet, so we pass nullptr for it.
    FileDescriptor client(::accept(listen_socket_.get(), nullptr, nullptr));
    if (!client.is_valid()) {
        throw_errno("accept");
    }
    return client;
}

}  // namespace blazedb
