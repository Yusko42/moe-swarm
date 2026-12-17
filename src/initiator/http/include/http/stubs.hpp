#pragma once  // NOLINT(llvm-header-guard)

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>

#include "http/backend.hpp"

namespace swarm::initiator::http {

class StubAgentBackend final : public AgentBackend {
   public:
    StubAgentBackend();
    ~StubAgentBackend() override = default;

    [[nodiscard]] JoinReply join(const JoinRequest& request) override;
    [[nodiscard]] std::optional<HeartbeatReply> heartbeat(const HeartbeatRequest& request) override;
    [[nodiscard]] std::optional<LeaveReply> leave(const LeaveRequest& request) override;

   private:
    struct NodeRecord {
        std::string node_id;
        std::string node_hw_id;
        std::string hostname;
        std::uint64_t last_seq = 0;
        bool leave_pending = false;
    };

    std::string swarm_id_{std::string{kStubSwarmId}};
    std::uint64_t next_node_ = 2;
    std::unordered_map<std::string, NodeRecord> by_hw_id_;
    std::unordered_map<std::string, std::string> hw_by_node_id_;
};

class StubStateProvider final : public StateProvider {
   public:
    StubStateProvider() = default;
    explicit StubStateProvider(StateSnapshot snapshot) : snapshot_(std::move(snapshot)) {}
    ~StubStateProvider() override = default;

    [[nodiscard]] StateSnapshot snapshot() const override { return snapshot_; }

   private:
    StateSnapshot snapshot_;
};

class StubContextEstimator final : public ContextEstimator {
   public:
    StubContextEstimator() = default;
    ~StubContextEstimator() override = default;

    void estimate(const nlohmann::json& messages, EstimateCallback callback) override;
};

class StubChatBackend final : public ChatBackend {
   public:
    StubChatBackend() = default;
    ~StubChatBackend() override = default;

    [[nodiscard]] dispatcher::SubmitResult submit(dispatcher::ChatRequest request) override;
    [[nodiscard]] dispatcher::CancelStatus cancel(types::RequestId id) override;
    [[nodiscard]] dispatcher::AttachStatus check_attach(types::RequestId id) override;
    [[nodiscard]] dispatcher::AttachStatus attach(types::RequestId id, std::shared_ptr<dispatcher::ChatEventSink> sink,
                                                  std::uint64_t attach_epoch) override;
    void disconnect(types::RequestId id, std::uint64_t attach_epoch) override;
    [[nodiscard]] dispatcher::DispatcherSnapshot snapshot() const override;
};

}  // namespace swarm::initiator::http
