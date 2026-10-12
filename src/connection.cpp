#include "connection.hpp"

#include <sys/socket.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <utility>

#include "errors.hpp"

namespace blazedb {

namespace {

constexpr std::size_t kReadBufferSize = 4096;

}  // namespace

Connection::Connection(FileDescriptor socket) : socket_(std::move(socket)) {}

std::string Connection::read_some() {
    std::array<char, kReadBufferSize> buffer;

    while (true) {
        ssize_t bytes_read = ::recv(socket_.get(), buffer.data(), buffer.size(), 0);
        if (bytes_read >= 0) {
            return std::string(buffer.data(), static_cast<std::size_t>(bytes_read));
        }
        // A signal interrupted the call before any data arrived, so try again.
        if (errno != EINTR) {
            throw_errno("recv");
        }
    }
}

void Connection::write_all(std::string_view data) {
    while (!data.empty()) {
        ssize_t bytes_sent = ::send(socket_.get(), data.data(), data.size(), 0);
        if (bytes_sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw_errno("send");
        }
        data.remove_prefix(static_cast<std::size_t>(bytes_sent));
    }
}

}  // namespace blazedb
