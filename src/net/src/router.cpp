#include "net/router.hpp"

#include <algorithm>
#include <boost/algorithm/cxx11/all_of.hpp>
#include <boost/algorithm/string/classification.hpp>
#include <charconv>
#include <stdexcept>

namespace swarm::net {
namespace {

[[nodiscard]] bool is_static_segment_char(char value) {
    const auto byte = static_cast<unsigned char>(value);
    return byte >= 0x21 && byte != 0x7f && value != '{' && value != '}' && value != '?' && value != '#';
}

[[nodiscard]] bool is_parameter_name(std::string_view name) {
    if (name.empty()) {
        return false;
    }
    const auto is_name_char = boost::algorithm::is_alnum() || boost::algorithm::is_any_of("_");
    const auto first_char = boost::algorithm::is_alpha() || boost::algorithm::is_any_of("_");
    return first_char(name.front()) && boost::algorithm::all_of(name, is_name_char);
}

[[nodiscard]] std::vector<std::string_view> split_path(std::string_view path) {
    std::vector<std::string_view> segments;
    if (path.empty() || path.front() != '/' || path.size() > kMaxPathBytes) {
        return {};
    }

    std::size_t start = 1;
    while (true) {
        const auto slash = path.find('/', start);
        const auto segment = slash == std::string_view::npos ? path.substr(start) : path.substr(start, slash - start);
        if (segment.empty() && path.size() > 1 && slash != std::string_view::npos) {
            return {};  // empty middle segment
        }
        for (const char ch : segment) {
            const auto byte = static_cast<unsigned char>(ch);
            if (byte < 0x20 || byte == 0x7f) {
                return {};
            }
        }
        if (segment == "." || segment == "..") {
            return {};
        }
        segments.emplace_back(segment);
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    return segments;
}

}  // namespace

std::optional<std::string> percent_decode_path(std::string_view raw_path) {
    if (raw_path.empty() || raw_path.front() != '/' || raw_path.size() > kMaxPathBytes) {
        return std::nullopt;
    }

    std::string decoded;
    decoded.reserve(raw_path.size());
    for (std::size_t index = 0; index < raw_path.size(); ++index) {
        const char ch = raw_path[index];
        if (ch != '%') {
            decoded.push_back(ch);
            continue;
        }
        if (index + 2 >= raw_path.size()) {
            return std::nullopt;
        }
        const auto* first = raw_path.data() + index + 1;
        const auto* last = first + 2;
        unsigned int value = 0;
        const auto result = std::from_chars(first, last, value, 16);
        if (result.ec != std::errc{} || result.ptr != last) {
            return std::nullopt;
        }
        const auto byte = static_cast<unsigned char>(value);
        if (byte == 0 || byte == '/' || byte < 0x20 || byte == 0x7f) {
            return std::nullopt;
        }
        decoded.push_back(static_cast<char>(byte));
        index += 2;
    }

    if (split_path(decoded).empty()) {
        return std::nullopt;
    }
    return decoded;
}

std::optional<std::vector<Router::Segment>> Router::compile_pattern(std::string_view pattern) {
    const auto parts = split_path(pattern);
    if (parts.empty() || parts.size() > kMaxRouteSegments) {
        return std::nullopt;
    }

    std::vector<Segment> segments;
    segments.reserve(parts.size());
    std::vector<std::string_view> parameter_names;

    for (const auto part : parts) {
        const bool braced = part.size() >= 2 && part.front() == '{' && part.back() == '}';
        if (braced) {
            const auto name = part.substr(1, part.size() - 2);
            if (!is_parameter_name(name)) {
                return std::nullopt;
            }
            if (std::ranges::find(parameter_names, name) != parameter_names.end()) {
                return std::nullopt;
            }
            parameter_names.emplace_back(name);
            segments.push_back(Segment{true, std::string{name}});
            continue;
        }

        if (part.find('{') != std::string_view::npos || part.find('}') != std::string_view::npos) {
            return std::nullopt;
        }
        if (!boost::algorithm::all_of(part, is_static_segment_char)) {
            return std::nullopt;
        }
        segments.push_back(Segment{false, std::string{part}});
    }
    return segments;
}

RouteId Router::add(HttpMethod method, std::string_view pattern) {
    if (method != HttpMethod::Get && method != HttpMethod::Post) {
        throw std::invalid_argument("Router supports GET and POST only");
    }

    auto segments = compile_pattern(pattern);
    if (!segments.has_value()) {
        throw std::invalid_argument("Invalid route pattern");
    }

    for (const auto& route : routes_) {
        if (route.method != method || route.segments.size() != segments->size()) {
            continue;
        }
        bool same = true;
        for (std::size_t index = 0; index < route.segments.size(); ++index) {
            const auto& lhs = route.segments[index];
            const auto& rhs = (*segments)[index];
            if (lhs.parameter != rhs.parameter) {
                same = false;
                break;
            }
            if (!lhs.parameter && lhs.value != rhs.value) {
                same = false;
                break;
            }
        }
        if (same) {
            throw std::logic_error("Duplicate route");
        }
    }

    Route route;
    route.id = next_id_++;
    route.method = method;
    route.pattern = std::string{pattern};
    route.segments = std::move(*segments);
    route.order = next_order_++;
    route.specificity.reserve(route.segments.size());
    for (const auto& segment : route.segments) {
        route.specificity.push_back(segment.parameter ? 0 : 1);
    }

    const RouteId id = route.id;
    routes_.push_back(std::move(route));
    std::ranges::stable_sort(routes_, [](const Route& lhs, const Route& rhs) {
        const auto common = std::min(lhs.specificity.size(), rhs.specificity.size());
        for (std::size_t index = 0; index < common; ++index) {
            if (lhs.specificity[index] != rhs.specificity[index]) {
                return lhs.specificity[index] > rhs.specificity[index];
            }
        }
        if (lhs.specificity.size() != rhs.specificity.size()) {
            return lhs.specificity.size() > rhs.specificity.size();
        }
        return lhs.order < rhs.order;
    });
    return id;
}

std::optional<RouteMatch> Router::try_match(const Route& route, const std::vector<std::string_view>& segments) {
    if (route.segments.size() != segments.size()) {
        return std::nullopt;
    }

    RouteMatch match;
    match.id = route.id;
    for (std::size_t index = 0; index < route.segments.size(); ++index) {
        const auto& route_segment = route.segments[index];
        if (route_segment.parameter) {
            match.params.emplace(route_segment.value, std::string{segments[index]});
        } else if (route_segment.value != segments[index]) {
            return std::nullopt;
        }
    }
    return match;
}

std::optional<RouteMatch> Router::match(HttpMethod method, std::string_view path) const {
    const auto segments = split_path(path);
    if (segments.empty()) {
        return std::nullopt;
    }
    for (const auto& route : routes_) {
        if (route.method != method) {
            continue;
        }
        if (auto match = try_match(route, segments); match.has_value()) {
            return match;
        }
    }
    return std::nullopt;
}

std::optional<RouteMatch> Router::match_any(std::string_view path) const {
    const auto segments = split_path(path);
    if (segments.empty()) {
        return std::nullopt;
    }
    for (const auto& route : routes_) {
        if (auto match = try_match(route, segments); match.has_value()) {
            return match;
        }
    }
    return std::nullopt;
}

std::vector<HttpMethod> Router::allowed_methods(std::string_view path) const {
    std::vector<HttpMethod> methods;
    const auto segments = split_path(path);
    if (segments.empty()) {
        return methods;
    }
    for (const auto& route : routes_) {
        if (!try_match(route, segments).has_value()) {
            continue;
        }
        if (std::ranges::find(methods, route.method) == methods.end()) {
            methods.push_back(route.method);
        }
    }
    std::ranges::sort(methods,
                      [](HttpMethod lhs, HttpMethod rhs) { return static_cast<int>(lhs) < static_cast<int>(rhs); });
    return methods;
}

void Router::clear() {
    routes_.clear();
    next_id_ = 0;
    next_order_ = 0;
}

}  // namespace swarm::net
