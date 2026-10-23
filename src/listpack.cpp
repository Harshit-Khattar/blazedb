#include "listpack.hpp"

#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace blazedb::listpack {

namespace {

constexpr std::size_t kHeaderSize = 6;  // 4 bytes total size + 2 bytes element count.
constexpr std::uint8_t kEnd = 0xFF;

[[noreturn]] void fail(const std::string& message) {
    throw std::runtime_error("listpack: " + message);
}

// Reads the bytes of a listpack from the start, with a check before each read.
class Cursor {
public:
    explicit Cursor(std::string_view bytes) : bytes_(bytes) {}

    std::size_t position() const { return position_; }
    bool at_end() const { return position_ == bytes_.size(); }

    std::uint8_t byte() {
        if (position_ >= bytes_.size()) {
            fail("unexpected end");
        }
        return static_cast<std::uint8_t>(bytes_[position_++]);
    }

    std::string_view take(std::size_t count) {
        if (bytes_.size() - position_ < count) {
            fail("unexpected end");
        }
        std::string_view result = bytes_.substr(position_, count);
        position_ += count;
        return result;
    }

    std::uint64_t little_endian(std::size_t byte_count) {
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < byte_count; ++i) {
            value |= static_cast<std::uint64_t>(byte()) << (8 * i);
        }
        return value;
    }

private:
    std::string_view bytes_;
    std::size_t position_ = 0;
};

// A signed number of `bits` bits, stored in two's complement: when the highest bit is
// set, the number is negative.
std::int64_t sign_extend(std::uint64_t value, int bits) {
    if (bits < 64 && (value & (std::uint64_t{1} << (bits - 1)))) {
        return static_cast<std::int64_t>(value) - (std::int64_t{1} << bits);
    }
    return static_cast<std::int64_t>(value);
}

// The number of bytes of the backlen that follows an element of `element_size` bytes.
// Each backlen byte holds 7 bits of the size.
std::size_t backlen_size(std::size_t element_size) {
    if (element_size <= 127) {
        return 1;
    }
    if (element_size < 16383) {
        return 2;
    }
    if (element_size < 2097151) {
        return 3;
    }
    if (element_size < 268435455) {
        return 4;
    }
    return 5;
}

// Reads one element. The first bits of the first byte select the encoding:
//   0xxxxxxx                 a number from 0 to 127
//   10xxxxxx                 a string of up to 63 bytes
//   110xxxxx + 1 byte        a 13-bit signed number
//   1110xxxx + 1 byte        a string of up to 4095 bytes (12-bit length)
//   11110000 + 4 bytes       a string with a 32-bit length
//   11110001 / 0010 / 0011 / 0100: a 16 / 24 / 32 / 64-bit signed number
std::string read_element(Cursor& cursor, std::uint8_t first) {
    if ((first & 0x80) == 0) {
        return std::to_string(first);
    }
    if ((first & 0xC0) == 0x80) {
        return std::string(cursor.take(first & 0x3F));
    }
    if ((first & 0xE0) == 0xC0) {
        std::uint64_t value = (static_cast<std::uint64_t>(first & 0x1F) << 8) | cursor.byte();
        return std::to_string(sign_extend(value, 13));
    }
    if ((first & 0xF0) == 0xE0) {
        std::size_t length = (static_cast<std::size_t>(first & 0x0F) << 8) | cursor.byte();
        return std::string(cursor.take(length));
    }
    switch (first) {
        case 0xF0:
            return std::string(cursor.take(static_cast<std::size_t>(cursor.little_endian(4))));
        case 0xF1:
            return std::to_string(sign_extend(cursor.little_endian(2), 16));
        case 0xF2:
            return std::to_string(sign_extend(cursor.little_endian(3), 24));
        case 0xF3:
            return std::to_string(sign_extend(cursor.little_endian(4), 32));
        case 0xF4:
            return std::to_string(sign_extend(cursor.little_endian(8), 64));
        default:
            fail("unknown element encoding " + std::to_string(first));
    }
}

}  // namespace

std::vector<std::string> decode(std::string_view bytes) {
    Cursor cursor(bytes);
    if (bytes.size() < kHeaderSize + 1 || cursor.little_endian(4) != bytes.size()) {
        fail("the size in the header is wrong");
    }
    cursor.little_endian(2);  // The element count. We count the elements as we read them.

    std::vector<std::string> elements;
    while (true) {
        std::size_t start = cursor.position();
        std::uint8_t first = cursor.byte();
        if (first == kEnd) {
            break;
        }
        elements.push_back(read_element(cursor, first));
        cursor.take(backlen_size(cursor.position() - start));
    }
    if (!cursor.at_end()) {
        fail("bytes after the end marker");
    }
    return elements;
}

}  // namespace blazedb::listpack
