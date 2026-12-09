#pragma once  // NOLINT(llvm-header-guard)

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "registry/rpc_state.hpp"
#include "registry/states.hpp"

namespace swarm::initiator {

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

class NodeRegistry {
   public:
    NodeRegistry() = default;
    ~NodeRegistry() = default;

    NodeRegistry(const NodeRegistry&) = delete;
    NodeRegistry& operator=(const NodeRegistry&) = delete;
    NodeRegistry(NodeRegistry&&) = delete;
    NodeRegistry& operator=(NodeRegistry&&) = delete;

    [[nodiscard]] const std::string& swarm_id() const { return swarm_id_; }

    NodeRecord join(const std::string& agent_instance_id, const std::string& name, std::uint64_t memory_limit_bytes,
                    const std::string& rpc_host);
    NodeRecord join(const std::string& agent_instance_id, const std::string& name, NodeRole role,
                    std::uint64_t memory_limit_bytes, std::uint64_t memory_available_bytes,
                    const std::string& rpc_host);
    NodeRecord register_initiator(const std::string& agent_instance_id, const std::string& name,
                                  std::uint64_t memory_limit_bytes, std::uint64_t memory_available_bytes);

    std::optional<NodeRecord> find(const std::string& node_id) const;

    [[nodiscard]] std::vector<NodeRecord> snapshot() const;

    // Desired / observed reconciliation.
    bool set_desired(const std::string& node_id, DesiredState desired);
    ObserveResult observe(const std::string& node_id, ObservedState observed);

    // Node explicitly leaving the swarm (FT-2.3.1 "Выход").
    bool mark_exit(const std::string& node_id);

    // Swarm-wide model state (FT-2.2).
    void set_model_state(ModelState state);
    [[nodiscard]] ModelState model_state() const;

    // Base measurement cache ("Скорость одного ПК", S1). One-shot per swarm:
    // the first call wins, subsequent calls return false and do not overwrite.
    bool set_base_measurement(BaseMeasurement measurement);
    [[nodiscard]] std::optional<BaseMeasurement> base_measurement() const;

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
};

}  // namespace swarm::initiator