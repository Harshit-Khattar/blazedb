// The GEO commands. Locations are stored in a sorted set, with the geohash as the score.

#include <cstdio>
#include <string>
#include <vector>

#include "command_helpers.hpp"
#include "commands.hpp"
#include "geo.hpp"
#include "resp.hpp"

namespace blazedb {

namespace {

// The same text as Redis, with 6 decimals: "invalid longitude,latitude pair 200.000000,100.000000".
std::string invalid_pair(const geo::Coordinates& point) {
    char text[128];
    std::snprintf(text, sizeof(text), "ERR invalid longitude,latitude pair %f,%f", point.longitude, point.latitude);
    return resp::error(text);
}

}  // namespace

// GEOADD key longitude latitude member [longitude latitude member ...]
// Adds locations. Like Redis, it is a ZADD with the geohash of each location as the score.
std::string CommandExecutor::geoadd(const std::vector<std::string>& arguments) {
    if (arguments.size() < 5) {
        return wrong_number_of_arguments("geoadd");
    }
    if ((arguments.size() - 2) % 3 != 0) {
        return resp::error("ERR syntax error");
    }

    std::vector<std::string> zadd_arguments{"ZADD", arguments[1]};
    for (std::size_t i = 2; i < arguments.size(); i += 3) {
        std::optional<double> longitude = parse_double(arguments[i]);
        std::optional<double> latitude = parse_double(arguments[i + 1]);
        if (!longitude || !latitude) {
            return resp::error("ERR value is not a valid float");
        }
        geo::Coordinates point{*longitude, *latitude};
        if (!geo::is_valid(point)) {
            return invalid_pair(point);
        }
        zadd_arguments.push_back(format_double(static_cast<double>(geo::encode(point))));
        zadd_arguments.push_back(arguments[i + 2]);
    }
    // ZADD also writes the change to the AOF log and to the replicas, as a ZADD.
    return zadd(zadd_arguments);
}

}  // namespace blazedb
