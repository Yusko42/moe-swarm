#include "node_registry.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>

namespace swarm::initiator {

NodeRegistry::NodeRegistry(Clock clock) : clock_(std::move(clock)) {
    if (!clock_) {
        clock_ = [] { return std::chrono::steady_clock::now(); };
    }
}

NodeRecord NodeRegistry::join(const std::string& agent_instance_id, const std::string& name,
                              std::uint64_t memory_limit_bytes, const std::string& rpc_host) {
    return join(agent_instance_id, name, NodeRole::Neighbor, MemoryBudget{memory_limit_bytes, 0}, NodeCaps{}, rpc_host);
}

NodeRecord NodeRegistry::join(const std::string& agent_instance_id, const std::string& name, NodeRole role,
                              MemoryBudget memory, NodeCaps caps, const std::string& rpc_host) {
    std::lock_guard lock{mu_};

    if (const auto it = agent_to_node_.find(agent_instance_id); it != agent_to_node_.end()) {
        auto& existing = by_node_id_.at(it->second);
        if (existing.state != NodeState::Left) {
            existing.observed.last_seen = clock_();
            return existing;
        }
        // Never reuse a terminal identity or its deployment telemetry.
        by_node_id_.erase(it->second);
    }

    NodeRecord rec;
    rec.node_id = "n" + std::to_string(next_id_++);
    rec.agent_instance_id = agent_instance_id;
    rec.name = name;
    rec.role = role;
    rec.rpc_host = rpc_host;
    rec.memory_limit_bytes = memory.limit_bytes;
    rec.memory_available_bytes = memory.available_bytes;
    rec.caps = caps;
    rec.observed.last_seen = clock_();

    by_node_id_.emplace(rec.node_id, rec);
    agent_to_node_.insert_or_assign(agent_instance_id, rec.node_id);
    return rec;
}

NodeRecord NodeRegistry::register_initiator(const std::string& agent_instance_id, const std::string& name,
                                            MemoryBudget memory, NodeCaps caps) {
    return join(agent_instance_id, name, NodeRole::Initiator, memory, caps, "");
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
    if (desired.action == types::Action::RpcRunning) {
        if (!desired.rpc.has_value() || desired.rpc->mem_limit_bytes == 0U || desired.rpc->rpc_mem_mib == 0U ||
            desired.rpc->threads == 0U || desired.rpc->deadline <= std::chrono::milliseconds::zero()) {
            return false;
        }
    } else if (desired.rpc.has_value()) {
        return false;
    }

    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end()) {
        return false;
    }
    auto& node = it->second;
    if (node.role == NodeRole::Neighbor && node.state != NodeState::Lost && node.state != NodeState::Left &&
        node.state != NodeState::Leaving && node.state != NodeState::Rejected) {
        if (desired.action == types::Action::Measure && desired.deployment_id != node.desired.deployment_id) {
            node.state = NodeState::Measuring;
        } else if (desired.action != types::Action::Measure && node.state == NodeState::Measuring) {
            node.state = NodeState::Idle;
        }
    }
    node.desired = desired;
    node.disband_confirmed = false;
    return true;
}

ObserveResult NodeRegistry::observe(const std::string& node_id, const ObservedState& observed) {
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end()) {
        return ObserveResult::UnknownNode;
    }

    NodeRecord& node = it->second;
    const auto last_seq = node.observed.seq;

    // Out-of-order message/reply: ignore it;
    // Also rejects seq == 0 once a positive seq has been observed:
    // the stored counter must never regress to 0 (otherwise can accept old seq 11 -> 0 -> 10)
    if (last_seq > 0 && observed.seq <= last_seq) {
        return ObserveResult::Stale;
    }

    const auto& sample = observed.measurements;
    if (!std::isfinite(sample.cpu_score) || sample.cpu_score < 0 || sample.available_bytes > INT64_MAX ||
        sample.mem_bw_Bps > INT64_MAX || sample.bandwidth_bps > INT64_MAX || sample.rtt_us > INT32_MAX) {
        return ObserveResult::Invalid;
    }
    const auto previous = node.observed.measurements;
    const bool same_deployment = node.observed.deployment_id == observed.deployment_id;
    node.observed = observed;
    node.observed.last_seen = clock_();
    auto& measured = node.observed.measurements;
    measured.completed_at = {};
    if (same_deployment) {
        if (measured.cpu_score == 0.0) measured.cpu_score = previous.cpu_score;
        if (!measured.mem_bw_Bps) measured.mem_bw_Bps = previous.mem_bw_Bps;
        if (!measured.available_bytes) measured.available_bytes = previous.available_bytes;
        if (!measured.rtt_us) measured.rtt_us = previous.rtt_us;
        if (!measured.bandwidth_bps) measured.bandwidth_bps = previous.bandwidth_bps;
        measured.completed_at = previous.completed_at;
    }
    if (measured.complete() && measured.completed_at == std::chrono::steady_clock::time_point{}) {
        measured.completed_at = node.observed.last_seen;
    }

    // Left is terminal; Lost is not (a subsequent observe() recovers it).
    if (node.state != types::NodeState::Left) {
        const bool serving = node.observed.rpc_state == RpcState::Running && node.verified_layers.has_value() &&
                             node.verified_layers->deployment_id == node.observed.deployment_id &&
                             node.verified_layers->range.count() > 0;
        const bool current = node.observed.deployment_id == node.desired.deployment_id;
        const bool measuring = node.role == NodeRole::Neighbor && node.desired.action == types::Action::Measure &&
                               (current ? (!measured.complete() && !node.observed.last_error &&
                                           (node.desired.deployment_id != kNoDeployment || observed.seq > 0))
                                        : node.state == NodeState::Measuring);
        node.state = measuring ? NodeState::Measuring : (serving ? NodeState::Assigned : NodeState::Idle);
    }

    const bool version_mismatch =
        node.desired.deployment_id != kNoDeployment && node.observed.deployment_id != node.desired.deployment_id;
    return version_mismatch ? ObserveResult::VersionMismatch : ObserveResult::Ok;
}

bool NodeRegistry::update_memory_telemetry(const std::string& node_id, std::uint64_t deployment_id,
                                           MemoryTelemetry telemetry) {
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end() || it->second.role != NodeRole::Initiator || deployment_id == kNoDeployment ||
        it->second.desired.deployment_id > deployment_id) {
        return false;
    }

    auto& observed = it->second.observed;
    observed.memory_deployment_id = deployment_id;
    observed.memory_current_bytes = telemetry.current_bytes;
    observed.memory_limit_bytes = telemetry.limit_bytes;
    observed.memory_peak_bytes = telemetry.peak_bytes;
    return true;
}

bool NodeRegistry::mark_left(const std::string& node_id) {
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end()) {
        return false;
    }
    it->second.state = types::NodeState::Left;
    return true;
}

bool NodeRegistry::confirm_disband(const std::string& node_id, types::DeploymentId deployment_id, std::uint64_t seq) {
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end()) return false;
    auto& node = it->second;
    if (node.state == NodeState::Left || node.desired.action != types::Action::Disband ||
        node.desired.deployment_id != deployment_id || node.observed.deployment_id != deployment_id ||
        node.observed.seq != seq ||
        (node.observed.rpc_state != RpcState::Stopped && node.observed.rpc_state != RpcState::Absent)) {
        return false;
    }
    node.disband_confirmed = true;
    node.state = NodeState::Left;
    return true;
}

bool NodeRegistry::mark_lost(const std::string& node_id) {
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end() || it->second.state == types::NodeState::Left) {
        return false;
    }
    it->second.state = types::NodeState::Lost;
    return true;
}

bool NodeRegistry::mark_verified(const std::string& node_id, std::uint64_t deployment_id, LayerRange verified) {
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end() || it->second.state == types::NodeState::Left) {
        return false;
    }

    if (it->second.verified_layers.has_value() && it->second.verified_layers->deployment_id > deployment_id) {
        return false;
    }
    // A verification older than the currently desired deployment is stale
    if (it->second.desired.deployment_id > deployment_id) {
        return false;
    }

    it->second.verified_layers = VerifiedLayers{.deployment_id = deployment_id, .range = verified};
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
    // Verification from old deployment_id is not valid for the new one
    if (rec.verified_layers->deployment_id != rec.desired.deployment_id) {
        return false;
    }

    return *rec.desired.layers != rec.verified_layers->range;
}

std::optional<double> NodeRegistry::work_share(const std::string& node_id, std::uint32_t total_layers) const {
    if (total_layers == 0) {
        return std::nullopt;
    }
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end() || !it->second.verified_layers.has_value()) {
        return std::nullopt;
    }
    return static_cast<double>(it->second.verified_layers->range.count()) / static_cast<double>(total_layers);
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

bool NodeRegistry::is_stale(const std::string& node_id, std::chrono::steady_clock::time_point now,
                            AvailabilityContext ctx) const {
    std::lock_guard lock{mu_};
    const auto it = by_node_id_.find(node_id);
    if (it == by_node_id_.end()) {
        return false;
    }
    return (now - it->second.observed.last_seen) > timeouts::for_availability(ctx);
}

}  // namespace swarm::initiator
