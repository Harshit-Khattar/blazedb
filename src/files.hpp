#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

// File helpers for the snapshot (RDB) and the log (AOF).
namespace blazedb::files {

// Reads the whole file with one read() of its size. Returns nullopt if the file does
// not exist. Throws std::runtime_error for other errors.
std::optional<std::string> read(const std::filesystem::path& path);

// Replaces the file at `path` with `content` so that a crash leaves the old file or the
// new file, never half of one: write a new temporary file, sync it to the disk, rename
// it over `path`, and sync the directory, so that the rename itself is on the disk.
//
// The temporary file is created with O_EXCL | O_NOFOLLOW: if anything already exists at
// its name (also a symbolic link that another user put there), it is not followed or
// reused. The mode is 0600, because the data can be private.
void write_atomically(const std::filesystem::path& path, std::string_view content);

}  // namespace blazedb::files
