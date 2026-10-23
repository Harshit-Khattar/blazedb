#pragma once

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

}  // namespace blazedb::listpack
