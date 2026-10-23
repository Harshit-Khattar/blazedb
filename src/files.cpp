#include "files.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>

#include "file_descriptor.hpp"

namespace blazedb::files {

namespace {

[[noreturn]] void fail(const std::string& what, const std::filesystem::path& path, int error) {
    throw std::runtime_error(what + " " + path.string() + ": " + std::strerror(error));
}

// Forces the data of `fd` to the disk. On macOS, fsync() only gives it to the drive,
// which can keep it in its own cache; F_FULLFSYNC waits until it is stored.
bool sync(int fd) {
#ifdef __APPLE__
    return ::fcntl(fd, F_FULLFSYNC) == 0 || ::fsync(fd) == 0;
#else
    return ::fsync(fd) == 0;
#endif
}

void write_all(int fd, std::string_view content, const std::filesystem::path& path) {
    while (!content.empty()) {
        ssize_t written = ::write(fd, content.data(), content.size());
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            fail("cannot write", path, errno);
        }
        content.remove_prefix(static_cast<std::size_t>(written));
    }
}

}  // namespace

std::optional<std::string> read(const std::filesystem::path& path) {
    FileDescriptor file(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (!file.is_valid()) {
        if (errno == ENOENT) {
            return std::nullopt;
        }
        fail("cannot open", path, errno);
    }
    struct stat info {};
    if (::fstat(file.get(), &info) != 0) {
        fail("cannot read the size of", path, errno);
    }

    std::string content(static_cast<std::size_t>(info.st_size), '\0');
    std::size_t done = 0;
    while (done < content.size()) {
        ssize_t received = ::read(file.get(), content.data() + done, content.size() - done);
        if (received < 0 && errno == EINTR) {
            continue;
        }
        if (received < 0) {
            fail("cannot read", path, errno);
        }
        if (received == 0) {
            break;  // The file became shorter while we read it.
        }
        done += static_cast<std::size_t>(received);
    }
    content.resize(done);
    return content;
}

void write_atomically(const std::filesystem::path& path, std::string_view content) {
    std::filesystem::path temporary = path;
    temporary += ".tmp-" + std::to_string(::getpid());

    constexpr int kFlags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC;
    FileDescriptor file(::open(temporary.c_str(), kFlags, 0600));
    if (!file.is_valid() && errno == EEXIST) {
        // A file from an earlier crash with the same process id, or something that another
        // user put there. unlink() removes the name only (a link, not its target), and then
        // O_EXCL makes a new file.
        ::unlink(temporary.c_str());
        file = FileDescriptor(::open(temporary.c_str(), kFlags, 0600));
    }
    if (!file.is_valid()) {
        fail("cannot create", temporary, errno);
    }

    try {
        write_all(file.get(), content, temporary);
        if (!sync(file.get())) {
            fail("cannot sync", temporary, errno);
        }
    } catch (...) {
        ::unlink(temporary.c_str());
        throw;
    }
    file = FileDescriptor();  // Close it before the rename.

    if (::rename(temporary.c_str(), path.c_str()) != 0) {
        int error = errno;
        ::unlink(temporary.c_str());
        fail("cannot rename the new file to", path, error);
    }

    // The rename changes the directory. Sync it too, so that a power loss cannot undo it.
    std::filesystem::path directory = path.has_parent_path() ? path.parent_path() : ".";
    FileDescriptor directory_fd(::open(directory.c_str(), O_RDONLY | O_CLOEXEC));
    if (directory_fd.is_valid()) {
        sync(directory_fd.get());
    }
}

}  // namespace blazedb::files
