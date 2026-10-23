#pragma once

#include <cstdint>
#include <optional>

// Geohash: how Redis stores a location (longitude, latitude) as one sorted-set score.
namespace blazedb::geo {

// The valid coordinates. The latitude stops at about 85 degrees, because Redis uses the
// Web Mercator projection, which cannot show the poles.
constexpr double kMinLongitude = -180;
constexpr double kMaxLongitude = 180;
constexpr double kMinLatitude = -85.05112878;
constexpr double kMaxLatitude = 85.05112878;

// The precision: 26 bits for each coordinate, 52 bits in total. A double holds whole
// numbers up to 2^53 exactly, so the score is exact.
constexpr int kMaxStep = 26;

struct Coordinates {
    double longitude = 0;
    double latitude = 0;
};

bool is_valid(const Coordinates& point);

// The geohash of a point with `step` bits for each coordinate. The latitude bits are on
// the even bit positions and the longitude bits on the odd ones, so nearby points
// usually get nearby numbers.
std::uint64_t encode(const Coordinates& point, int step = kMaxStep);

}  // namespace blazedb::geo
