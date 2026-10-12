#pragma once

#include <cerrno>
#include <system_error>

namespace blazedb {

// Throws the error that the last failed OS call wrote to errno.
// `operation` names the call, so the message reads like "bind: Address already in use".
[[noreturn]] inline void throw_errno(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

}  // namespace blazedb
