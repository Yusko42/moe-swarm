#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace swarm::net {

// IPv4 literal plus TCP port. The wire/UI contract uses "IPv4:port" and
// limits the text to 21 characters (255.255.255.255:65535).
struct Endpoint {
    std::string host;
    std::uint16_t port{0};

    [[nodiscard]] bool operator==(const Endpoint&) const = default;
};

inline constexpr std::size_t kMaxEndpointText = 21;
inline constexpr std::uint16_t kMinListenPort = 1024;

// Accepts 0..65535 so tests and ephemeral binds can use port 0.
[[nodiscard]] std::optional<Endpoint> parse_endpoint(std::string_view text);

[[nodiscard]] std::string to_string(const Endpoint& endpoint);

// Working configurations are restricted to 1024..65535 (architecture §6.6).
[[nodiscard]] constexpr bool is_valid_port(std::uint16_t port) { return port >= kMinListenPort; }

}  // namespace swarm::net
