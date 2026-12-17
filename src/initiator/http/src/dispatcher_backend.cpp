#include "http/dispatcher_backend.hpp"

#include <memory>
#include <utility>

#include "dispatcher/chat_dispatcher.hpp"
#include "dispatcher/engine_gateway.hpp"

namespace swarm::initiator::http {

DispatcherChatBackend::DispatcherChatBackend(dispatcher::ChatDispatcher& dispatcher) : dispatcher_(dispatcher) {}

dispatcher::SubmitResult DispatcherChatBackend::submit(dispatcher::ChatRequest request) {
    return dispatcher_.submit(std::move(request));
}

dispatcher::CancelStatus DispatcherChatBackend::cancel(types::RequestId id) { return dispatcher_.cancel(id); }

dispatcher::AttachStatus DispatcherChatBackend::check_attach(types::RequestId id) {
    return dispatcher_.attach_status(id);
}

dispatcher::AttachStatus DispatcherChatBackend::attach(types::RequestId id,
                                                       std::shared_ptr<dispatcher::ChatEventSink> sink,
                                                       std::uint64_t attach_epoch) {
    return dispatcher_.attach(id, std::move(sink), attach_epoch);
}

void DispatcherChatBackend::disconnect(types::RequestId id, std::uint64_t attach_epoch) {
    dispatcher_.on_stream_disconnected(id, attach_epoch);
}

dispatcher::DispatcherSnapshot DispatcherChatBackend::snapshot() const { return dispatcher_.snapshot(); }

EngineContextEstimator::EngineContextEstimator(dispatcher::EngineGateway& gateway) : gateway_(gateway) {}

void EngineContextEstimator::estimate(const nlohmann::json& messages, EstimateCallback callback) {
    // EngineGateway::estimate_context takes a reference and may be asynchronous;
    // keep a copy alive as long as the wrapped callback is retained by the gateway.
    auto kept = std::make_shared<nlohmann::json>(messages);
    auto wrapped = [kept, callback = std::move(callback)](std::optional<dispatcher::ContextEstimate> estimate,
                                                          types::ErrorCode code) {
        if (callback) {
            callback(estimate, code);
        }
    };
    gateway_.estimate_context(*kept, std::move(wrapped));
}

}  // namespace swarm::initiator::http
