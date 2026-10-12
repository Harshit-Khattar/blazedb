#pragma once

#include <string>
#include <string_view>

#include "file_descriptor.hpp"

namespace blazedb {

// One connected client. Owns the client's socket and closes it on destruction.
class Connection {
public:
    explicit Connection(FileDescriptor socket);

    // Waits for data from the client and returns the bytes that arrived.
    // Returns an empty string when the client has closed the connection.
    std::string read_some();

    // Sends every byte of `data`. The OS can accept fewer bytes than we ask,
    // so this keeps sending until nothing is left.
    void write_all(std::string_view data);

private:
    FileDescriptor socket_;
};

}  // namespace blazedb
