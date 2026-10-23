#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "config.hpp"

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

    // The file that new commands are appended to, or nullptr.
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

}  // namespace blazedb::aof
