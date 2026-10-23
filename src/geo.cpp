#include "geo.hpp"

namespace blazedb::geo {

namespace {

// Puts the 32 bits of `even` on the even bit positions and the 32 bits of `odd` on the
// odd positions of a 64-bit number ("bit interleaving"). Each step moves groups of bits
// apart: 16 bits, then 8, 4, 2 and 1.
std::uint64_t interleave(std::uint32_t even, std::uint32_t odd) {
    constexpr std::uint64_t kMasks[] = {0x5555555555555555ULL, 0x3333333333333333ULL, 0x0F0F0F0F0F0F0F0FULL,
                                        0x00FF00FF00FF00FFULL, 0x0000FFFF0000FFFFULL};
    constexpr unsigned kShifts[] = {1, 2, 4, 8, 16};
    std::uint64_t x = even;
    std::uint64_t y = odd;
    for (int i = 4; i >= 0; --i) {
        x = (x | (x << kShifts[i])) & kMasks[i];
        y = (y | (y << kShifts[i])) & kMasks[i];
    }
    return x | (y << 1);
}

}  // namespace

bool is_valid(const Coordinates& point) {
    return point.longitude >= kMinLongitude && point.longitude <= kMaxLongitude &&
           point.latitude >= kMinLatitude && point.latitude <= kMaxLatitude;
}

std::uint64_t encode(const Coordinates& point, int step) {
    // The position of each coordinate in its range, from 0 to 1, as a `step`-bit number.
    double latitude_offset = (point.latitude - kMinLatitude) / (kMaxLatitude - kMinLatitude);
    double longitude_offset = (point.longitude - kMinLongitude) / (kMaxLongitude - kMinLongitude);
    auto cells = static_cast<double>(1ULL << step);
    return interleave(static_cast<std::uint32_t>(latitude_offset * cells),
                      static_cast<std::uint32_t>(longitude_offset * cells));
}

}  // namespace blazedb::geo
