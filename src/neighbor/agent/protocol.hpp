#pragma once

#include <chrono>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "agent.hpp"

namespace swarm::agent::detail {

struct Desired {
    types::Action action = types::Action::Noop;
    types::DeploymentId deployment_id = 0;
    types::Bytes mem_limit_bytes = 0;
    std::uint32_t rpc_mem_mib = 0;
    std::uint32_t threads = 0;
    std::chrono::milliseconds deadline{15000};
    bool operator==(const Desired&) const = default;
};

struct Reply {
    Desired desired;
    std::chrono::milliseconds heartbeat{1000};
    types::NodeState node_state = types::NodeState::Idle;
    std::string swarm_id;
    std::string node_id;
    std::string token;
    std::optional<SessionIdentity> session;
    std::optional<types::MonoTimestampNs> server_ts_mono_ns;
};

[[nodiscard]] types::DeploymentId reply_deployment_id(const nlohmann::json& body);
[[nodiscard]] Reply parse_reply(const nlohmann::json& body, bool registration);
[[nodiscard]] nlohmann::json registration_body(const AgentConfig& config);
[[nodiscard]] nlohmann::json heartbeat_body(const Observed& observed, const AgentConfig& config,
                                            const std::string& swarm_id, const std::string& node_id);

}  // namespace swarm::agent::detail
