#pragma once  // NOLINT(llvm-header-guard)

#include "http/backend.hpp"

namespace swarm::initiator::dispatcher {
class ChatDispatcher;
class EngineGateway;
}  // namespace swarm::initiator::dispatcher

namespace swarm::initiator::http {

// Adapter over the existing ChatDispatcher. Request availability/lifecycle is
// always queried from the dispatcher itself (submit, attach_status, attach,
// disconnect), so TTL and active/queued/terminal states cannot diverge.
class DispatcherChatBackend final : public ChatBackend {
   public:
    explicit DispatcherChatBackend(dispatcher::ChatDispatcher& dispatcher);
    ~DispatcherChatBackend() override = default;

    [[nodiscard]] dispatcher::SubmitResult submit(dispatcher::ChatRequest request) override;
    [[nodiscard]] dispatcher::CancelStatus cancel(types::RequestId id) override;
    [[nodiscard]] dispatcher::AttachStatus check_attach(types::RequestId id) override;
    [[nodiscard]] dispatcher::AttachStatus attach(types::RequestId id, std::shared_ptr<dispatcher::ChatEventSink> sink,
                                                  std::uint64_t attach_epoch) override;
    void disconnect(types::RequestId id, std::uint64_t attach_epoch) override;
    [[nodiscard]] dispatcher::DispatcherSnapshot snapshot() const override;

   private:
    dispatcher::ChatDispatcher& dispatcher_;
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
