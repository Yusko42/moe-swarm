#pragma once  // NOLINT(llvm-header-guard)

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "http/backend.hpp"

namespace swarm::initiator {
class NodeRegistry;
struct NodeRecord;
}  // namespace swarm::initiator

namespace swarm::initiator::http {

// Adapts the existing NodeRegistry API to the agent protocol without
// modifying the registry. Fields that the registry does not store (token,
// engine/listen details, full desired action, leave handshake) are kept as
// local protocol stubs for now.
class RegistryAgentBackend final : public AgentBackend {
   public:
    // The second argument identifies an active node replaced by this registration, or is empty.
    using JoinCallback = std::function<void(const NodeRecord&, std::string_view)>;
    using NodeCallback = std::function<void(const NodeRecord&)>;
    explicit RegistryAgentBackend(NodeRegistry& registry, JoinCallback on_join = {},
                                  NodeCallback on_leave_allowed = {});
    ~RegistryAgentBackend() override = default;

    [[nodiscard]] JoinReply join(const JoinRequest& request) override;
    [[nodiscard]] std::optional<HeartbeatReply> heartbeat(const HeartbeatRequest& request) override;
    [[nodiscard]] std::optional<LeaveReply> leave(const LeaveRequest& request) override;
    // Returns the departed node's name once, after its last heartbeat expires.
    [[nodiscard]] std::optional<std::string> complete_leave(const std::string& node_id,
                                                            std::chrono::steady_clock::time_point now);
    [[nodiscard]] bool is_leave_allowed(const std::string& node_id) const;

   private:
    [[nodiscard]] std::string external_node_id(const std::string& internal_node_id);

    NodeRegistry& registry_;
    std::string swarm_id_{std::string{kStubSwarmId}};
    std::uint64_t next_external_node_ = 2;
    std::unordered_map<std::string, std::string> external_to_internal_;
    std::unordered_map<std::string, std::string> internal_to_external_;
    struct Membership {
        std::string node_id;
        std::string instance;
        std::unordered_set<std::string> retired;
    };
    std::unordered_map<std::string, Membership> memberships_;
    enum class LeaveState { Requested, Allowed };
    std::unordered_map<std::string, LeaveState> pending_leave_;
    std::unordered_map<std::string, std::uint64_t> disband_seq_;
    JoinCallback on_join_;
    NodeCallback on_leave_allowed_;
};

struct DeploymentSnapshot {
    std::string state;
    std::optional<std::string> phase;
    std::optional<double> actual_tok_s;
};

// Builds a /api/v1/state snapshot from the existing NodeRegistry (nodes,
// model state, base measurement) and optional ChatBackend snapshot (queue,
// last answer speed) and optional Autopilot deployment state.
class RegistryStateProvider final : public StateProvider {
   public:
    using AddressFn = std::function<std::string()>;
    using DeploymentFn = std::function<DeploymentSnapshot()>;

    explicit RegistryStateProvider(NodeRegistry& registry, AddressFn address = {}, ChatBackend* chat = nullptr,
                                   std::uint32_t total_layers = 0, DeploymentFn deployment = {});
    ~RegistryStateProvider() override = default;

    [[nodiscard]] StateSnapshot snapshot() const override;

   private:
    NodeRegistry& registry_;
    AddressFn address_;
    ChatBackend* chat_ = nullptr;
    std::uint32_t total_layers_;
    DeploymentFn deployment_;
};

}  // namespace swarm::initiator::http
