#include "aof.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <system_error>

#include "resp.hpp"

namespace blazedb::aof {

namespace {

[[noreturn]] void fail(const std::string& message) {
    throw std::runtime_error("AOF: " + message);
}

std::string read_whole_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        fail("cannot read " + path.string());
    }
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// Writes `content` to a new file. A temporary file and a rename make the change atomic:
// after a crash, the file has the old content or the new content, never half of it.
void write_file_atomically(const std::filesystem::path& path, const std::string& content) {
    std::filesystem::path temporary = path;
    temporary += ".tmp";
    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file << content;
        if (!file.flush()) {
            fail("cannot write " + temporary.string());
        }
    }
    std::filesystem::rename(temporary, path);
}

std::filesystem::path manifest_path(const Config& config) {
    return directory(config) / (*config.find("appendfilename") + ".manifest");
}

}  // namespace

const ManifestEntry* Manifest::incremental() const {
    for (const ManifestEntry& entry : entries) {
        if (entry.type == 'i') {
            return &entry;
        }
    }
    return nullptr;
}

Manifest parse_manifest(std::string_view text) {
    Manifest manifest;
    std::istringstream lines{std::string(text)};
    std::string line;

    while (std::getline(lines, line)) {
        if (line.empty() || line.starts_with('#')) {
            continue;
        }
        // "file <name>" first, and then pairs of "<field> <value>". Redis can add more
        // fields (for example "startoffset"), so unknown fields are skipped.
        std::istringstream words(line);
        std::string keyword;
        ManifestEntry entry;
        if (!(words >> keyword >> entry.file) || keyword != "file") {
            fail("manifest line is not valid: '" + line + "'");
        }
        bool has_type = false;
        std::string field;
        std::string value;
        while (words >> field >> value) {
            if (field == "seq") {
                auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), entry.sequence);
                if (error != std::errc{} || end != value.data() + value.size()) {
                    fail("manifest sequence number is not valid: '" + value + "'");
                }
            } else if (field == "type") {
                if (value != "b" && value != "h" && value != "i") {
                    fail("manifest file type is not valid: '" + value + "'");
                }
                entry.type = value.front();
                has_type = true;
            }
        }
        if (!has_type) {
            fail("manifest line has no type: '" + line + "'");
        }
        manifest.entries.push_back(std::move(entry));
    }
    return manifest;
}

std::filesystem::path directory(const Config& config) {
    return std::filesystem::path(*config.find("dir")) / *config.find("appenddirname");
}

Manifest prepare(const Config& config) {
    std::filesystem::create_directories(directory(config));

    std::filesystem::path manifest_file = manifest_path(config);
    if (std::filesystem::exists(manifest_file)) {
        return parse_manifest(read_whole_file(manifest_file));
    }

    // First start with AOF: an empty log file, and a manifest that names it.
    std::string incremental_name = *config.find("appendfilename") + ".1.incr.aof";
    std::ofstream(directory(config) / incremental_name, std::ios::binary | std::ios::app);
    std::string line = "file " + incremental_name + " seq 1 type i\n";
    write_file_atomically(manifest_file, line);
    return parse_manifest(line);
}

Writer::SyncPolicy Writer::parse_sync_policy(const std::string& appendfsync) {
    if (appendfsync == "always") {
        return SyncPolicy::kAlways;
    }
    if (appendfsync == "no") {
        return SyncPolicy::kNever;
    }
    return SyncPolicy::kEverySecond;
}

Writer::Writer(const std::filesystem::path& path, SyncPolicy policy)
    // O_APPEND: every write goes to the end of the file, also if the file grew meanwhile.
    : file_(::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644)),
      path_(path),
      policy_(policy),
      last_sync_(std::chrono::steady_clock::now()) {
    if (!file_.is_valid()) {
        fail("cannot open " + path.string() + ": " + std::strerror(errno));
    }
}

void Writer::append(const std::vector<std::vector<std::string>>& commands) {
    std::string bytes;
    for (const std::vector<std::string>& command : commands) {
        bytes += resp::array(command);
    }

    std::string_view remaining = bytes;
    while (!remaining.empty()) {
        ssize_t written = ::write(file_.get(), remaining.data(), remaining.size());
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            fail("cannot write to " + path_.string() + ": " + std::strerror(errno));
        }
        remaining.remove_prefix(static_cast<std::size_t>(written));
    }

    auto now = std::chrono::steady_clock::now();
    if (policy_ == SyncPolicy::kAlways ||
        (policy_ == SyncPolicy::kEverySecond && now - last_sync_ >= std::chrono::seconds(1))) {
        sync();
        last_sync_ = now;
    }
}

void Writer::sync() {
#ifdef __APPLE__
    // On macOS, fsync() only gives the data to the disk drive, which can still keep it in
    // its own cache. F_FULLFSYNC waits until it is really stored. Redis does the same.
    int result = ::fcntl(file_.get(), F_FULLFSYNC);
#else
    int result = ::fdatasync(file_.get());
#endif
    if (result != 0) {
        fail("cannot sync " + path_.string() + ": " + std::strerror(errno));
    }
}

}  // namespace blazedb::aof
