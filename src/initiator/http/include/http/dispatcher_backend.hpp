#pragma once  // NOLINT(llvm-header-guard)

#include <chrono>
#include <functional>
#include <memory>

#include "http/backend.hpp"

namespace swarm::initiator::dispatcher {
class ChatDispatcher;
class EngineGateway;
}  // namespace swarm::initiator::dispatcher

namespace swarm::initiator::http {

// Adapter over the existing ChatDispatcher without modifying it. Tracks a
// minimal request lifecycle locally so the HTTP layer can pre-check SSE attach
// statuses before starting the stream.
class DispatcherChatBackend final : public ChatBackend {
   public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;

    explicit DispatcherChatBackend(dispatcher::ChatDispatcher& dispatcher, Clock clock = {});
    ~DispatcherChatBackend() override = default;

    [[nodiscard]] dispatcher::SubmitResult submit(dispatcher::ChatRequest request) override;
    [[nodiscard]] dispatcher::CancelStatus cancel(types::RequestId id) override;
    [[nodiscard]] dispatcher::AttachStatus check_attach(types::RequestId id) override;
    [[nodiscard]] dispatcher::AttachStatus attach(types::RequestId id, std::shared_ptr<dispatcher::ChatEventSink> sink,
                                                  std::uint64_t attach_epoch) override;
    void disconnect(types::RequestId id, std::uint64_t attach_epoch) override;
    [[nodiscard]] dispatcher::DispatcherSnapshot snapshot() const override;

    struct State;

   private:
    dispatcher::ChatDispatcher& dispatcher_;
    std::shared_ptr<State> state_;
};

class EngineContextEstimator final : public ContextEstimator {
   public:
    explicit EngineContextEstimator(dispatcher::EngineGateway& gateway);
    ~EngineContextEstimator() override = default;

    void estimate(const nlohmann::json& messages, EstimateCallback callback) override;

   private:
    dispatcher::EngineGateway& gateway_;
};

}  // namespace swarm::initiator::http
