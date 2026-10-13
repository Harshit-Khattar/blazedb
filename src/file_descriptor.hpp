#pragma once

#include <fcntl.h>
#include <unistd.h>

#include <utility>

#include "errors.hpp"

namespace blazedb {

// Owns a POSIX file descriptor and closes it when the object goes out of scope.
// It is move-only, because two owners would close the same descriptor twice.
class FileDescriptor {
public:
    FileDescriptor() = default;
    explicit FileDescriptor(int fd) : fd_(fd) {}

    ~FileDescriptor() { reset(); }

    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;

    FileDescriptor(FileDescriptor&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

    FileDescriptor& operator=(FileDescriptor&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }

    int get() const { return fd_; }
    bool is_valid() const { return fd_ >= 0; }

    // In non-blocking mode, a read or write that cannot finish now does not wait.
    // It fails at once with EAGAIN, and we try again when poll() says the fd is ready.
    void set_non_blocking() {
        int flags = ::fcntl(fd_, F_GETFL, 0);
        if (flags < 0 || ::fcntl(fd_, F_SETFL, flags | O_NONBLOCK) < 0) {
            throw_errno("fcntl(O_NONBLOCK)");
        }
    }

private:
    void reset() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    int fd_ = -1;
};

}  // namespace blazedb
