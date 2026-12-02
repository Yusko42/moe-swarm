#include "net/endpoint.hpp"

#include <charconv>
#include <cstddef>
#include <limits>

namespace swarm::net {
namespace {

[[nodiscard]] bool parse_decimal(std::string_view text, std::uint32_t& value) {
    if (text.empty() || text.size() > 5) {
        return false;
    }
    if (text.size() > 1 && text.front() == '0') {
        return false;  // avoid ambiguous octal-looking values
    }
    std::uint32_t parsed = 0;
    const auto* first = text.data();
    const auto* last = first + text.size();
    const auto result = std::from_chars(first, last, parsed);
    if (result.ec != std::errc{} || result.ptr != last) {
        return false;
    }
    value = parsed;
    return true;
}

[[nodiscard]] bool parse_octet(std::string_view text, std::uint32_t& value) {
    if (!parse_decimal(text, value)) {
        return false;
    }
    return value <= std::numeric_limits<std::uint8_t>::max();
}

[[nodiscard]] bool parse_host(std::string_view host) {
    if (host.empty() || host.size() > 15) {
        return false;
    }

    std::size_t octets = 0;
    std::size_t start = 0;
    while (start <= host.size()) {
        const auto dot = host.find('.', start);
        const auto part = dot == std::string_view::npos ? host.substr(start) : host.substr(start, dot - start);
        std::uint32_t value = 0;
        if (!parse_octet(part, value)) {
            return false;
        }
        ++octets;
        if (dot == std::string_view::npos) {
            break;
        }
        start = dot + 1;
    }
    return octets == 4;
}

}  // namespace

std::optional<Endpoint> parse_endpoint(std::string_view text) {
    if (text.empty() || text.size() > kMaxEndpointText) {
        return std::nullopt;
    }

    const auto colon = text.rfind(':');
    if (colon == std::string_view::npos || text.find(':') != colon) {
        return std::nullopt;  // missing port or IPv6 literal
    }

    const auto host = text.substr(0, colon);
    const auto port_text = text.substr(colon + 1);
    if (!parse_host(host)) {
        return std::nullopt;
    }

    std::uint32_t port = 0;
    if (!parse_decimal(port_text, port) || port > std::numeric_limits<std::uint16_t>::max()) {
        return std::nullopt;
    }

    return Endpoint{std::string{host}, static_cast<std::uint16_t>(port)};
}

std::string to_string(const Endpoint& endpoint) { return endpoint.host + ':' + std::to_string(endpoint.port); }

}  // namespace swarm::net
