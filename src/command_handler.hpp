#pragma once

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace blazedb {

// The server identifies each client with this number. It is the client's socket fd.
using ClientId = int;

// A reply for a client that waited in a blocking command, for example BLPOP.
struct DeferredReply {
    ClientId client;
    std::string reply;
};

// What the server needs from the command layer. The server only moves bytes, and
// the command layer decides what each command does.
class CommandHandler {
public:
    using Clock = std::chrono::steady_clock;

    virtual ~CommandHandler() = default;

    // Runs one command for `client`. Returns the RESP reply, or nullopt if the command
    // makes the client wait. A waiting client gets its reply later, from
    // take_unblocked_replies(). An empty reply means "send nothing back" (for example,
    // for REPLCONF ACK from a replica).
    virtual std::optional<std::string> execute(ClientId client, const std::vector<std::string>& arguments) = 0;

    // Returns the replies for waiting clients that can continue now, because their
    // data arrived or their timeout passed. Each client is in the result once at most.
    virtual std::vector<DeferredReply> take_unblocked_replies(Clock::time_point now) = 0;

    // The earliest time when a waiting client times out, or nullopt if none has a timeout.
    // The server uses it to decide how long poll() can sleep.
    virtual std::optional<Clock::time_point> next_timeout() const = 0;

    // Messages for other connections that commands made, for example the stream of
    // changes that a master sends to its replicas. The server queues them.
    virtual std::vector<DeferredReply> take_outgoing() = 0;

    // The server reports the size in bytes of each command that it ran for `client`.
    // A replica uses it to know its position in the master's stream.
    virtual void count_processed_bytes(ClientId client, std::size_t bytes) = 0;

    // A new client connected.
    virtual void add_client(ClientId client) = 0;

    // The client disconnected. If it waits, it must stop waiting, so that no element
    // is given to a client that is not there.
    virtual void forget_client(ClientId client) = 0;
};

}  // namespace blazedb
