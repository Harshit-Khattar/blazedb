// The GEO commands. Locations are stored in a sorted set, with the geohash as the score.

#include <algorithm>
#include <cstdio>
#include <optional>
#include <string>
#include <variant>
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

// Meters in one unit, or nullopt for an unknown unit.
std::optional<double> meters_per_unit(const std::string& unit) {
    std::string name = to_upper(unit);
    if (name == "M") return 1.0;
    if (name == "KM") return 1000.0;
    if (name == "FT") return 0.3048;
    if (name == "MI") return 1609.34;
    return std::nullopt;
}

std::string unsupported_unit() {
    return resp::error("ERR unsupported unit provided. please use M, KM, FT, MI");
}

std::string format_distance(double value) {
    char text[64];
    std::snprintf(text, sizeof(text), "%.4f", value);  // Redis prints 4 decimals.
    return text;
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

// GEOPOS key [member ...]
// Returns [longitude, latitude] for each member, or a null array for a missing one.
std::string CommandExecutor::geopos(const std::vector<std::string>& arguments) {
    if (arguments.size() < 2) {
        return wrong_number_of_arguments("geopos");
    }
    Value* value = database_.find(arguments[1]);
    const SortedSet* set = value ? std::get_if<SortedSet>(value) : nullptr;
    if (value && !set) {
        return wrong_type();
    }

    std::string reply = resp::array_header(arguments.size() - 2);
    for (auto member = arguments.begin() + 2; member != arguments.end(); ++member) {
        std::optional<double> score = set ? set->score(*member) : std::nullopt;
        if (!score) {
            reply += resp::null_array();
            continue;
        }
        geo::Coordinates point = geo::decode(static_cast<std::uint64_t>(*score));
        reply += resp::array_header(2) + resp::bulk_string(format_double(point.longitude)) +
                 resp::bulk_string(format_double(point.latitude));
    }
    return reply;
}

// GEODIST key member1 member2 [M | KM | FT | MI]
// Returns the distance between two members, with 4 decimals, or nil.
std::string CommandExecutor::geodist(const std::vector<std::string>& arguments) {
    if (arguments.size() < 4 || arguments.size() > 5) {
        return wrong_number_of_arguments("geodist");
    }
    std::optional<double> unit = arguments.size() == 5 ? meters_per_unit(arguments[4]) : 1.0;
    if (!unit) {
        return unsupported_unit();
    }
    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::null_bulk_string();
    }
    auto* set = std::get_if<SortedSet>(value);
    if (!set) {
        return wrong_type();
    }
    std::optional<double> first = set->score(arguments[2]);
    std::optional<double> second = set->score(arguments[3]);
    if (!first || !second) {
        return resp::null_bulk_string();
    }
    double meters = geo::distance(geo::decode(static_cast<std::uint64_t>(*first)),
                                  geo::decode(static_cast<std::uint64_t>(*second)));
    return resp::bulk_string(format_distance(meters / *unit));
}

// GEOSEARCH key FROMLONLAT longitude latitude | FROMMEMBER member
//           BYRADIUS radius M|KM|FT|MI [ASC | DESC]
// Returns the members within the radius of the center. Without ASC or DESC, the order
// is the order of the geohash cells, as in Redis.
std::string CommandExecutor::geosearch(const std::vector<std::string>& arguments) {
    if (arguments.size() < 7) {
        return wrong_number_of_arguments("geosearch");
    }

    std::optional<geo::Coordinates> center;
    std::optional<std::string> center_member;
    std::optional<double> radius_meters;
    int order = 0;  // 0 = none, 1 = ascending distance, -1 = descending
    for (std::size_t i = 2; i < arguments.size(); ++i) {
        std::string option = to_upper(arguments[i]);
        std::size_t left = arguments.size() - i - 1;  // Arguments after this option.
        if (option == "FROMLONLAT" && left >= 2) {
            std::optional<double> longitude = parse_double(arguments[i + 1]);
            std::optional<double> latitude = parse_double(arguments[i + 2]);
            if (!longitude || !latitude) {
                return resp::error("ERR value is not a valid float");
            }
            center = geo::Coordinates{*longitude, *latitude};
            if (!geo::is_valid(*center)) {
                return invalid_pair(*center);
            }
            i += 2;
        } else if (option == "FROMMEMBER" && left >= 1) {
            center_member = arguments[++i];
        } else if (option == "BYRADIUS" && left >= 2) {
            std::optional<double> radius = parse_double(arguments[i + 1]);
            if (!radius) {
                return resp::error("ERR need numeric radius");
            }
            if (*radius < 0) {
                return resp::error("ERR radius cannot be negative");
            }
            std::optional<double> unit = meters_per_unit(arguments[i + 2]);
            if (!unit) {
                return unsupported_unit();
            }
            radius_meters = *radius * *unit;
            i += 2;
        } else if (option == "ASC") {
            order = 1;
        } else if (option == "DESC") {
            order = -1;
        } else {
            // BYBOX, COUNT, ANY, WITHCOORD, WITHDIST and WITHHASH are not supported yet.
            return resp::error("ERR syntax error");
        }
    }
    if (center.has_value() == center_member.has_value()) {
        return resp::error("ERR exactly one of FROMMEMBER or FROMLONLAT can be specified for GEOSEARCH");
    }
    if (!radius_meters) {
        return resp::error("ERR exactly one of BYRADIUS and BYBOX arguments must be provided for GEOSEARCH command");
    }

    Value* value = database_.find(arguments[1]);
    if (!value) {
        return resp::array_header(0);
    }
    auto* set = std::get_if<SortedSet>(value);
    if (!set) {
        return wrong_type();
    }
    if (center_member) {
        std::optional<double> score = set->score(*center_member);
        if (!score) {
            return resp::error("ERR could not decode requested zset member");
        }
        center = geo::decode(static_cast<std::uint64_t>(*score));
    }

    // Read only the 9 cells around the center, then check the exact distance.
    std::vector<std::pair<double, std::string>> found;  // distance, member
    for (const geo::ScoreRange& range : geo::search_ranges(*center, *radius_meters)) {
        for (auto& [member, score] :
             set->range_by_score(static_cast<double>(range.min), static_cast<double>(range.max))) {
            double meters = geo::distance(*center, geo::decode(static_cast<std::uint64_t>(score)));
            if (meters <= *radius_meters) {
                found.emplace_back(meters, std::move(member));
            }
        }
    }
    if (order != 0) {
        std::ranges::stable_sort(found, [order](const auto& a, const auto& b) {
            return order > 0 ? a.first < b.first : a.first > b.first;
        });
    }

    std::string reply = resp::array_header(found.size());
    for (const auto& [meters, member] : found) {
        reply += resp::bulk_string(member);
    }
    return reply;
}

}  // namespace blazedb
