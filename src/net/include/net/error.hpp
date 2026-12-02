#pragma once

#include <boost/system/error_code.hpp>
#include <cstdint>
#include <system_error>

namespace swarm::net {

// Transport-level errors.
enum class NetErrc : std::uint8_t {
    timeout,
    closed,
    cancelled,
    resolve_failed,
    connect_failed,
    address_in_use,
    permission_denied,
    invalid_argument,
    body_too_large,
    header_too_large,
    malformed_message,
    unsupported_version,
    unsupported_encoding,
    too_many_connections,
    rate_limited,
    stream_closed,
    sse_too_large,
    backpressure_overflow,
};

[[nodiscard]] std::error_code make_error_code(NetErrc error) noexcept;
[[nodiscard]] const std::error_category& net_category() noexcept;

// Maps Boost.Asio/Beast errors onto NetErrc where a stable equivalent exists.
[[nodiscard]] std::error_code from_boost(const boost::system::error_code& error) noexcept;

}  // namespace swarm::net

namespace std {

// Specializing is_error_code_enum is the standard way to enable the implicit
// NetErrc -> std::error_code conversion.
template <>
struct is_error_code_enum<swarm::net::NetErrc> : true_type {};  // NOLINT(bugprone-std-namespace-modification)

}  // namespace std
