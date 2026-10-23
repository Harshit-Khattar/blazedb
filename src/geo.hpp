#pragma once

#include <cstdint>
#include <optional>
#include <vector>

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

// The rectangle of all points that have the same geohash: its "cell".
struct Area {
    double min_longitude;
    double max_longitude;
    double min_latitude;
    double max_latitude;
};
Area decode_area(std::uint64_t hash, int step = kMaxStep);

// The center of the cell, which GEOPOS returns. The geohash keeps about 0.6 m of
// precision, so this is close to the stored point, but not exactly the same.
Coordinates decode(std::uint64_t hash);

// The distance in meters on the surface of the Earth (the Haversine formula), with the
// same Earth radius as Redis.
double distance(const Coordinates& a, const Coordinates& b);

// A range of sorted-set scores: from `min` (included) to `max` (not included).
struct ScoreRange {
    std::uint64_t min;
    std::uint64_t max;
};

// The score ranges that contain every point within `radius_meters` of `center`: the
// cell of the center and its 8 neighbors, at a precision where the cells are larger
// than the radius. Some of the points in these cells are farther away, so the caller
// must still check the distance of each one.
std::vector<ScoreRange> search_ranges(const Coordinates& center, double radius_meters);

}  // namespace blazedb::geo
