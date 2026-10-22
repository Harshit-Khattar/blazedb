#pragma once

#include <string_view>

namespace blazedb {

// Returns true if `text` matches the glob-style `pattern`, with the same rules as Redis:
//   *       any number of characters (also none)
//   ?       exactly one character
//   [abc]   one of these characters. [a-z] is a range, and [^abc] means "not these".
//   \x      the character x itself (for example \* matches a star)
// KEYS and CONFIG GET use it.
bool glob_match(std::string_view pattern, std::string_view text, bool ignore_case = false);

}  // namespace blazedb
