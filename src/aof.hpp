#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <chrono>

#include "command_handler.hpp"
#include "config.hpp"
#include "database.hpp"
#include "file_descriptor.hpp"

// AOF (append-only file) persistence. The server writes every command that changes data
// to a log file. At startup, it runs the logged commands again to rebuild the data.
//
// The files are in <dir>/<appenddirname>/. A small text file, the manifest, lists the
// log files and their order. Redis uses the same layout since version 7.
namespace blazedb::aof {

// One line of the manifest: "file <name> seq <number> type <b|h|i>".
struct ManifestEntry {
    std::string file;
    std::uint64_t sequence = 0;
    // 'b' = base (a snapshot), 'h' = history (old, not used), 'i' = incremental (the log
    // of commands after the base).
    char type = 'i';
};

struct Manifest {
    std::vector<ManifestEntry> entries;

    // The file that new commands are appended to (the newest incremental file), or nullptr.
    const ManifestEntry* incremental() const;
};

// Parses the text of a manifest. Throws std::runtime_error if a line is not valid.
Manifest parse_manifest(std::string_view text);

// <dir>/<appenddirname>
std::filesystem::path directory(const Config& config);

// Prepares the AOF files at startup: makes the directory if it does not exist, and if
// there is no manifest yet, makes an empty incremental file and a manifest that names it.
// Returns the manifest. Throws on errors, because the server must not run without its log.
Manifest prepare(const Config& config);

// Rebuilds the data at startup from the files that the manifest lists: first the base
// file (an RDB snapshot), then every command of the incremental files, in order. Each
// command runs through `commands`, as if a client sent it. Returns how many commands ran.
//
// If the server stopped while it wrote the last command, that command is incomplete. It
// is ignored and cut off the file, as Redis does. A damaged file throws std::runtime_error.
std::size_t replay(const Config& config, const Manifest& manifest, Database& database, CommandHandler& commands);

// Appends commands to the incremental AOF file, in the same RESP format that clients send.
class Writer {
public:
    // When the written bytes are forced from the OS cache to the disk:
    enum class SyncPolicy {
        kAlways,       // After each write, before the client gets its reply. The safest.
        kEverySecond,  // At most once per second. A crash of the OS can lose 1 second.
        kNever,        // The OS decides. The fastest.
    };

    static SyncPolicy parse_sync_policy(const std::string& appendfsync);

    // Opens the file for appending, and makes it if it does not exist.
    Writer(const std::filesystem::path& path, SyncPolicy policy);

    // Appends the commands. Throws std::runtime_error if the disk does not accept them:
    // the server must stop, because it cannot keep its promise to save the data.
    void append(const std::vector<std::vector<std::string>>& commands);

private:
    void sync();

    FileDescriptor file_;
    std::filesystem::path path_;
    SyncPolicy policy_;
    std::chrono::steady_clock::time_point last_sync_;
};

}  // namespace blazedb::aof
