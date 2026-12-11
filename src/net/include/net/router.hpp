#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "net/http_types.hpp"

namespace swarm::net {

using RouteId = std::uint32_t;
inline constexpr RouteId kInvalidRouteId = static_cast<RouteId>(-1);
inline constexpr std::size_t kMaxPathBytes = 8192;
inline constexpr std::size_t kMaxRouteSegments = 32;

struct RouteMatch {
    RouteId id = kInvalidRouteId;
    std::unordered_map<std::string, std::string> params;
};

// Percent-decodes a request path once. Rejects invalid escapes, NUL, encoded
// slash (%2f), empty middle segments, "." and "..". A trailing slash and the
// root path "/" are preserved.
[[nodiscard]] std::optional<std::string> percent_decode_path(std::string_view raw_path);

// Matches already-decoded paths (Request::path). Patterns use {name} as a
// whole segment; a static segment always wins over a parameter. Handlers are
// attached by HttpServer using the returned RouteId.
class Router {
   public:
    RouteId add(HttpMethod method, std::string_view pattern);

    [[nodiscard]] std::optional<RouteMatch> match(HttpMethod method, std::string_view path) const;
    [[nodiscard]] std::optional<RouteMatch> match_any(std::string_view path) const;
    [[nodiscard]] std::vector<HttpMethod> allowed_methods(std::string_view path) const;

    [[nodiscard]] std::size_t size() const { return routes_.size(); }
    void clear();

   private:
    struct Segment {
        bool parameter = false;
        std::string value{};  // static text or parameter name
    };

    struct Route {
        RouteId id = kInvalidRouteId;
        HttpMethod method = HttpMethod::Other;
        std::string pattern;
        std::vector<Segment> segments;
        std::vector<std::uint8_t> specificity;  // 1 = static, 0 = parameter
        std::size_t order = 0;
    };

    static std::optional<std::vector<Segment>> compile_pattern(std::string_view pattern);
    static std::optional<RouteMatch> try_match(const Route& route, const std::vector<std::string_view>& segments);

    std::vector<Route> routes_;
    std::size_t next_id_ = 0;
    std::size_t next_order_ = 0;
};

}  // namespace swarm::net
