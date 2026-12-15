#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "http/backend.hpp"
#include "http/stubs.hpp"

namespace swarm::initiator::http::test {

class FakeStateProvider final : public StateProvider {
   public:
    StateSnapshot value;
    mutable int calls = 0;

    [[nodiscard]] StateSnapshot snapshot() const override {
        ++calls;
        return value;
    }
};

// NOLINTNEXTLINE(bugprone-exception-escape): test fake intentionally owns nlohmann::json.
class FakeContextEstimator final : public ContextEstimator {
   public:
    std::optional<dispatcher::ContextEstimate> estimate_value;
    types::ErrorCode error_code = types::ErrorCode::ModelNotStarted;
    bool defer_callback = false;
    nlohmann::json last_messages;
    EstimateCallback deferred_callback;
    int calls = 0;

    void estimate(const nlohmann::json& messages, EstimateCallback callback) override {
        ++calls;
        last_messages = messages;
        if (defer_callback) {
            deferred_callback = std::move(callback);
            return;
        }
        if (callback) {
            callback(estimate_value, error_code);
        }
    }
};

// NOLINTNEXTLINE(bugprone-exception-escape): test fake intentionally owns nlohmann::json payloads.
class FakeChatBackend final : public ChatBackend {
   public:
    dispatcher::DispatcherSnapshot snapshot_value;
    dispatcher::SubmitStatus submit_status = dispatcher::SubmitStatus::Accepted;
    types::Attempt attempt = 1;
    std::string events_url;
    dispatcher::CancelStatus cancel_status = dispatcher::CancelStatus::CancelledWaiting;
    dispatcher::AttachStatus precheck_status = dispatcher::AttachStatus::Ok;
    dispatcher::AttachStatus attach_status = dispatcher::AttachStatus::Ok;
    std::function<void(const std::shared_ptr<dispatcher::ChatEventSink>&)> on_attach;

    std::vector<dispatcher::ChatRequest> submitted;
    std::optional<types::RequestId> last_cancel_id;
    std::optional<types::RequestId> last_attach_id;
    std::uint64_t last_attach_epoch = 0;
    std::shared_ptr<dispatcher::ChatEventSink> last_sink;
    std::atomic<int> disconnect_count{0};
    std::atomic<std::uint64_t> last_disconnect_epoch{0};

    [[nodiscard]] dispatcher::SubmitResult submit(dispatcher::ChatRequest request) override {
        const auto id = request.id;
        const auto id_text = request.id_text;
        submitted.push_back(request);
        dispatcher::SubmitResult result;
        result.status = submit_status;
        result.request_id = id;
        result.request_id_text = id_text;
        result.attempt = attempt;
        result.events_url = events_url.empty() ? "/api/v1/chat/" + id_text + "/events" : events_url;
        return result;
    }

    [[nodiscard]] dispatcher::CancelStatus cancel(types::RequestId id) override {
        last_cancel_id = id;
        return cancel_status;
    }

    [[nodiscard]] dispatcher::AttachStatus check_attach(types::RequestId /*id*/) override { return precheck_status; }

    [[nodiscard]] dispatcher::AttachStatus attach(types::RequestId id, std::shared_ptr<dispatcher::ChatEventSink> sink,
                                                  std::uint64_t attach_epoch) override {
        last_attach_id = id;
        last_attach_epoch = attach_epoch;
        last_sink = sink;
        if (attach_status == dispatcher::AttachStatus::Ok && on_attach) {
            on_attach(sink);
        }
        return attach_status;
    }

    void disconnect(types::RequestId /*id*/, std::uint64_t attach_epoch) override {
        last_disconnect_epoch.store(attach_epoch);
        ++disconnect_count;
    }

    [[nodiscard]] dispatcher::DispatcherSnapshot snapshot() const override { return snapshot_value; }
};

}  // namespace swarm::initiator::http::test
