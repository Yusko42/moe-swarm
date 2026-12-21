#include "http/registry_backend.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <string>
#include <utility>

#include "registry/node_registry.hpp"
#include "types/types.hpp"

namespace swarm::initiator::http {
namespace {

[[nodiscard]] std::string swarm_state_for(ModelState model_state) {
    switch (model_state) {
        case ModelState::Placing:
            return "deploying";
        case ModelState::Ready:
        case ModelState::Answering:
        case ModelState::RebuildPending:
            return "ready";
        case ModelState::NotStarted:
            return "idle";
    }
    return "idle";
}

[[nodiscard]] std::string node_state_name(NodeState state) { return std::string{types::to_string(state)}; }

}  // namespace
}  // namespace swarm::initiator::http

namespace swarm::initiator::http {
namespace {

[[nodiscard]] std::uint64_t steady_now_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

}  // namespace

RegistryAgentBackend::RegistryAgentBackend(NodeRegistry& registry, JoinCallback on_join, NodeCallback on_leave_allowed)
    : registry_(registry), on_join_(std::move(on_join)), on_leave_allowed_(std::move(on_leave_allowed)) {}

std::string RegistryAgentBackend::external_node_id(const std::string& internal_node_id) {
    if (const auto it = internal_to_external_.find(internal_node_id); it != internal_to_external_.end()) {
        return it->second;
    }
    std::array<char, 37> buffer{};
    std::snprintf(buffer.data(), buffer.size(), "00000000-0000-4000-8000-%012llx",
                  static_cast<unsigned long long>(next_external_node_++));
    std::string external{buffer.data()};
    internal_to_external_.emplace(internal_node_id, external);
    external_to_internal_.emplace(external, internal_node_id);
    return external;
}

JoinReply RegistryAgentBackend::join(const JoinRequest& request) {
    std::string replaced_id;
    auto& membership = memberships_[request.node_hw_id];
    const auto& instance = request.agent_instance_id;
    if (membership.retired.contains(instance)) throw ExpiredAgentInstance{};
    if (!membership.node_id.empty()) {
        const auto previous = registry_.find(membership.node_id);
        const bool departed = previous && previous->state == NodeState::Left;
        const bool lost = previous && previous->state == NodeState::Lost;
        const bool active = previous && !departed && !lost;
        // A delayed join from a legacy agent cannot identify itself as a new process.
        // Allow a downgrade only after the UUID session has left or timed out.
        if (active && instance.empty() && !membership.instance.empty()) throw ExpiredAgentInstance{};
        if (departed && !instance.empty() && instance == membership.instance) throw ExpiredAgentInstance{};
        if (instance != membership.instance || (instance.empty() && lost) || departed) {
            if (active) replaced_id = previous->node_id;
            // Revoke the old wire identity before creating a fresh registry entry.
            if (!membership.instance.empty()) membership.retired.insert(membership.instance);
            registry_.mark_left(membership.node_id);
            pending_leave_.erase(membership.node_id);
            disband_seq_.erase(membership.node_id);
            external_to_internal_.erase(internal_to_external_.at(membership.node_id));
            internal_to_external_.erase(membership.node_id);
        }
    }
    auto record = registry_.join(
        request.node_hw_id, request.hostname, NodeRole::Neighbor,
        MemoryBudget{.limit_bytes = request.ram_bytes, .available_bytes = request.mem_available_bytes},
        NodeCaps{.cores = static_cast<unsigned int>(request.cores), .memory_bandwidth_bps = request.mem_bw_Bps},
        request.listen_iface);

    membership.node_id = record.node_id;
    membership.instance = instance;
    if (instance.empty()) pending_leave_.erase(record.node_id);
    if (on_join_ && !internal_to_external_.contains(record.node_id)) {
        on_join_(record, replaced_id);
        // A replacement may have synchronously started the next measurement.
        if (const auto current = registry_.find(record.node_id)) record.desired = current->desired;
    }

    JoinReply reply;
    reply.swarm_id = swarm_id_;
    reply.node_id = external_node_id(record.node_id);
    reply.token = std::string{kStubToken};
    reply.heartbeat_ms = kDefaultHeartbeatMs;
    reply.loss_timeout_ms = kDefaultLossTimeoutMs;
    reply.desired.action = record.desired.action;
    reply.desired.deployment_id = record.desired.deployment_id;
    reply.desired.rpc = record.desired.rpc;
    return reply;
}

std::optional<HeartbeatReply> RegistryAgentBackend::heartbeat(const HeartbeatRequest& request) {
    if (request.swarm_id != swarm_id_) {
        return std::nullopt;
    }
    const auto external_it = external_to_internal_.find(request.node_id);
    if (external_it == external_to_internal_.end()) {
        return std::nullopt;
    }
    const auto& internal_node_id = external_it->second;
    const auto existing = registry_.find(internal_node_id);
    if (!existing.has_value() || existing->state == NodeState::Left) {
        return std::nullopt;
    }
    if (request.memory_available_bytes == 0 || request.mem_bw_Bps == 0) return std::nullopt;
    if ((request.memory_available_bytes.has_value() || request.memory_used_bytes.has_value() ||
         request.memory_limit_bytes.has_value() || request.memory_peak_bytes.has_value()) &&
        !request.deployment_id.has_value()) {
        return std::nullopt;
    }

    ObservedState observed = existing->observed;
    observed.seq = request.seq;

    // Deployment telemetry must not be overwritten by an older deployment.
    // While a desired transition is pending, only that exact deployment is
    // current. Otherwise, accept monotonic deployment-id advances reported by
    // the agent and reject delayed heartbeats from previous deployments.
    bool deployment_is_current = request.deployment_id.has_value();
    if (deployment_is_current) {
        const auto desired_id = existing->desired.deployment_id;
        const auto observed_id = existing->observed.deployment_id;
        if (desired_id != kNoDeployment && desired_id != observed_id) {
            deployment_is_current = *request.deployment_id == desired_id;
        } else if (observed_id != kNoDeployment) {
            deployment_is_current = *request.deployment_id >= observed_id;
        }
    }

    const bool deployment_changed = deployment_is_current && *request.deployment_id != existing->observed.deployment_id;
    if (deployment_changed) {
        // All values below describe one deployment. Never carry them across a
        // deployment boundary, even when the first new heartbeat is sparse.
        observed.measurements = {};
        observed.rpc_state = RpcState::Absent;
        observed.rpc_port = 0;
        observed.progress_pct.reset();
        observed.rpc_memory_current_bytes.reset();
        observed.last_error.reset();
        observed.memory_current_bytes.reset();
        observed.memory_limit_bytes.reset();
        observed.memory_peak_bytes.reset();
    }

    // RPC state and endpoint belong to a specific deployment.
    // Heartbeats without deployment_id must not change RPC readiness.
    if (deployment_is_current) {
        if (request.rpc_state.has_value()) {
            observed.rpc_state = *request.rpc_state;
        }
        if (request.rpc_port.has_value()) {
            observed.rpc_port = *request.rpc_port;
        }
    }
    if (deployment_is_current) {
        observed.deployment_id = *request.deployment_id;
        if (request.progress_pct.has_value()) {
            observed.progress_pct = request.progress_pct;
        }
        if (request.rpc_memory_current_bytes.has_value()) {
            observed.rpc_memory_current_bytes = request.rpc_memory_current_bytes;
        }
        if (request.last_error_present) {
            observed.last_error = request.last_error;
        }

        // Mark the deployment even when this heartbeat contains no cgroup
        // memory fields; this prevents old values from surviving a restart.
        observed.memory_deployment_id = *request.deployment_id;
        if (request.memory_used_bytes.has_value()) {
            observed.memory_current_bytes = *request.memory_used_bytes;
        }
        if (request.memory_limit_bytes.has_value()) {
            observed.memory_limit_bytes = *request.memory_limit_bytes;
        }
        if (request.memory_peak_bytes.has_value()) {
            observed.memory_peak_bytes = *request.memory_peak_bytes;
        }
    }
    if (deployment_is_current) {
        auto& sample = observed.measurements;
        if (request.rtt_us.value_or(0)) sample.rtt_us = *request.rtt_us;
        if (request.bandwidth_bps.value_or(0)) sample.bandwidth_bps = *request.bandwidth_bps;
        if (request.cpu_score.value_or(0) != 0) sample.cpu_score = *request.cpu_score;
        if (request.mem_bw_Bps) sample.mem_bw_Bps = *request.mem_bw_Bps;
        if (request.memory_available_bytes) sample.available_bytes = *request.memory_available_bytes;
    }
    const auto result = registry_.observe(internal_node_id, observed);
    if (result == ObserveResult::UnknownNode || result == ObserveResult::Invalid) {
        return std::nullopt;
    }
    const auto updated = registry_.find(internal_node_id);
    if (!updated.has_value()) {
        return std::nullopt;
    }
    HeartbeatReply reply;
    reply.server_ts_mono_ns = steady_now_ns();
    reply.node_state = std::string{types::to_string(updated->state)};

    if (updated->desired.action == types::Action::Disband) {
        reply.desired.action = types::Action::Disband;
        reply.desired.deployment_id = updated->desired.deployment_id;
        // Even a delayed heartbeat can deliver Disband. Fence the acknowledgment
        // at the latest accepted sequence, not the delayed request's sequence.
        const auto [first, inserted] = disband_seq_.try_emplace(internal_node_id, updated->observed.seq);
        if (!inserted && result == ObserveResult::Ok && request.seq > first->second &&
            request.deployment_id == updated->desired.deployment_id &&
            (request.rpc_state == RpcState::Stopped || request.rpc_state == RpcState::Absent) &&
            registry_.confirm_disband(internal_node_id, updated->desired.deployment_id, request.seq)) {
            reply.node_state = "left";
        }
    } else {
        const auto leave = pending_leave_.find(internal_node_id);
        const bool leaving = leave != pending_leave_.end();
        // A stale sequence must not refresh node liveness or telemetry, but
        // the leave handshake is control-plane state and remains actionable.
        if (leave != pending_leave_.end()) {
            const bool newly_allowed = leave->second != LeaveState::Allowed;
            leave->second = LeaveState::Allowed;
            if (newly_allowed && on_leave_allowed_) {
                on_leave_allowed_(*updated);
            }
        }

        reply.desired.action = leaving ? types::Action::LeaveAllowed : updated->desired.action;
        reply.desired.deployment_id = updated->desired.deployment_id;
        reply.desired.rpc = updated->desired.rpc;
    }

    reply.next_heartbeat_ms = kDefaultHeartbeatMs;
    reply.loss_timeout_ms = kDefaultLossTimeoutMs;
    return reply;
}

std::optional<LeaveReply> RegistryAgentBackend::leave(const LeaveRequest& request) {
    if (request.swarm_id != swarm_id_) {
        return std::nullopt;
    }
    const auto external_it = external_to_internal_.find(request.node_id);
    if (external_it == external_to_internal_.end()) {
        return std::nullopt;
    }
    const auto& internal_node_id = external_it->second;
    if (!registry_.find(internal_node_id).has_value()) {
        return std::nullopt;
    }
    pending_leave_.try_emplace(internal_node_id, LeaveState::Requested);
    return LeaveReply{.requested = true};
}

std::optional<std::string> RegistryAgentBackend::complete_leave(const std::string& node_id,
                                                                std::chrono::steady_clock::time_point now) {
    const auto leave = pending_leave_.find(node_id);
    if (leave == pending_leave_.end() || leave->second != LeaveState::Allowed) {
        return std::nullopt;
    }
    const auto node = registry_.find(node_id);
    if (!node || node->state == NodeState::Left || node->desired.action == types::Action::Disband ||
        now - node->observed.last_seen < std::chrono::milliseconds{kDefaultLossTimeoutMs}) {
        return std::nullopt;
    }
    pending_leave_.erase(leave);
    registry_.mark_left(node_id);
    return node->name;
}

bool RegistryAgentBackend::is_leave_allowed(const std::string& node_id) const {
    const auto leave = pending_leave_.find(node_id);
    return leave != pending_leave_.end() && leave->second == LeaveState::Allowed;
}

RegistryStateProvider::RegistryStateProvider(NodeRegistry& registry, AddressFn address, ChatBackend* chat,
                                             std::uint32_t total_layers, DeploymentFn deployment)
    : registry_(registry),
      address_(std::move(address)),
      chat_(chat),
      total_layers_(total_layers),
      deployment_(std::move(deployment)) {}

StateSnapshot RegistryStateProvider::snapshot() const {
    StateSnapshot result;
    const auto model_state = registry_.model_state();
    result.state = swarm_state_for(model_state);
    result.model_state = std::string{types::to_string(model_state)};
    result.rebuild_pending = model_state == ModelState::RebuildPending;
    if (address_) {
        result.address = address_();
    }

    const bool model_started = model_state != ModelState::NotStarted;
    for (const auto& node : registry_.snapshot()) {
        if (node.state == NodeState::Left) {
            continue;
        }
        NodeStateEntry entry;
        entry.name = node.name;
        entry.role = std::string{to_string(node.role)};
        entry.memory_gb = static_cast<double>(node.memory_limit_bytes) / static_cast<double>(types::kGib);
        if (model_started && node.verified_layers.has_value() && !node.verified_layers->range.empty()) {
            const auto& range = node.verified_layers->range;
            for (auto layer = range.first; layer < range.end; ++layer) {
                entry.layers.push_back(static_cast<std::uint16_t>(layer));
            }
            if (const auto share = registry_.work_share(node.node_id, total_layers_);
                share && range.end <= total_layers_) {
                entry.work_share_pct = *share * 100.0;
            }
        }
        if (node.observed.measurements.rtt_us > 0) {
            entry.rtt_ms = static_cast<double>(node.observed.measurements.rtt_us) / 1000.0;
        }
        entry.state = node_state_name(node.state);
        result.nodes.push_back(std::move(entry));
    }

    if (const auto base = registry_.base_measurement(); base.has_value()) {
        result.speeds.s1_single_pc = base->gen_tps;
        result.speeds.baseline_mode = std::string{to_string(base->mode)};
    }
    if (chat_ != nullptr) {
        const auto chat_snapshot = chat_->snapshot();
        if (chat_snapshot.model.availability == dispatcher::ModelAvailability::Disbanding) {
            result.state = "disbanding";
        }
        result.speeds.predicted_tok_s = chat_snapshot.model.predicted_tok_s;
        result.speeds.last_answer_tok_s = chat_snapshot.last_answer_tok_s;
        result.queue.active = chat_snapshot.active;
        result.queue.waiting = chat_snapshot.waiting;
    }
    if (deployment_) {
        const auto deployment = deployment_();
        result.state = deployment.state;
        result.deploy_phase = deployment.phase;
        result.speeds.actual_tok_s = deployment.actual_tok_s.value_or(0.0);
    }
    return result;
}

}  // namespace swarm::initiator::http
