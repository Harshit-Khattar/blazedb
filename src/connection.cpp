#include "connection.hpp"

#include <sys/socket.h>

#include <array>
#include <cerrno>
#include <utility>

#include "errors.hpp"

namespace blazedb {

namespace {

// We read at most this much on each wake-up, so that one busy client cannot
// keep the event loop away from the other clients. Redis uses the same size.
constexpr std::size_t kReadChunkSize = 16 * 1024;

bool would_block(int error) {
    return error == EAGAIN || error == EWOULDBLOCK;
}

}  // namespace

Connection::Connection(FileDescriptor socket) : socket_(std::move(socket)) {
    socket_.set_non_blocking();
}

bool Connection::receive() {
    std::array<char, kReadChunkSize> chunk;

    while (true) {
        ssize_t bytes_read = ::recv(socket_.get(), chunk.data(), chunk.size(), 0);
        if (bytes_read > 0) {
            input_.append(chunk.data(), static_cast<std::size_t>(bytes_read));
            return true;
        }
        if (bytes_read == 0) {
            return false;
        }
        if (would_block(errno)) {
            return true;
        }
        if (errno != EINTR) {
            throw_errno("recv");
        }
    }
}

void Connection::flush() {
    while (!output_.empty()) {
        ssize_t bytes_sent = ::send(socket_.get(), output_.data(), output_.size(), 0);
        if (bytes_sent >= 0) {
            output_.erase(0, static_cast<std::size_t>(bytes_sent));
            continue;
        }
        if (would_block(errno)) {
            return;
        }
        if (errno != EINTR) {
            throw_errno("send");
        }
    }
}

}  // namespace blazedb
