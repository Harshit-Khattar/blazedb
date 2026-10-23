#include "geo.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace blazedb::geo {

namespace {

// Redis's values.
constexpr double kEarthRadiusMeters = 6372797.560856;
constexpr double kMercatorMax = 20037726.37;  // Half of the Earth's width, in meters.

double to_radians(double degrees) { return degrees * std::numbers::pi / 180.0; }
double to_degrees(double radians) { return radians * 180.0 / std::numbers::pi; }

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

// The reverse of interleave(): the even bits go into the low 32 bits of the result, and
// the odd bits into the high 32 bits.
std::uint64_t deinterleave(std::uint64_t value) {
    constexpr std::uint64_t kMasks[] = {0x5555555555555555ULL, 0x3333333333333333ULL, 0x0F0F0F0F0F0F0F0FULL,
                                        0x00FF00FF00FF00FFULL, 0x0000FFFF0000FFFFULL, 0x00000000FFFFFFFFULL};
    constexpr unsigned kShifts[] = {0, 1, 2, 4, 8, 16};
    std::uint64_t x = value;
    std::uint64_t y = value >> 1;
    for (int i = 0; i < 6; ++i) {
        x = (x | (x >> kShifts[i])) & kMasks[i];
        y = (y | (y >> kShifts[i])) & kMasks[i];
    }
    return x | (y << 32);
}

// Moves a geohash one cell east (+1) or west (-1), with bit arithmetic on the longitude
// bits only (the odd positions), as in Redis. At the edge, it wraps around.
std::uint64_t move_longitude(std::uint64_t hash, int step, int direction) {
    std::uint64_t longitude_bits = hash & 0xAAAAAAAAAAAAAAAAULL;
    std::uint64_t latitude_bits = hash & 0x5555555555555555ULL;
    std::uint64_t filler = 0x5555555555555555ULL >> (64 - step * 2);
    if (direction > 0) {
        longitude_bits += filler + 1;
    } else {
        longitude_bits = (longitude_bits | filler) - (filler + 1);
    }
    longitude_bits &= 0xAAAAAAAAAAAAAAAAULL >> (64 - step * 2);
    return longitude_bits | latitude_bits;
}

// The same for north (+1) and south (-1), on the latitude bits (the even positions).
std::uint64_t move_latitude(std::uint64_t hash, int step, int direction) {
    std::uint64_t longitude_bits = hash & 0xAAAAAAAAAAAAAAAAULL;
    std::uint64_t latitude_bits = hash & 0x5555555555555555ULL;
    std::uint64_t filler = 0xAAAAAAAAAAAAAAAAULL >> (64 - step * 2);
    if (direction > 0) {
        latitude_bits += filler + 1;
    } else {
        latitude_bits = (latitude_bits | filler) - (filler + 1);
    }
    latitude_bits &= 0x5555555555555555ULL >> (64 - step * 2);
    return longitude_bits | latitude_bits;
}

// The precision at which one cell is larger than the search radius (Redis's estimate).
int estimate_step(double radius_meters, double latitude) {
    if (radius_meters == 0) {
        return kMaxStep;
    }
    int step = 1;
    while (radius_meters < kMercatorMax) {
        radius_meters *= 2;
        ++step;
    }
    step -= 2;  // A little larger, so that the 9 cells cover the circle in most cases.
    // Near the poles, the cells are narrower in meters, so we use larger cells.
    if (latitude > 66 || latitude < -66) {
        --step;
        if (latitude > 80 || latitude < -80) {
            --step;
        }
    }
    return std::clamp(step, 1, kMaxStep);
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

Area decode_area(std::uint64_t hash, int step) {
    std::uint64_t parts = deinterleave(hash);
    auto latitude_cell = static_cast<double>(static_cast<std::uint32_t>(parts));
    auto longitude_cell = static_cast<double>(static_cast<std::uint32_t>(parts >> 32));
    auto cells = static_cast<double>(1ULL << step);
    double latitude_range = kMaxLatitude - kMinLatitude;
    double longitude_range = kMaxLongitude - kMinLongitude;
    return Area{
        kMinLongitude + (longitude_cell / cells) * longitude_range,
        kMinLongitude + ((longitude_cell + 1) / cells) * longitude_range,
        kMinLatitude + (latitude_cell / cells) * latitude_range,
        kMinLatitude + ((latitude_cell + 1) / cells) * latitude_range,
    };
}

Coordinates decode(std::uint64_t hash) {
    Area area = decode_area(hash);
    return Coordinates{
        std::clamp((area.min_longitude + area.max_longitude) / 2, kMinLongitude, kMaxLongitude),
        std::clamp((area.min_latitude + area.max_latitude) / 2, kMinLatitude, kMaxLatitude),
    };
}

double distance(const Coordinates& a, const Coordinates& b) {
    double longitude_a = to_radians(a.longitude);
    double longitude_b = to_radians(b.longitude);
    double v = std::sin((longitude_b - longitude_a) / 2);
    if (v == 0.0) {
        // The same longitude: the distance is along a meridian only.
        return kEarthRadiusMeters * std::fabs(to_radians(b.latitude) - to_radians(a.latitude));
    }
    double latitude_a = to_radians(a.latitude);
    double latitude_b = to_radians(b.latitude);
    double u = std::sin((latitude_b - latitude_a) / 2);
    double h = u * u + std::cos(latitude_a) * std::cos(latitude_b) * v * v;
    return 2.0 * kEarthRadiusMeters * std::asin(std::sqrt(h));
}

std::vector<ScoreRange> search_ranges(const Coordinates& center, double radius_meters) {
    // The bounding box of the circle, in degrees.
    double latitude_delta = to_degrees(radius_meters / kEarthRadiusMeters);
    double longitude_delta_top =
        to_degrees(radius_meters / kEarthRadiusMeters / std::cos(to_radians(center.latitude + latitude_delta)));
    double longitude_delta_bottom =
        to_degrees(radius_meters / kEarthRadiusMeters / std::cos(to_radians(center.latitude - latitude_delta)));
    bool southern = center.latitude < 0;
    double min_longitude = center.longitude - (southern ? longitude_delta_bottom : longitude_delta_top);
    double max_longitude = center.longitude + (southern ? longitude_delta_bottom : longitude_delta_top);
    double min_latitude = center.latitude - latitude_delta;
    double max_latitude = center.latitude + latitude_delta;

    // The center's cell and its 8 neighbors: [center, north, south, east, west, NE, NW, SE, SW].
    int step = estimate_step(radius_meters, center.latitude);
    std::uint64_t hash = 0;
    std::uint64_t cells[9];
    auto compute = [&] {
        hash = encode(center, step);
        std::uint64_t north = move_latitude(hash, step, 1);
        std::uint64_t south = move_latitude(hash, step, -1);
        cells[0] = hash;
        cells[1] = north;
        cells[2] = south;
        cells[3] = move_longitude(hash, step, 1);
        cells[4] = move_longitude(hash, step, -1);
        cells[5] = move_longitude(north, step, 1);
        cells[6] = move_longitude(north, step, -1);
        cells[7] = move_longitude(south, step, 1);
        cells[8] = move_longitude(south, step, -1);
    };
    compute();

    // Near the edge of its cell, the circle can reach past a neighbor. Then larger cells are needed.
    bool too_small = decode_area(cells[1], step).max_latitude < max_latitude ||
                     decode_area(cells[2], step).min_latitude > min_latitude ||
                     decode_area(cells[3], step).max_longitude < max_longitude ||
                     decode_area(cells[4], step).min_longitude > min_longitude;
    if (step > 1 && too_small) {
        --step;
        compute();
    }

    // A neighbor on a side that the circle cannot reach is not needed.
    bool use[9] = {true, true, true, true, true, true, true, true, true};
    if (step >= 2) {
        Area area = decode_area(hash, step);
        if (area.min_latitude < min_latitude) {
            use[2] = use[8] = use[7] = false;  // south, south-west, south-east
        }
        if (area.max_latitude > max_latitude) {
            use[1] = use[5] = use[6] = false;  // north, north-east, north-west
        }
        if (area.min_longitude < min_longitude) {
            use[4] = use[8] = use[6] = false;  // west, south-west, north-west
        }
        if (area.max_longitude > max_longitude) {
            use[3] = use[7] = use[5] = false;  // east, south-east, north-east
        }
    }

    // Each cell is a range of 52-bit scores: all the hashes that start with its bits.
    std::vector<ScoreRange> ranges;
    int shift = 2 * (kMaxStep - step);
    for (int i = 0; i < 9; ++i) {
        if (!use[i]) {
            continue;
        }
        ScoreRange range{cells[i] << shift, (cells[i] + 1) << shift};
        // With a large radius, two neighbors can be the same cell. Read each one once.
        bool seen = std::ranges::any_of(ranges, [&](const ScoreRange& r) { return r.min == range.min; });
        if (!seen) {
            ranges.push_back(range);
        }
    }
    return ranges;
}

}  // namespace blazedb::geo
