#include "http/stubs.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>

#include "dispatcher/chat_dispatcher.hpp"
#include "types/types.hpp"

namespace swarm::initiator::http {
namespace {

[[nodiscard]] std::uint64_t steady_now_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

}  // namespace

StubAgentBackend::StubAgentBackend() = default;

JoinReply StubAgentBackend::join(const JoinRequest& request) {
    if (const auto it = by_hw_id_.find(request.node_hw_id); it != by_hw_id_.end()) {
        it->second.hostname = request.hostname;
        it->second.leave_pending = false;
        it->second.last_seq = 0;
        JoinReply reply;
        reply.swarm_id = swarm_id_;
        reply.node_id = it->second.node_id;
        reply.token = std::string{kStubToken};
        reply.heartbeat_ms = kDefaultHeartbeatMs;
        reply.loss_timeout_ms = kDefaultLossTimeoutMs;
        reply.desired.action = types::Action::Measure;
        return reply;
    }

    std::array<char, 37> buffer{};
    std::snprintf(buffer.data(), buffer.size(), "00000000-0000-4000-8000-%012llx",
                  static_cast<unsigned long long>(next_node_++));
    NodeRecord record{
        .node_id = std::string{buffer.data()}, .node_hw_id = request.node_hw_id, .hostname = request.hostname};
    by_hw_id_.emplace(record.node_hw_id, record);
    hw_by_node_id_.emplace(record.node_id, record.node_hw_id);

    JoinReply reply;
    reply.swarm_id = swarm_id_;
    reply.node_id = record.node_id;
    reply.token = std::string{kStubToken};
    reply.heartbeat_ms = kDefaultHeartbeatMs;
    reply.loss_timeout_ms = kDefaultLossTimeoutMs;
    reply.desired.action = types::Action::Measure;
    return reply;
}

std::optional<HeartbeatReply> StubAgentBackend::heartbeat(const HeartbeatRequest& request) {
    if (request.swarm_id != swarm_id_) {
        return std::nullopt;
    }
    const auto node_it = hw_by_node_id_.find(request.node_id);
    if (node_it == hw_by_node_id_.end()) {
        return std::nullopt;
    }
    auto& node = by_hw_id_.at(node_it->second);
    if (node.last_seq == 0 || request.seq > node.last_seq) {
        node.last_seq = request.seq;
    }

    HeartbeatReply reply;
    reply.server_ts_mono_ns = steady_now_ns();
    reply.node_state = node.leave_pending ? "leaving" : "idle";
    reply.desired.action = node.leave_pending ? types::Action::LeaveAllowed : types::Action::Measure;
    reply.next_heartbeat_ms = kDefaultHeartbeatMs;
    reply.loss_timeout_ms = kDefaultLossTimeoutMs;
    return reply;
}

std::optional<LeaveReply> StubAgentBackend::leave(const LeaveRequest& request) {
    if (request.swarm_id != swarm_id_) {
        return std::nullopt;
    }
    const auto node_it = hw_by_node_id_.find(request.node_id);
    if (node_it == hw_by_node_id_.end()) {
        return std::nullopt;
    }
    by_hw_id_.at(node_it->second).leave_pending = true;
    return LeaveReply{.requested = true};
}

void StubContextEstimator::estimate(const nlohmann::json& /*messages*/, EstimateCallback callback) {
    if (callback) {
        callback(std::nullopt, types::ErrorCode::ModelNotStarted);
    }
}

dispatcher::SubmitResult StubChatBackend::submit(dispatcher::ChatRequest request) {
    dispatcher::SubmitResult result;
    result.status = dispatcher::SubmitStatus::ModelNotStarted;
    result.request_id = request.id;
    result.request_id_text = request.id_text;
    result.attempt = 1;
    return result;
}

dispatcher::CancelStatus StubChatBackend::cancel(types::RequestId /*id*/) {
    return dispatcher::CancelStatus::UnknownRequest;
}

dispatcher::AttachStatus StubChatBackend::check_attach(types::RequestId /*id*/) {
    return dispatcher::AttachStatus::UnknownRequest;
}

dispatcher::AttachStatus StubChatBackend::attach(types::RequestId /*id*/,
                                                 std::shared_ptr<dispatcher::ChatEventSink> /*sink*/,
                                                 std::uint64_t /*attach_epoch*/) {
    return dispatcher::AttachStatus::UnknownRequest;
}

void StubChatBackend::disconnect(types::RequestId /*id*/, std::uint64_t /*attach_epoch*/) {}

dispatcher::DispatcherSnapshot StubChatBackend::snapshot() const { return {}; }

HttpDependencies make_default_dependencies() {
    return HttpDependencies{
        .agent = std::make_shared<StubAgentBackend>(),
        .chat = std::make_shared<StubChatBackend>(),
        .state = std::make_shared<StubStateProvider>(),
        .context = std::make_shared<StubContextEstimator>(),
    };
}

}  // namespace swarm::initiator::http
