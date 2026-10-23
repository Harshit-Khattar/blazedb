#pragma once

#include <cstdint>
#include <deque>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "command_handler.hpp"
#include "connection.hpp"
#include "file_descriptor.hpp"
#include "resp.hpp"

namespace blazedb {

class Server {
public:
    // Creates a TCP socket on all network interfaces, binds it to `port`,
    // and starts listening. Throws std::system_error if any step fails.
    // `commands` runs the commands that the clients send.
    Server(std::uint16_t port, CommandHandler& commands);

    // Adds the connection of a replica to its master. The master sends commands on it,
    // like a client. `received` is the data that already arrived during the handshake.
    void add_master_link(FileDescriptor socket, std::string_view received);

    // Runs the event loop forever. One thread serves all clients: poll() tells us
    // which sockets are ready, and we serve only those sockets.
    void run();

private:
    struct Client {
        Connection connection;
        resp::CommandParser parser;
        // True while the client waits in a blocking command (BLPOP). A waiting
        // client gets no more commands run until it has its reply.
        bool blocked = false;
    };

    void accept_client();
    void serve_client(int client_fd, short ready_events);

    // Runs the client's buffered commands, sends the replies, and closes the client
    // if necessary.
    void process_client(int client_fd);

    // Returns true if it stopped because too many replies wait to be sent.
    bool run_commands(int client_fd, Client& client);

    // Gives the replies to clients that stopped waiting, and marks them so that
    // their buffered commands run later in this loop iteration.
    void deliver_unblocked_replies();

    // Queues the messages that commands made for other connections, and sends them.
    void deliver_outgoing();

    // How long poll() can sleep: until the next BLPOP timeout, or forever.
    int poll_timeout_ms() const;

    void remove_client(int client_fd, std::string_view reason);

    FileDescriptor listen_socket_;
    CommandHandler& commands_;

    // All connected clients, by their file descriptor.
    std::unordered_map<int, Client> clients_;

    // Connections to close at a safe point of the event loop. A client must never be
    // removed in the middle of another client's command: run_commands() can still be
    // using it.
    std::vector<std::pair<int, std::string>> clients_to_drop_;  // fd, reason

    // Clients that just stopped waiting. We run their buffered commands at the end of
    // the loop iteration, not at once, so that one command never runs inside another.
    std::deque<int> clients_to_resume_;

    // True after accept() failed because the process has no free file descriptors.
    bool accept_paused_ = false;
};

}  // namespace blazedb
