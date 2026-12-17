#pragma once  // NOLINT(llvm-header-guard)

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "http/backend.hpp"

namespace swarm::initiator {
class NodeRegistry;
}

namespace swarm::initiator::http {

// Adapts the existing NodeRegistry API to the agent protocol (§6.1) without
// modifying the registry. Fields that the registry does not store (token,
// engine/listen details, full desired action, leave handshake) are kept as
// local protocol stubs for now.
class RegistryAgentBackend final : public AgentBackend {
   public:
    explicit RegistryAgentBackend(NodeRegistry& registry);
    ~RegistryAgentBackend() override = default;

    [[nodiscard]] JoinReply join(const JoinRequest& request) override;
    [[nodiscard]] std::optional<HeartbeatReply> heartbeat(const HeartbeatRequest& request) override;
    [[nodiscard]] std::optional<LeaveReply> leave(const LeaveRequest& request) override;

   private:
    [[nodiscard]] std::string external_node_id(const std::string& internal_node_id);

    NodeRegistry& registry_;
    std::string swarm_id_{std::string{kStubSwarmId}};
    std::uint64_t next_external_node_ = 2;
    std::unordered_map<std::string, std::string> external_to_internal_;
    std::unordered_map<std::string, std::string> internal_to_external_;
    std::unordered_set<std::string> pending_leave_;
};

// Builds a /api/v1/state snapshot from the existing NodeRegistry (nodes,
// model state, base measurement) and optional ChatBackend snapshot (queue,
// last answer speed). Autopilot/deploy progress remains a stub.
class RegistryStateProvider final : public StateProvider {
   public:
    using AddressFn = std::function<std::string()>;

    explicit RegistryStateProvider(NodeRegistry& registry, AddressFn address = {}, ChatBackend* chat = nullptr);
    ~RegistryStateProvider() override = default;

    [[nodiscard]] StateSnapshot snapshot() const override;

   private:
    NodeRegistry& registry_;
    AddressFn address_;
    ChatBackend* chat_ = nullptr;
};

}  // namespace swarm::initiator::http
