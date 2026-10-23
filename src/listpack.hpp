#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// A listpack is the compact format in which Redis keeps small lists, small sorted sets and
// stream entries: one block of bytes with all the elements in a row. An RDB file stores
// a listpack as one string, so BlazeDB must decode it to load the files of real Redis.
//
//   [total bytes: 4] [element count: 2] [element] [element] ... [0xFF]
//
// Each element is [encoding + data] [backlen]. The encoding says if the element is a
// number or a string, and how many bytes it has. The backlen is the size of the
// element again, so that Redis can also walk the listpack from the end.
namespace blazedb::listpack {

// Returns the elements of a listpack, in order. Numbers come back as decimal text,
// for example "-15". Throws std::runtime_error if the bytes are not a valid listpack.
std::vector<std::string> decode(std::string_view bytes);

// Builds a listpack, one element at a time.
class Builder {
public:
    // Adds a string element.
    void add(std::string_view text);

    // Adds a number element, in the smallest encoding that holds it.
    void add(std::int64_t number);

    // The number of bytes of the elements so far.
    std::size_t size() const { return elements_.size(); }

    // Returns the complete listpack: header, elements and end marker.
    // Throws std::runtime_error if it is larger than 4 GB (the header cannot say it).
    std::string finish() const;

private:
    void add_backlen(std::size_t element_size);

    std::string elements_;
    std::size_t count_ = 0;
};

}  // namespace blazedb::listpack
