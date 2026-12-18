#pragma once  // NOLINT(llvm-header-guard)

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "registry/states.hpp"

namespace swarm::initiator {

// Adaptive phase timeouts by phase
namespace timeouts {

struct PhaseTimeout {
    std::chrono::milliseconds ready;
    std::chrono::milliseconds deploying;
};

[[nodiscard]] constexpr PhaseTimeout for_operation_phase(OperationPhase phase) {
    switch (phase) {
        case OperationPhase::Join:
            return {std::chrono::milliseconds{1000}, std::chrono::milliseconds{1000}};
        case OperationPhase::Heartbeat:
            return {std::chrono::milliseconds{2000}, std::chrono::milliseconds{5000}};
        case OperationPhase::RpcStart:
            return {std::chrono::milliseconds{15000}, std::chrono::milliseconds{15000}};
        case OperationPhase::ModelLoad:
            return {std::chrono::milliseconds{60000}, std::chrono::milliseconds{60000}};
    }
    return {std::chrono::milliseconds{15000}, std::chrono::milliseconds{15000}};  // unreachable; silences -Wreturn-type
}

[[nodiscard]] constexpr std::chrono::milliseconds for_availability(AvailabilityContext ctx) {
    return ctx == AvailabilityContext::Ready ? std::chrono::milliseconds{3000} : std::chrono::milliseconds{15000};
}

}  // namespace timeouts

struct NodeRecord {
    // identity
    std::string node_id;
    std::string agent_instance_id;
    std::string name;
    NodeRole role = NodeRole::Neighbor;

    // network
    std::string rpc_host;

    // memory
    std::uint64_t memory_limit_bytes = 0;
    std::uint64_t memory_available_bytes = 0;

    // hardware caps reported at registration
    NodeCaps caps;

    // lifecycle
    NodeState state = NodeState::Idle;

    // desired / observed state
    DesiredState desired{};
    ObservedState observed{};

    // Placement verification recorded by autopilot for a specific deployment_id
    // (nullopt = this deployment has not been verified yet). A value from an
    // old deployment_id is not valid for a new one.
    std::optional<VerifiedLayers> verified_layers;
};

// A node whose verified layer count differs from the desired count by more
// than this threshold is considered mis-placed. See FT-2 / autopilot contract.
inline constexpr std::uint32_t kPlacementMismatchLayerThreshold = 1;

struct MemoryBudget {
    std::uint64_t limit_bytes = 0;
    std::uint64_t available_bytes = 0;
};

struct MemoryTelemetry {
    std::uint64_t current_bytes = 0;
    std::uint64_t limit_bytes = 0;
    std::uint64_t peak_bytes = 0;
};

class NodeRegistry {
   public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;

    explicit NodeRegistry(Clock clock = {});
    ~NodeRegistry() = default;

    NodeRegistry(const NodeRegistry&) = delete;
    NodeRegistry& operator=(const NodeRegistry&) = delete;
    NodeRegistry(NodeRegistry&&) = delete;
    NodeRegistry& operator=(NodeRegistry&&) = delete;

    [[nodiscard]] const std::string& swarm_id() const { return swarm_id_; }

    NodeRecord join(const std::string& agent_instance_id, const std::string& name, std::uint64_t memory_limit_bytes,
                    const std::string& rpc_host);
    NodeRecord join(const std::string& agent_instance_id, const std::string& name, NodeRole role, MemoryBudget memory,
                    NodeCaps caps, const std::string& rpc_host);
    NodeRecord register_initiator(const std::string& agent_instance_id, const std::string& name, MemoryBudget memory,
                                  NodeCaps caps);

    std::optional<NodeRecord> find(const std::string& node_id) const;

    [[nodiscard]] std::vector<NodeRecord> snapshot() const;

    // Desired / observed reconciliation.
    bool set_desired(const std::string& node_id, DesiredState desired);
    ObserveResult observe(const std::string& node_id, const ObservedState& observed);
    // Store local cgroup telemetry for the initiator and bind it to one deployment.
    bool update_memory_telemetry(const std::string& node_id, std::uint64_t deployment_id, MemoryTelemetry telemetry);

    // Node explicitly leaving the swarm (FT-2.3.1 "Выход").
    bool mark_left(const std::string& node_id);

    // Not terminal: a subsequent observe() with running RPC and layers recovers it.
    bool mark_lost(const std::string& node_id);

    // Does not touch observed. A repeat call with the same deployment_id
    // updates the result (e.g. after a placement fix).
    bool mark_verified(const std::string& node_id, std::uint64_t deployment_id, LayerRange verified);

    [[nodiscard]] bool placement_mismatch(const std::string& node_id) const;

    // Derived work share for /status (FT-2.3): range.count() / total_layers.
    // Returns nullopt for an unknown node, when total_layers
    // is zero, or when no verified placement exists. Does not check
    // deployment_id: the caller decides whether the value is relevant (e.g.
    // for an unavailable node showing its last verified placement).
    [[nodiscard]] std::optional<double> work_share(const std::string& node_id, std::uint32_t total_layers) const;

    // Swarm-wide model state (FT-2.2).
    void set_model_state(ModelState state);
    [[nodiscard]] ModelState model_state() const;

    // Base measurement cache ("Скорость одного ПК", S1). One-shot per swarm:
    // the first call wins, subsequent calls return false and do not overwrite.
    bool set_base_measurement(BaseMeasurement measurement);
    [[nodiscard]] std::optional<BaseMeasurement> base_measurement() const;

    // Stale = now - last_seen > for_availability(ctx). Unknown node: false
    // (absence is detected via find()). The default context is Ready; during
    // deployment / weight loading autopilot passes AvailabilityContext::Deploying.
    [[nodiscard]] bool is_stale(const std::string& node_id, std::chrono::steady_clock::time_point now,
                                AvailabilityContext ctx = AvailabilityContext::Ready) const;

   private:
    mutable std::mutex mu_;
    std::unordered_map<std::string, NodeRecord> by_node_id_;
    std::unordered_map<std::string, std::string> agent_to_node_;
    std::string swarm_id_ = "s1";
    int next_id_ = 1;
    ModelState model_state_ = ModelState::NotStarted;
    std::optional<BaseMeasurement> base_measurement_;
    Clock clock_;
};

}  // namespace swarm::initiator