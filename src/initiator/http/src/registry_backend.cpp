#include "http/registry_backend.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <string>
#include <utility>

#include "registry/node_registry.hpp"
#include "types/types.hpp"

namespace swarm::initiator::http {
namespace {

constexpr std::uint32_t kDefaultTotalLayers = 48;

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

RegistryAgentBackend::RegistryAgentBackend(NodeRegistry& registry, NodeCallback on_join, NodeCallback on_leave)
    : registry_(registry), on_join_(std::move(on_join)), on_leave_(std::move(on_leave)) {}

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
    const auto record = registry_.join(
        request.node_hw_id, request.hostname, NodeRole::Neighbor,
        MemoryBudget{.limit_bytes = request.ram_bytes, .available_bytes = request.mem_available_bytes},
        NodeCaps{.cores = static_cast<unsigned int>(request.cores), .memory_bandwidth_bps = request.mem_bw_Bps},
        request.listen_iface);

    const bool rejoining = has_left(record.node_id);
    pending_leave_.erase(record.node_id);
    if (on_join_ && (rejoining || !internal_to_external_.contains(record.node_id))) {
        on_join_(record);
    }

    JoinReply reply;
    reply.swarm_id = swarm_id_;
    reply.node_id = external_node_id(record.node_id);
    reply.token = std::string{kStubToken};
    reply.heartbeat_ms = kDefaultHeartbeatMs;
    reply.loss_timeout_ms = kDefaultLossTimeoutMs;
    reply.desired = DesiredAction{"measure", record.desired.deployment_id};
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
    if (!existing.has_value()) {
        return std::nullopt;
    }

    ObservedState observed = existing->observed;
    observed.seq = request.seq;
    if (request.rpc_state.has_value()) {
        observed.rpc_state = *request.rpc_state;
    }
    if (request.deployment_id.has_value()) {
        observed.deployment_id = *request.deployment_id;
    }
    if (request.rpc_port.has_value()) {
        observed.rpc_port = *request.rpc_port;
    }
    if (request.rtt_us.has_value()) {
        observed.measurements.rtt_us = *request.rtt_us;
    }
    if (request.bandwidth_bps.has_value()) {
        observed.measurements.bandwidth_bps = *request.bandwidth_bps;
    }
    if (request.cpu_score.has_value()) {
        observed.measurements.cpu_score = *request.cpu_score;
    }

    const auto result = registry_.observe(internal_node_id, observed);
    if (result == ObserveResult::UnknownNode) {
        return std::nullopt;
    }
    const auto updated = registry_.find(internal_node_id);
    if (!updated.has_value()) {
        return std::nullopt;
    }

    HeartbeatReply reply;
    reply.server_ts_mono_ns = steady_now_ns();
    reply.node_state = std::string{types::to_string(updated->state)};
    const auto leave = pending_leave_.find(internal_node_id);
    const bool leaving = leave != pending_leave_.end();
    if (leaving && leave->second == LeaveState::Requested) {
        leave->second = LeaveState::Allowed;
        if (on_leave_) {
            on_leave_(*updated);
        }
    }
    reply.desired = DesiredAction{leaving ? "leave_allowed" : "measure", updated->desired.deployment_id};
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

bool RegistryAgentBackend::has_left(const std::string& internal_node_id) const {
    const auto leave = pending_leave_.find(internal_node_id);
    return leave != pending_leave_.end() && leave->second == LeaveState::Allowed;
}

RegistryStateProvider::RegistryStateProvider(NodeRegistry& registry, AddressFn address, ChatBackend* chat,
                                             const RegistryAgentBackend* agent)
    : registry_(registry), address_(std::move(address)), chat_(chat), agent_(agent) {}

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
        if (agent_ && agent_->has_left(node.node_id)) {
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
            if (const auto share = registry_.work_share(node.node_id, kDefaultTotalLayers); share.has_value()) {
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
        result.speeds.predicted_tok_s = chat_snapshot.model.predicted_tok_s;
        result.speeds.last_answer_tok_s = chat_snapshot.last_answer_tok_s;
        result.queue.active = chat_snapshot.active;
        result.queue.waiting = chat_snapshot.waiting;
    }
    return result;
}

}  // namespace swarm::initiator::http
