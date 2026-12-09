#include "node_registry.hpp"

#include <charconv>
#include <system_error>

namespace swarm::initiator {

NodeRecord NodeRegistry::join(const std::string& agent_instance_id, const std::string& name,
                              std::uint64_t memory_limit_bytes, const std::string& rpc_host) {
    return join(agent_instance_id, name, NodeRole::Neighbor, memory_limit_bytes, 0, rpc_host);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): limit and available are distinct memory budgets.
NodeRecord NodeRegistry::join(const std::string& agent_instance_id, const std::string& name, NodeRole role,
                              std::uint64_t memory_limit_bytes, std::uint64_t memory_available_bytes,
                              const std::string& rpc_host) {
    std::lock_guard lock{mu_};

    if (const auto it = agent_to_node_.find(agent_instance_id); it != agent_to_node_.end()) {
        return by_node_id_.at(it->second);
    }

    NodeRecord rec;
    rec.node_id = "n" + std::to_string(next_id_++);
    rec.agent_instance_id = agent_instance_id;
    rec.name = name;
    rec.role = role;
    rec.rpc_host = rpc_host;
    rec.memory_limit_bytes = memory_limit_bytes;
    rec.memory_available_bytes = memory_available_bytes;

    by_node_id_.emplace(rec.node_id, rec);
    agent_to_node_.emplace(agent_instance_id, rec.node_id);
    return rec;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): limit and available are distinct memory budgets.
NodeRecord NodeRegistry::register_initiator(const std::string& agent_instance_id, const std::string& name,
                                            std::uint64_t memory_limit_bytes, std::uint64_t memory_available_bytes) {
    return join(agent_instance_id, name, NodeRole::Initiator, memory_limit_bytes, memory_available_bytes, "");
}

std::optional<NodeRecord> NodeRegistry::find(const std::string& node_id) const {
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<NodeRecord> NodeRegistry::snapshot() const {
    std::lock_guard lock{mu_};
    std::vector<NodeRecord> result;
    result.reserve(by_node_id_.size());
    for (const auto& [node_id, record] : by_node_id_) {
        (void)node_id;
        result.push_back(record);
    }
    std::sort(result.begin(), result.end(),
              [](const NodeRecord& lhs, const NodeRecord& rhs) { return lhs.node_id < rhs.node_id; });
    return result;
}

bool NodeRegistry::set_desired(const std::string& node_id, DesiredState desired) {
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end()) {
        return false;
    }
    it->second.desired = std::move(desired);
    return true;
}

ObserveResult NodeRegistry::observe(const std::string& node_id, ObservedState observed) {
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end()) {
        return ObserveResult::UnknownNode;
    }

    NodeRecord& n = it->second;
    n.observed = std::move(observed);

    // Exit is terminal for this node_id.
    if (n.state != NodeState::Exit) {
        const bool serving =
            n.observed.rpc_state == RpcState::Running && n.observed.layers.has_value() && !n.observed.layers->empty();
        n.state = serving ? NodeState::InComposition : NodeState::Connected;
    }

    // Signal a version mismatch to the caller, but always store the
    // observation so /status can still show what the node reported.
    const bool version_mismatch =
        n.desired.deployment_id != kNoDeployment && n.observed.deployment_id != n.desired.deployment_id;
    return version_mismatch ? ObserveResult::VersionMismatch : ObserveResult::Ok;
}

bool NodeRegistry::mark_exit(const std::string& node_id) {
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end()) {
        return false;
    }
    it->second.state = NodeState::Exit;
    return true;
}

void NodeRegistry::set_model_state(ModelState state) {
    std::lock_guard lock{mu_};
    model_state_ = state;
}

ModelState NodeRegistry::model_state() const {
    std::lock_guard lock{mu_};
    return model_state_;
}

bool NodeRegistry::set_base_measurement(BaseMeasurement measurement) {
    std::lock_guard lock{mu_};
    if (base_measurement_.has_value()) {
        return false;
    }
    base_measurement_ = std::move(measurement);
    return true;
}

std::optional<BaseMeasurement> NodeRegistry::base_measurement() const {
    std::lock_guard lock{mu_};
    return base_measurement_;
}

bool NodeRegistry::update_rpc_state(const std::string& node_id, RpcState state, const std::string& deployment_id,
                                    int port) {
    std::uint64_t parsed_deployment_id = kNoDeployment;
    if (!deployment_id.empty()) {
        const auto* first = deployment_id.data();
        const auto* last = first + deployment_id.size();
        const auto result = std::from_chars(first, last, parsed_deployment_id);
        if (result.ec != std::errc{} || result.ptr != last) {
            return false;
        }
    }

    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end()) {
        return false;
    }

    NodeRecord& n = it->second;
    const bool was_running = n.observed.rpc_state == RpcState::Running;
    const bool is_running = state == RpcState::Running;
    const bool meaningful_change = is_running && (!was_running || n.observed.deployment_id != parsed_deployment_id ||
                                                  (port != 0 && n.rpc_port != port));

    n.observed.rpc_state = state;
    n.observed.deployment_id = parsed_deployment_id;
    if (port != 0) {
        n.rpc_port = port;
    }
    return meaningful_change;
}

}  // namespace swarm::initiator