#pragma once  // NOLINT(llvm-header-guard)

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "registry/rpc_state.hpp"
#include "registry/states.hpp"

namespace swarm::initiator {

// Adaptive phase timeouts: timeout(phase) = clamp(base + k * RTT, base, cap).
namespace timeouts {

struct PhaseConfig {
    std::chrono::milliseconds base;
    std::uint32_t rtt_multiplier;
    std::chrono::milliseconds cap;
};

[[nodiscard]] constexpr PhaseConfig for_phase(Phase phase) {
    switch (phase) {
        case Phase::Join:
            return {std::chrono::milliseconds{3000}, 3, std::chrono::milliseconds{15000}};
        case Phase::Heartbeat:
            return {std::chrono::milliseconds{1000}, 3, std::chrono::milliseconds{10000}};
        case Phase::RpcStart:
            return {std::chrono::milliseconds{5000}, 4, std::chrono::milliseconds{30000}};
        case Phase::ModelLoad:
            return {std::chrono::milliseconds{30000}, 4, std::chrono::milliseconds{300000}};
    }
    return {std::chrono::milliseconds{3000}, 3,
            std::chrono::milliseconds{15000}};  // unreachable; silences -Wreturn-type
}

[[nodiscard]] constexpr std::chrono::milliseconds compute(PhaseConfig cfg, std::uint32_t rtt_us) {
    auto timeout =
        cfg.base + std::chrono::milliseconds{(static_cast<std::int64_t>(rtt_us) * cfg.rtt_multiplier) / 1000};
    if (timeout > cfg.cap) {
        timeout = cfg.cap;
    }
    return timeout;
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
    int rpc_port = 0;

    // memory
    std::uint64_t memory_limit_bytes = 0;
    std::uint64_t memory_available_bytes = 0;

    // lifecycle
    NodeState state = NodeState::Connected;

    // desired / observed state
    DesiredState desired{};
    ObservedState observed{};

    // verified by autopilot after deployment (nullopt = not yet verified)
    std::optional<LayerRange> verified_layers;
};

// A node whose verified layer count differs from the desired count by more
// than this threshold is considered mis-placed. See FT-2 / autopilot contract.
inline constexpr std::uint32_t kPlacementMismatchLayerThreshold = 1;

struct MemoryBudget {
    std::uint64_t limit_bytes = 0;
    std::uint64_t available_bytes = 0;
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
                    const std::string& rpc_host);
    NodeRecord register_initiator(const std::string& agent_instance_id, const std::string& name, MemoryBudget memory);

    std::optional<NodeRecord> find(const std::string& node_id) const;

    [[nodiscard]] std::vector<NodeRecord> snapshot() const;

    // Desired / observed reconciliation.
    bool set_desired(const std::string& node_id, DesiredState desired);
    ObserveResult observe(const std::string& node_id, ObservedState observed);

    // Node explicitly leaving the swarm (FT-2.3.1 "Выход").
    bool mark_exit(const std::string& node_id);

    // Not terminal: a subsequent observe() with running RPC and layers recovers it.
    bool mark_unavailable(const std::string& node_id);

    // Does not touch the observed state; it records what
    // autopilot confirmed was loaded on the node.
    bool mark_verified(const std::string& node_id, LayerRange verified);

    [[nodiscard]] bool placement_mismatch(const std::string& node_id) const;

    // Swarm-wide model state (FT-2.2).
    void set_model_state(ModelState state);
    [[nodiscard]] ModelState model_state() const;

    // Base measurement cache ("Скорость одного ПК", S1). One-shot per swarm:
    // the first call wins, subsequent calls return false and do not overwrite.
    bool set_base_measurement(BaseMeasurement measurement);
    [[nodiscard]] std::optional<BaseMeasurement> base_measurement() const;

    // Adaptive timeout for a phase. Unknown node: returns the phase base.
    [[nodiscard]] std::chrono::milliseconds effective_timeout(Phase phase, const std::string& node_id) const;

    // Stale = last observation older than effective_timeout(Heartbeat, node_id).
    // Unknown node: false (the caller should distinguish via find()).
    [[nodiscard]] bool is_stale(const std::string& node_id, std::chrono::steady_clock::time_point now) const;

    // Compatibility shim until http_server.cpp migrates to observe().
    bool update_rpc_state(const std::string& node_id, RpcState state, const std::string& deployment_id, int port);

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