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

// Removes the used bytes when they are at least half of the buffer. Each byte is then
// moved at most a few times in total, not once for each command.
void compact(std::string& buffer, std::size_t& start) {
    if (start == buffer.size()) {
        buffer.clear();
        start = 0;
    } else if (start >= buffer.size() / 2) {
        buffer.erase(0, start);
        start = 0;
    }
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

void Connection::consume_input(std::size_t count) {
    input_start_ += count;
    compact(input_, input_start_);
}

void Connection::flush() {
    while (has_pending_output()) {
        ssize_t bytes_sent = ::send(socket_.get(), output_.data() + output_start_, pending_output_size(), 0);
        if (bytes_sent >= 0) {
            output_start_ += static_cast<std::size_t>(bytes_sent);
            compact(output_, output_start_);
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
