#include "rdb.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "command_helpers.hpp"
#include "files.hpp"
#include "listpack.hpp"

namespace blazedb::rdb {

namespace {

// The first byte of each item in the file says what follows.
constexpr std::uint8_t kOpExpireSeconds = 0xFD;       // The next key expires at this Unix time (s).
constexpr std::uint8_t kOpExpireMilliseconds = 0xFC;  // The next key expires at this Unix time (ms).
constexpr std::uint8_t kOpAuxiliary = 0xFA;   // A metadata field: name and value.
constexpr std::uint8_t kOpResizeDb = 0xFB;    // Hash table sizes (a hint, we do not need it).
constexpr std::uint8_t kOpSelectDb = 0xFE;    // The keys that follow are in this database.
constexpr std::uint8_t kOpEndOfFile = 0xFF;   // The end. An 8-byte CRC-64 checksum follows.

// The value types. Real Redis 8 writes lists and small sorted sets as listpacks (18, 17).
// BlazeDB writes the simple types (1, 5), which every Redis since 4.0 can load.
constexpr std::uint8_t kTypeString = 0;           // One string.
constexpr std::uint8_t kTypeList = 1;             // Length, then each element.
constexpr std::uint8_t kTypeSortedSet = 5;        // Size, then each member and its score.
constexpr std::uint8_t kTypeSortedSetListpack = 17;  // One listpack: member, score, member, ...
constexpr std::uint8_t kTypeListQuicklist = 18;   // Nodes. Each node is a listpack or one element.
constexpr std::uint8_t kTypeStream = 15;          // Listpack nodes of entries, then the last ID.
constexpr std::uint8_t kTypeStream2 = 19;         // Type 15 with more ID information (Redis 7).
constexpr std::uint8_t kTypeStream3 = 21;         // Type 19 with more consumer group data.
constexpr std::uint8_t kTypeStream4 = 26;         // Type 21 with idempotent producers (Redis 8).
constexpr std::uint8_t kTypeStream5 = 27;         // Type 26 with consumer group NACKs (Redis 8).

// The kinds of quicklist node.
constexpr std::uint64_t kNodePlain = 1;   // The node is one big element.
constexpr std::uint64_t kNodePacked = 2;  // The node is a listpack of elements.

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

// Redis compresses strings longer than 20 bytes with LZF. The compressed bytes are a
// sequence of instructions. A control byte below 32 means "copy the next ctrl + 1 bytes".
// Any other control byte means "repeat bytes that are already in the output": the top 3
// bits are the count (7 means "add the next byte"), and the low 5 bits and the next byte
// say how far back the copy starts.
std::string lzf_decompress(std::string_view input, std::size_t expected_size) {
    constexpr std::size_t kMaxStringSize = 512 * 1024 * 1024;  // The Redis limit for a string.
    if (expected_size > kMaxStringSize) {
        fail("compressed string is too large");
    }
    std::string output;
    output.reserve(expected_size);
    std::size_t position = 0;
    auto next_byte = [&]() -> std::size_t {
        if (position >= input.size()) {
            fail("compressed string ends too early");
        }
        return static_cast<std::uint8_t>(input[position++]);
    };

    while (position < input.size()) {
        std::size_t control = next_byte();
        if (control < 32) {
            std::size_t count = control + 1;
            if (input.size() - position < count) {
                fail("compressed string ends too early");
            }
            output.append(input.substr(position, count));
            position += count;
        } else {
            std::size_t count = control >> 5;
            if (count == 7) {
                count += next_byte();
            }
            count += 2;
            std::size_t distance = ((control & 0x1F) << 8) + next_byte() + 1;
            if (distance > output.size()) {
                fail("compressed string refers to data before its start");
            }
            // The source and the destination can overlap ("repeat the last byte 10 times"),
            // so copy one byte at a time.
            std::size_t from = output.size() - distance;
            for (std::size_t i = 0; i < count; ++i) {
                output.push_back(output[from + i]);
            }
        }
        if (output.size() > expected_size) {
            fail("compressed string is longer than its stated size");
        }
    }
    if (output.size() != expected_size) {
        fail("compressed string has the wrong size");
    }
    return output;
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
            case 3: {  // LZF-compressed: compressed size, real size, compressed bytes.
                std::uint64_t compressed_size = read_length();
                std::uint64_t real_size = read_length();
                return lzf_decompress(read_bytes(static_cast<std::size_t>(compressed_size)),
                                      static_cast<std::size_t>(real_size));
            }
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

double read_binary_double(Reader& reader) {
    return std::bit_cast<double>(reader.read_little_endian(8));
}

List read_list(Reader& reader) {
    List list;
    std::uint64_t length = reader.read_length();
    for (std::uint64_t i = 0; i < length; ++i) {
        list.push_back(reader.read_string());
    }
    return list;
}

List read_quicklist(Reader& reader) {
    List list;
    std::uint64_t node_count = reader.read_length();
    for (std::uint64_t i = 0; i < node_count; ++i) {
        std::uint64_t kind = reader.read_length();
        std::string node = reader.read_string();
        if (kind == kNodePlain) {
            list.push_back(std::move(node));
        } else if (kind == kNodePacked) {
            for (std::string& element : listpack::decode(node)) {
                list.push_back(std::move(element));
            }
        } else {
            fail("unknown quicklist node kind " + std::to_string(kind));
        }
    }
    return list;
}

SortedSet read_sorted_set(Reader& reader) {
    SortedSet set;
    std::uint64_t size = reader.read_length();
    for (std::uint64_t i = 0; i < size; ++i) {
        std::string member = reader.read_string();
        double score = read_binary_double(reader);
        // NaN is not a valid score: it breaks the order, because every comparison is false.
        if (std::isnan(score)) {
            fail("a sorted set score is not a number");
        }
        set.add(member, score);
    }
    return set;
}

SortedSet read_sorted_set_listpack(Reader& reader) {
    std::vector<std::string> elements = listpack::decode(reader.read_string());
    if (elements.size() % 2 != 0) {
        fail("a sorted set listpack has a member without a score");
    }
    SortedSet set;
    for (std::size_t i = 0; i < elements.size(); i += 2) {
        std::optional<double> score = parse_double(elements[i + 1]);
        if (!score) {
            fail("a sorted set score is not a number");
        }
        set.add(elements[i], *score);
    }
    return set;
}

// A stream is stored as nodes. Each node is a listpack of up to 100 entries, and the
// "master ID" of the node (the ID of its first entry) is the node's name: 16 bytes,
// milliseconds and sequence, big-endian. Inside the listpack:
//
//   master entry:  [count] [deleted] [field count] [field 1] ... [field N] [0]
//   each entry:    [flags] [ms - master ms] [seq - master seq]
//                  [field count] [field] [value] ...    or only the values, with the
//                                                       SAMEFIELDS flag (same fields as
//                                                       the master entry)
//                  [element count of this entry]
//
// IDs are stored as differences from the master ID, so that they are small numbers.
constexpr std::int64_t kEntryDeleted = 1;
constexpr std::int64_t kEntrySameFields = 2;
constexpr std::size_t kStreamNodeMaxEntries = 100;  // The Redis default (stream-node-max-entries).

// Walks the elements of one stream node.
class NodeElements {
public:
    explicit NodeElements(std::vector<std::string> elements) : elements_(std::move(elements)) {}

    bool done() const { return next_ == elements_.size(); }

    std::string& text() {
        if (done()) {
            fail("a stream node ends too early");
        }
        return elements_[next_++];
    }

    std::int64_t number() {
        std::optional<long long> value = parse_integer(text());
        if (!value) {
            fail("a stream node has text where a number must be");
        }
        return *value;
    }

private:
    std::vector<std::string> elements_;
    std::size_t next_ = 0;
};

StreamId read_master_id(Reader& reader) {
    std::string key = reader.read_string();
    if (key.size() != 16) {
        fail("a stream node name is not 16 bytes");
    }
    Reader id_reader(key);
    StreamId id;
    id.milliseconds = id_reader.read_big_endian(8);
    id.sequence = id_reader.read_big_endian(8);
    return id;
}

void read_stream_node(Reader& reader, Stream& stream) {
    StreamId master_id = read_master_id(reader);
    NodeElements node(listpack::decode(reader.read_string()));

    node.number();  // The count of live entries.
    node.number();  // The count of deleted entries.
    std::int64_t master_field_count = node.number();
    std::vector<std::string> master_fields;
    for (std::int64_t i = 0; i < master_field_count; ++i) {
        master_fields.push_back(node.text());
    }
    if (node.number() != 0) {
        fail("the master entry of a stream node does not end with 0");
    }

    while (!node.done()) {
        std::int64_t flags = node.number();
        StreamEntry entry;
        // Unsigned addition: a difference can wrap around, as in Redis.
        entry.id.milliseconds = master_id.milliseconds + static_cast<std::uint64_t>(node.number());
        entry.id.sequence = master_id.sequence + static_cast<std::uint64_t>(node.number());
        if (flags & kEntrySameFields) {
            for (const std::string& field : master_fields) {
                entry.fields.emplace_back(field, std::move(node.text()));
            }
        } else {
            std::int64_t field_count = node.number();
            for (std::int64_t i = 0; i < field_count; ++i) {
                std::string field = std::move(node.text());
                entry.fields.emplace_back(std::move(field), std::move(node.text()));
            }
        }
        node.number();  // The element count, for readers that walk from the end.

        if (flags & kEntryDeleted) {
            continue;  // XDEL marks an entry as deleted. It stays in the node.
        }
        // Stream commands use binary search, so the entries must be in ID order.
        if (!stream.entries.empty() && entry.id <= stream.entries.back().id) {
            fail("the entries of a stream are not in ID order");
        }
        stream.entries.push_back(std::move(entry));
    }
}

Stream read_stream(Reader& reader, std::uint8_t type) {
    Stream stream;
    std::uint64_t node_count = reader.read_length();
    for (std::uint64_t i = 0; i < node_count; ++i) {
        read_stream_node(reader, stream);
    }

    std::uint64_t length = reader.read_length();
    stream.last_id.milliseconds = reader.read_length();
    stream.last_id.sequence = reader.read_length();
    if (type != kTypeStream) {
        reader.read_length();  // The first ID: milliseconds.
        reader.read_length();  // The first ID: sequence.
        reader.read_length();  // The largest deleted ID: milliseconds.
        reader.read_length();  // The largest deleted ID: sequence.
        reader.read_length();  // How many entries were ever added.
    }
    if (length != stream.entries.size()) {
        fail("a stream has a different number of entries than its length says");
    }
    if (!stream.entries.empty() && stream.entries.back().id > stream.last_id) {
        fail("a stream entry has an ID after the last ID of the stream");
    }
    if (reader.read_length() != 0) {
        fail("stream consumer groups are not supported");
    }
    if (type == kTypeStream4 || type == kTypeStream5) {
        // Settings and data of XADD IDMP, which BlazeDB does not have.
        reader.read_length();  // How long a producer's message IDs are kept (seconds).
        reader.read_length();  // How many message IDs are kept for each producer.
        if (reader.read_length() != 0) {
            fail("stream idempotent producers are not supported");
        }
        reader.read_length();  // How many message IDs were ever added.
        reader.read_length();  // How many duplicates were found.
    }
    return stream;
}

// Reads the value of a key of type `type`.
Value read_value(Reader& reader, std::uint8_t type) {
    switch (type) {
        case kTypeString:
            return reader.read_string();
        case kTypeList:
            return read_list(reader);
        case kTypeListQuicklist:
            return read_quicklist(reader);
        case kTypeSortedSet:
            return read_sorted_set(reader);
        case kTypeSortedSetListpack:
            return read_sorted_set_listpack(reader);
        case kTypeStream:
        case kTypeStream2:
        case kTypeStream3:
        case kTypeStream4:
        case kTypeStream5:
            return read_stream(reader, type);
        default:
            fail("value type or item " + std::to_string(type) + " is not supported");
    }
}

// An empty list or sorted set cannot exist: the last removal also removes the key.
// (An empty string or an empty stream is a valid value.)
bool is_empty_collection(const Value& value) {
    if (const auto* list = std::get_if<List>(&value)) {
        return list->empty();
    }
    if (const auto* set = std::get_if<SortedSet>(&value)) {
        return set->empty();
    }
    return false;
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
            default: {
                // Any other byte is the value type of a key.
                std::string key = reader.read_string();
                Value value = read_value(reader, op);
                std::optional<std::uint64_t> expiry = std::exchange(expires_at_unix_ms, std::nullopt);
                // Like Redis, skip an empty list or sorted set.
                if (current_database != 0 || is_empty_collection(value)) {
                    break;
                }
                if (!expiry) {
                    database.set(std::move(key), std::move(value));
                    break;
                }
                // Like Redis, a key that expired while the server was off is not loaded.
                Database::Clock::time_point expires_at =
                    Database::from_unix_milliseconds(static_cast<long long>(*expiry));
                if (expires_at > Database::Clock::now()) {
                    database.set(std::move(key), std::move(value), expires_at);
                }
                break;
            }
        }
    }
}

namespace {

// Builds the bytes of an RDB file: the same formats that the Reader reads.
class Writer {
public:
    void byte(std::uint8_t value) { bytes_ += static_cast<char>(value); }

    void little_endian(std::uint64_t value, std::size_t byte_count) {
        for (std::size_t i = 0; i < byte_count; ++i) {
            byte(static_cast<std::uint8_t>(value >> (8 * i)));
        }
    }

    void big_endian(std::uint64_t value, std::size_t byte_count) {
        for (std::size_t i = byte_count; i > 0; --i) {
            byte(static_cast<std::uint8_t>(value >> (8 * (i - 1))));
        }
    }

    // The smallest of the length formats that read_length() understands.
    void length(std::uint64_t value) {
        if (value < (1 << 6)) {
            byte(static_cast<std::uint8_t>(value));
        } else if (value < (1 << 14)) {
            byte(static_cast<std::uint8_t>(0x40 | (value >> 8)));
            byte(static_cast<std::uint8_t>(value & 0xFF));
        } else if (value <= 0xFFFFFFFFULL) {
            byte(0x80);
            big_endian(value, 4);
        } else {
            byte(0x81);
            big_endian(value, 8);
        }
    }

    void string(std::string_view text) {
        length(text.size());
        bytes_ += text;
    }

    std::string& bytes() { return bytes_; }

private:
    std::string bytes_;
};

// The listpack of one node: `entries` with the first one as the master entry.
std::string stream_node(std::span<const StreamEntry> entries) {
    const StreamId& master_id = entries.front().id;
    const StreamFields& master_fields = entries.front().fields;

    listpack::Builder node;
    node.add(static_cast<std::int64_t>(entries.size()));
    node.add(std::int64_t{0});  // No deleted entries.
    node.add(static_cast<std::int64_t>(master_fields.size()));
    for (const auto& [field, value] : master_fields) {
        node.add(field);
    }
    node.add(std::int64_t{0});

    for (const StreamEntry& entry : entries) {
        bool same_fields = std::ranges::equal(entry.fields, master_fields,
                                              [](const auto& a, const auto& b) { return a.first == b.first; });
        node.add(same_fields ? kEntrySameFields : std::int64_t{0});
        node.add(static_cast<std::int64_t>(entry.id.milliseconds - master_id.milliseconds));
        node.add(static_cast<std::int64_t>(entry.id.sequence - master_id.sequence));
        if (same_fields) {
            for (const auto& [field, value] : entry.fields) {
                node.add(value);
            }
        } else {
            node.add(static_cast<std::int64_t>(entry.fields.size()));
            for (const auto& [field, value] : entry.fields) {
                node.add(field);
                node.add(value);
            }
        }
        // The elements of this entry: flags, two ID parts, and the fields and values.
        std::size_t element_count = same_fields ? 3 + entry.fields.size() : 4 + 2 * entry.fields.size();
        node.add(static_cast<std::int64_t>(element_count));
    }
    return node.finish();
}

void write_stream(Writer& writer, const Stream& stream) {
    std::span<const StreamEntry> entries = stream.entries;
    std::size_t node_count = (entries.size() + kStreamNodeMaxEntries - 1) / kStreamNodeMaxEntries;
    writer.length(node_count);
    for (std::size_t start = 0; start < entries.size(); start += kStreamNodeMaxEntries) {
        std::span<const StreamEntry> chunk = entries.subspan(start, std::min(kStreamNodeMaxEntries, entries.size() - start));
        Writer name;
        name.big_endian(chunk.front().id.milliseconds, 8);
        name.big_endian(chunk.front().id.sequence, 8);
        writer.string(name.bytes());
        writer.string(stream_node(chunk));
    }
    writer.length(entries.size());
    writer.length(stream.last_id.milliseconds);
    writer.length(stream.last_id.sequence);
    writer.length(0);  // No consumer groups.
}

void write_value(Writer& writer, const std::string& key, const Value& value) {
    if (const auto* text = std::get_if<std::string>(&value)) {
        writer.byte(kTypeString);
        writer.string(key);
        writer.string(*text);
        return;
    }
    if (const auto* list = std::get_if<List>(&value)) {
        writer.byte(kTypeList);
        writer.string(key);
        writer.length(list->size());
        for (const std::string& element : *list) {
            writer.string(element);
        }
        return;
    }
    if (const auto* set = std::get_if<SortedSet>(&value)) {
        writer.byte(kTypeSortedSet);
        writer.string(key);
        writer.length(set->size());
        for (const auto& [member, score] : set->range_by_rank(0, set->size() - 1)) {
            writer.string(member);
            writer.little_endian(std::bit_cast<std::uint64_t>(score), 8);
        }
        return;
    }
    writer.byte(kTypeStream);
    writer.string(key);
    write_stream(writer, std::get<Stream>(value));
}

}  // namespace

std::string snapshot(const Database& database) {
    Writer writer;
    writer.bytes() = "REDIS0011";
    writer.byte(kOpAuxiliary);
    writer.string("redis-ver");
    writer.string("7.2.0");  // The RDB version 11 format is the one of Redis 7.2.
    writer.byte(kOpAuxiliary);
    writer.string("redis-bits");
    writer.string("64");

    std::size_t key_count = 0;
    std::size_t expiry_count = 0;
    database.for_each([&](const std::string&, const Value&, const std::optional<Database::Clock::time_point>& expires_at) {
        ++key_count;
        expiry_count += expires_at.has_value() ? 1 : 0;
    });
    writer.byte(kOpSelectDb);
    writer.length(0);
    writer.byte(kOpResizeDb);
    writer.length(key_count);
    writer.length(expiry_count);

    database.for_each([&](const std::string& key, const Value& value,
                          const std::optional<Database::Clock::time_point>& expires_at) {
        if (expires_at) {
            writer.byte(kOpExpireMilliseconds);
            writer.little_endian(static_cast<std::uint64_t>(Database::to_unix_milliseconds(*expires_at)), 8);
        }
        write_value(writer, key, value);
    });

    writer.byte(kOpEndOfFile);
    std::uint64_t checksum = crc64(writer.bytes());
    writer.little_endian(checksum, 8);
    return std::move(writer.bytes());
}

void save_file(const std::filesystem::path& path, const Database& database) {
    files::write_atomically(path, snapshot(database));
}

std::string empty_snapshot() {
    std::string snapshot = "REDIS0011";
    snapshot += static_cast<char>(kOpEndOfFile);
    std::uint64_t checksum = crc64(snapshot);
    for (int i = 0; i < 8; ++i) {
        snapshot += static_cast<char>((checksum >> (8 * i)) & 0xFF);  // little-endian
    }
    return snapshot;
}

void load_file(const std::filesystem::path& path, Database& database) {
    std::optional<std::string> data = files::read(path);
    if (!data) {
        return;  // No snapshot yet: start with an empty database.
    }
    load(*data, database);
}

}  // namespace blazedb::rdb
