#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "file_descriptor.hpp"

namespace blazedb {

// One connected client: its socket, the bytes it sent that we did not use yet,
// and the replies that the OS did not take yet. No function here ever waits.
class Connection {
public:
    // Takes ownership of a connected socket and switches it to non-blocking mode.
    explicit Connection(FileDescriptor socket);

    // Reads the bytes that the OS has now and adds them to the input buffer.
    // Returns false when the client has closed the connection.
    bool receive();

    // Bytes from the client that are not used yet. They can end in the middle of a command.
    std::string_view input() const { return std::string_view(input_).substr(input_start_); }
    void consume_input(std::size_t count);

    // Adds bytes that were received before this object existed (the replica's handshake
    // can read the first commands of its master together with the snapshot).
    void add_input(std::string_view bytes) { input_.append(bytes); }

    // Adds a reply to the output buffer. flush() sends it.
    void queue_reply(std::string_view reply) { output_.append(reply); }

    // Sends as much of the output buffer as the OS takes now. The rest stays in the
    // buffer, and we try again when poll() says that the socket is writable.
    void flush();

    bool has_pending_output() const { return pending_output_size() > 0; }
    std::size_t pending_output_size() const { return output_.size() - output_start_; }

    // After an error, we send the remaining replies and then close the connection.
    void close_after_flush() { closing_ = true; }
    bool is_closing() const { return closing_; }

private:
    FileDescriptor socket_;
    // Used bytes stay at the front of each buffer, and a start index skips them.
    // Erasing the front after each command would move all the remaining bytes each
    // time, which gets very slow for large buffers.
    std::string input_;
    std::size_t input_start_ = 0;
    std::string output_;
    std::size_t output_start_ = 0;

    bool closing_ = false;
};

}  // namespace blazedb
