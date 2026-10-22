#include "rdb.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace blazedb::rdb {

namespace {

// The first byte of each item in the file says what follows.
constexpr std::uint8_t kOpExpireSeconds = 0xFD;       // The next key expires at this Unix time (s).
constexpr std::uint8_t kOpExpireMilliseconds = 0xFC;  // The next key expires at this Unix time (ms).
constexpr std::uint8_t kOpAuxiliary = 0xFA;   // A metadata field: name and value.
constexpr std::uint8_t kOpResizeDb = 0xFB;    // Hash table sizes (a hint, we do not need it).
constexpr std::uint8_t kOpSelectDb = 0xFE;    // The keys that follow are in this database.
constexpr std::uint8_t kOpEndOfFile = 0xFF;   // The end. An 8-byte CRC-64 checksum follows.
constexpr std::uint8_t kTypeString = 0x00;    // A key with a string value.

// CRC-64 with the "Jones" polynomial, the checksum that Redis writes at the end of an RDB
// file. A table of 256 values lets us process one byte in each step.
std::uint64_t crc64(std::string_view bytes) {
    static const std::array<std::uint64_t, 256> table = [] {
        // The bits of 0xad93d23594c935a9 in reverse order, because this CRC reads the
        // lowest bit of each byte first.
        constexpr std::uint64_t kReflectedPolynomial = 0x95ac9329ac4bc9b5;
        std::array<std::uint64_t, 256> values{};
        for (std::uint64_t byte = 0; byte < 256; ++byte) {
            std::uint64_t crc = byte;
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc & 1) ? (crc >> 1) ^ kReflectedPolynomial : crc >> 1;
            }
            values[byte] = crc;
        }
        return values;
    }();

    std::uint64_t crc = 0;
    for (char byte : bytes) {
        crc = table[(crc ^ static_cast<std::uint8_t>(byte)) & 0xFF] ^ (crc >> 8);
    }
    return crc;
}

[[noreturn]] void fail(const std::string& message) {
    throw std::runtime_error("RDB file: " + message);
}

// Reads the RDB bytes from the start to the end, one item at a time.
class Reader {
public:
    explicit Reader(std::string_view data) : data_(data) {}

    std::uint8_t read_byte() {
        if (position_ >= data_.size()) {
            fail("unexpected end of the file");
        }
        return static_cast<std::uint8_t>(data_[position_++]);
    }

    std::string_view read_bytes(std::size_t count) {
        if (data_.size() - position_ < count) {
            fail("unexpected end of the file");
        }
        std::string_view bytes = data_.substr(position_, count);
        position_ += count;
        return bytes;
    }

    // An unsigned number with the smallest byte first (little-endian).
    std::size_t position() const { return position_; }

    std::uint64_t read_little_endian(std::size_t byte_count) {
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < byte_count; ++i) {
            value |= static_cast<std::uint64_t>(read_byte()) << (8 * i);
        }
        return value;
    }

    // An unsigned number with the biggest byte first (big-endian).
    std::uint64_t read_big_endian(std::size_t byte_count) {
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < byte_count; ++i) {
            value = (value << 8) | read_byte();
        }
        return value;
    }

    // A "length": the first two bits of the first byte say how it is stored.
    //   00xxxxxx            the length is the other 6 bits (0 to 63)
    //   01xxxxxx yyyyyyyy   the length is 14 bits (6 + 8), big-endian
    //   10000000 + 4 bytes  the length is a 32-bit big-endian number
    //   10000001 + 8 bytes  the length is a 64-bit big-endian number
    //   11xxxxxx            not a length: a special string format (see read_string)
    // Returns the length, and sets `special_format` for the last case.
    std::uint64_t read_length(bool& special_format) {
        std::uint8_t first = read_byte();
        special_format = false;
        switch (first >> 6) {
            case 0b00:
                return first & 0x3F;
            case 0b01:
                return (static_cast<std::uint64_t>(first & 0x3F) << 8) | read_byte();
            case 0b10:
                if (first == 0x80) {
                    return read_big_endian(4);
                }
                if (first == 0x81) {
                    return read_big_endian(8);
                }
                fail("unknown length format");
            default:
                special_format = true;
                return first & 0x3F;
        }
    }

    std::uint64_t read_length() {
        bool special_format = false;
        std::uint64_t length = read_length(special_format);
        if (special_format) {
            fail("expected a length, but found a string format");
        }
        return length;
    }

    // A string: its length, and then its bytes. Redis also stores small numbers as
    // numbers to save space, for example "123" as the 1-byte number 123.
    std::string read_string() {
        bool special_format = false;
        std::uint64_t length = read_length(special_format);
        if (!special_format) {
            return std::string(read_bytes(static_cast<std::size_t>(length)));
        }
        switch (length) {
            case 0:  // 8-bit signed number
                return std::to_string(static_cast<std::int8_t>(read_byte()));
            case 1:  // 16-bit signed number, little-endian
                return std::to_string(static_cast<std::int16_t>(read_little_endian(2)));
            case 2:  // 32-bit signed number, little-endian
                return std::to_string(static_cast<std::int32_t>(read_little_endian(4)));
            case 3:
                fail("LZF-compressed strings are not supported");
            default:
                fail("unknown string format " + std::to_string(length));
        }
    }

private:
    std::string_view data_;
    std::size_t position_ = 0;
};

void read_header(Reader& reader) {
    // "REDIS" and a 4-digit version, for example "REDIS0011".
    std::string_view header = reader.read_bytes(9);
    if (!header.starts_with("REDIS")) {
        fail("not an RDB file (the header is not 'REDIS')");
    }
    for (char digit : header.substr(5)) {
        if (digit < '0' || digit > '9') {
            fail("the version number is not valid");
        }
    }
}

// The file stores Unix times, but the database uses steady_clock, which does not
// jump when the system clock changes. We convert with the distance from "now".
Database::Clock::time_point to_steady_time(std::uint64_t unix_milliseconds) {
    auto unix_now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch());
    auto remaining = std::chrono::milliseconds(static_cast<std::int64_t>(unix_milliseconds)) - unix_now;
    return Database::Clock::now() + remaining;
}

}  // namespace

void load(std::string_view data, Database& database) {
    Reader reader(data);
    read_header(reader);

    // BlazeDB has one database, like Redis database 0. Keys of other databases are read
    // (we must read them to find the next item) but not stored.
    std::uint64_t current_database = 0;

    // An expiry item comes just before the key that it belongs to.
    std::optional<std::uint64_t> expires_at_unix_ms;

    while (true) {
        std::uint8_t op = reader.read_byte();
        switch (op) {
            case kOpExpireMilliseconds:
                expires_at_unix_ms = reader.read_little_endian(8);
                break;
            case kOpExpireSeconds:
                expires_at_unix_ms = reader.read_little_endian(4) * 1000;
                break;
            case kOpAuxiliary:
                reader.read_string();  // The name, for example "redis-ver".
                reader.read_string();  // The value, for example "8.10.2".
                break;
            case kOpSelectDb:
                current_database = reader.read_length();
                break;
            case kOpResizeDb:
                reader.read_length();  // Number of keys.
                reader.read_length();  // Number of keys with an expiry.
                break;
            case kOpEndOfFile: {
                // The checksum covers every byte before it, including this 0xFF.
                std::uint64_t computed = crc64(data.substr(0, reader.position()));
                std::uint64_t stored = reader.read_little_endian(8);
                // Like Redis, 0 means that the writer did not calculate a checksum.
                if (stored != 0 && stored != computed) {
                    fail("the checksum is wrong, so the file is damaged");
                }
                return;
            }
            case kTypeString: {
                std::string key = reader.read_string();
                std::string value = reader.read_string();
                std::optional<std::uint64_t> expiry = std::exchange(expires_at_unix_ms, std::nullopt);
                if (current_database != 0) {
                    break;
                }
                if (!expiry) {
                    database.set(std::move(key), std::move(value));
                    break;
                }
                // Like Redis, a key that expired while the server was off is not loaded.
                Database::Clock::time_point expires_at = to_steady_time(*expiry);
                if (expires_at > Database::Clock::now()) {
                    database.set(std::move(key), std::move(value), expires_at);
                }
                break;
            }
            default:
                fail("value type or item " + std::to_string(op) + " is not supported");
        }
    }
}

void load_file(const std::filesystem::path& path, Database& database) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return;  // No snapshot yet: start with an empty database.
    }
    std::string data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    load(data, database);
}

}  // namespace blazedb::rdb
