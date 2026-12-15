#include "http/dispatcher_backend.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>

#include "dispatcher/chat_dispatcher.hpp"
#include "dispatcher/dispatcher_config.hpp"
#include "dispatcher/engine_gateway.hpp"
#include "dispatcher/uuid.hpp"

namespace swarm::initiator::http {
namespace {

enum class Lifecycle : std::uint8_t { Known, Attached, Closed };

struct Record {
    Lifecycle state = Lifecycle::Known;
    std::uint64_t attach_epoch = 0;
    std::chrono::steady_clock::time_point updated_at{};
};

}  // namespace

struct DispatcherChatBackend::State {
    explicit State(Clock clock_value) : clock(std::move(clock_value)) {
        if (!clock) {
            clock = [] { return std::chrono::steady_clock::now(); };
        }
    }

    [[nodiscard]] std::chrono::steady_clock::time_point now() const { return clock(); }

    void prune(std::chrono::steady_clock::time_point current) {
        for (auto it = records.begin(); it != records.end();) {
            if (it->second.state != Lifecycle::Attached &&
                current - it->second.updated_at >= dispatcher::kIdempotencyTtl) {
                it = records.erase(it);
            } else {
                ++it;
            }
        }
    }

    Clock clock;
    std::unordered_map<std::string, Record> records;
};

namespace {

class LifecycleSink final : public dispatcher::ChatEventSink {
   public:
    LifecycleSink(std::shared_ptr<dispatcher::ChatEventSink> inner, std::weak_ptr<DispatcherChatBackend::State> state,
                  std::string key, std::uint64_t attach_epoch)
        : inner_(std::move(inner)), state_(std::move(state)), key_(std::move(key)), attach_epoch_(attach_epoch) {}

    [[nodiscard]] bool send(const dispatcher::ChatEvent& event) override {
        return inner_ != nullptr && inner_->send(event);
    }

    void close() override {
        if (!closed_) {
            closed_ = true;
            if (const auto state = state_.lock()) {
                if (const auto it = state->records.find(key_); it != state->records.end() &&
                                                               it->second.state == Lifecycle::Attached &&
                                                               it->second.attach_epoch == attach_epoch_) {
                    it->second.state = Lifecycle::Closed;
                    it->second.updated_at = state->now();
                }
            }
        }
        if (inner_ != nullptr) {
            inner_->close();
        }
    }

   private:
    std::shared_ptr<dispatcher::ChatEventSink> inner_;
    std::weak_ptr<DispatcherChatBackend::State> state_;
    std::string key_;
    std::uint64_t attach_epoch_ = 0;
    bool closed_ = false;
};

}  // namespace

DispatcherChatBackend::DispatcherChatBackend(dispatcher::ChatDispatcher& dispatcher, Clock clock)
    : dispatcher_(dispatcher), state_(std::make_shared<State>(std::move(clock))) {}

dispatcher::SubmitResult DispatcherChatBackend::submit(dispatcher::ChatRequest request) {
    const auto current = state_->now();
    state_->prune(current);
    auto result = dispatcher_.submit(std::move(request));
    if (result.status == dispatcher::SubmitStatus::Accepted) {
        const auto key = dispatcher::format_uuid(result.request_id);
        state_->records[key] = Record{.state = Lifecycle::Known, .attach_epoch = 0, .updated_at = current};
    } else if (result.status == dispatcher::SubmitStatus::Duplicate) {
        const auto key = dispatcher::format_uuid(result.request_id);
        auto [it, inserted] = state_->records.try_emplace(
            key, Record{.state = Lifecycle::Known, .attach_epoch = 0, .updated_at = current});
        if (!inserted) {
            it->second.updated_at = current;
        }
    }
    return result;
}

dispatcher::CancelStatus DispatcherChatBackend::cancel(types::RequestId id) { return dispatcher_.cancel(id); }

dispatcher::AttachStatus DispatcherChatBackend::check_attach(types::RequestId id) {
    state_->prune(state_->now());
    const auto it = state_->records.find(dispatcher::format_uuid(id));
    if (it == state_->records.end()) {
        return dispatcher::AttachStatus::UnknownRequest;
    }
    switch (it->second.state) {
        case Lifecycle::Known:
            return dispatcher::AttachStatus::Ok;
        case Lifecycle::Attached:
            return dispatcher::AttachStatus::AlreadyAttached;
        case Lifecycle::Closed:
            return dispatcher::AttachStatus::Finished;
    }
    return dispatcher::AttachStatus::UnknownRequest;
}

dispatcher::AttachStatus DispatcherChatBackend::attach(types::RequestId id,
                                                       std::shared_ptr<dispatcher::ChatEventSink> sink,
                                                       std::uint64_t attach_epoch) {
    const auto current = state_->now();
    state_->prune(current);
    const auto key = dispatcher::format_uuid(id);
    const auto previous_it = state_->records.find(key);
    const std::optional<Record> previous =
        previous_it == state_->records.end() ? std::nullopt : std::optional<Record>{previous_it->second};

    // Mark Attached before calling the dispatcher: attach() may synchronously
    // replay pending terminal events and close the sink inside the call.
    state_->records[key] = Record{.state = Lifecycle::Attached, .attach_epoch = attach_epoch, .updated_at = current};
    auto lifecycle_sink = std::make_shared<LifecycleSink>(std::move(sink), state_, key, attach_epoch);
    const auto status = dispatcher_.attach(id, std::move(lifecycle_sink), attach_epoch);
    if (status == dispatcher::AttachStatus::Ok) {
        if (const auto it = state_->records.find(key);
            it != state_->records.end() && it->second.state == Lifecycle::Attached) {
            it->second.updated_at = current;
        }
    } else if (status == dispatcher::AttachStatus::Finished) {
        if (const auto it = state_->records.find(key); it != state_->records.end()) {
            it->second.state = Lifecycle::Closed;
            it->second.updated_at = current;
        }
    } else {
        if (previous.has_value()) {
            state_->records[key] = *previous;
        } else {
            state_->records.erase(key);
        }
    }
    return status;
}

void DispatcherChatBackend::disconnect(types::RequestId id, std::uint64_t attach_epoch) {
    const auto current = state_->now();
    const auto key = dispatcher::format_uuid(id);
    const auto it = state_->records.find(key);
    if (it == state_->records.end()) {
        return;
    }
    if (it->second.state != Lifecycle::Attached || it->second.attach_epoch != attach_epoch) {
        return;
    }
    dispatcher_.on_stream_disconnected(id, attach_epoch);
    it->second.state = Lifecycle::Closed;
    it->second.updated_at = current;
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
