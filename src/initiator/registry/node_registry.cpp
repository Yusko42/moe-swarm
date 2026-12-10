#include "node_registry.hpp"

#include <algorithm>
#include <charconv>
#include <system_error>
#include <utility>

namespace swarm::initiator {

NodeRegistry::NodeRegistry(Clock clock) : clock_(std::move(clock)) {
    if (!clock_) {
        clock_ = [] { return std::chrono::steady_clock::now(); };
    }
}

NodeRecord NodeRegistry::join(const std::string& agent_instance_id, const std::string& name,
                              std::uint64_t memory_limit_bytes, const std::string& rpc_host) {
    return join(agent_instance_id, name, NodeRole::Neighbor, MemoryBudget{memory_limit_bytes, 0}, rpc_host);
}

NodeRecord NodeRegistry::join(const std::string& agent_instance_id, const std::string& name, NodeRole role,
                              MemoryBudget memory, const std::string& rpc_host) {
    std::lock_guard lock{mu_};

    if (const auto it = agent_to_node_.find(agent_instance_id); it != agent_to_node_.end()) {
        auto& existing = by_node_id_.at(it->second);
        // A repeat join is evidence that the node is still alive; keep the
        // original identity but refresh last_seen.
        existing.observed.last_seen = clock_();
        return existing;
    }

    NodeRecord rec;
    rec.node_id = "n" + std::to_string(next_id_++);
    rec.agent_instance_id = agent_instance_id;
    rec.name = name;
    rec.role = role;
    rec.rpc_host = rpc_host;
    rec.memory_limit_bytes = memory.limit_bytes;
    rec.memory_available_bytes = memory.available_bytes;
    rec.observed.last_seen = clock_();

    by_node_id_.emplace(rec.node_id, rec);
    agent_to_node_.emplace(agent_instance_id, rec.node_id);
    return rec;
}

NodeRecord NodeRegistry::register_initiator(const std::string& agent_instance_id, const std::string& name,
                                            MemoryBudget memory) {
    return join(agent_instance_id, name, NodeRole::Initiator, memory, "");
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
    it->second.desired = desired;
    return true;
}

ObserveResult NodeRegistry::observe(const std::string& node_id, ObservedState observed) {
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end()) {
        return ObserveResult::UnknownNode;
    }

    NodeRecord& n = it->second;
    n.observed = observed;
    n.observed.last_seen = clock_();

    //  Exit is terminal for this node_id, Unavailable is not.
    if (n.state != NodeState::Exit) {
        const bool serving =
            n.observed.rpc_state == RpcState::Running && n.observed.layers.has_value() && !n.observed.layers->empty();
        n.state = serving ? NodeState::InComposition : NodeState::Connected;
    }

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

bool NodeRegistry::mark_unavailable(const std::string& node_id) {
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end() || it->second.state == NodeState::Exit) {
        return false;
    }
    it->second.state = NodeState::Unavailable;
    return true;
}

bool NodeRegistry::mark_verified(const std::string& node_id, LayerRange verified) {
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end()) {
        return false;
    }
    it->second.verified_layers = verified;
    return true;
}

bool NodeRegistry::placement_mismatch(const std::string& node_id) const {
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end()) {
        return false;
    }

    const auto& rec = it->second;
    if (!rec.desired.layers.has_value() || !rec.verified_layers.has_value()) {
        return false;
    }

    const auto desired_count = rec.desired.layers->count();
    const auto verified_count = rec.verified_layers->count();
    const auto diff = desired_count > verified_count ? desired_count - verified_count : verified_count - desired_count;
    return diff > kPlacementMismatchLayerThreshold;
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
    base_measurement_ = measurement;
    return true;
}

std::optional<BaseMeasurement> NodeRegistry::base_measurement() const {
    std::lock_guard lock{mu_};
    return base_measurement_;
}

std::chrono::milliseconds NodeRegistry::effective_timeout(Phase phase, const std::string& node_id) const {
    const auto cfg = timeouts::for_phase(phase);
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end()) {
        return cfg.base;
    }
    return timeouts::compute(cfg, it->second.observed.measurements.rtt_us);
}

bool NodeRegistry::is_stale(const std::string& node_id, std::chrono::steady_clock::time_point now) const {
    const auto cfg = timeouts::for_phase(Phase::Heartbeat);
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end()) {
        return false;
    }
    const auto timeout = timeouts::compute(cfg, it->second.observed.measurements.rtt_us);
    return (now - it->second.observed.last_seen) > timeout;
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
    n.observed.last_seen = clock_();
    if (port != 0) {
        n.rpc_port = port;
    }
    return meaningful_change;
}

}  // namespace swarm::initiator