#pragma once  // NOLINT(llvm-header-guard)

#include <cstdint>
#include <nlohmann/json.hpp>
#include <string_view>
#include <tl/expected.hpp>

#include "http/backend.hpp"

namespace swarm::initiator::http {

enum class AgentErrorKind : std::uint8_t {
    Protocol,
    Incompatible,
    UnsupportedMediaType,
};

struct AgentParseError {
    AgentErrorKind kind = AgentErrorKind::Protocol;
    std::string detail;
};

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
[[nodiscard]] tl::expected<JoinRequest, AgentParseError> parse_join_request(std::string_view body,
                                                                            std::string_view protocol_version,
                                                                            std::string_view content_type);

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
[[nodiscard]] tl::expected<HeartbeatRequest, AgentParseError> parse_heartbeat_request(std::string_view body,
                                                                                      std::string_view protocol_version,
                                                                                      std::string_view content_type);

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
[[nodiscard]] tl::expected<LeaveRequest, AgentParseError> parse_leave_request(std::string_view body,
                                                                              std::string_view protocol_version,
                                                                              std::string_view content_type);

[[nodiscard]] nlohmann::json to_json(const DesiredAction& desired);
[[nodiscard]] nlohmann::json to_json(const JoinReply& reply);
[[nodiscard]] nlohmann::json to_json(const HeartbeatReply& reply);
[[nodiscard]] nlohmann::json to_json(const LeaveReply& reply);

}  // namespace swarm::initiator::http
