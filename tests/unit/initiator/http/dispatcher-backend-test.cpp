#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "dispatcher/chat_dispatcher.hpp"
#include "dispatcher/chat_event.hpp"
#include "dispatcher/chat_request.hpp"
#include "dispatcher/engine_gateway.hpp"
#include "dispatcher/uuid.hpp"
#include "http/dispatcher_backend.hpp"

namespace swarm::initiator::http {
namespace {

constexpr std::string_view kRequestId = "00000000-0000-4000-8000-000000000003";

class RecordingSink final : public dispatcher::ChatEventSink {
   public:
    [[nodiscard]] bool send(const dispatcher::ChatEvent& /*event*/) override { return true; }
    void close() override { closed = true; }
    bool closed = false;
};

class FakeHandle final : public dispatcher::GenerationHandle {
   public:
    void cancel() override { cancelled = true; }
    bool cancelled = false;
};

class FakeEngine final : public dispatcher::EngineGateway {
   public:
    std::optional<dispatcher::ContextEstimate> estimate_value;
    types::ErrorCode estimate_code = types::ErrorCode::ModelNotStarted;
    bool defer_estimate = false;
    const nlohmann::json* saved_messages = nullptr;
    EstimateCallback saved_callback;
    dispatcher::GenerationCallbacks callbacks;
    bool started = false;

    [[nodiscard]] std::unique_ptr<dispatcher::GenerationHandle> start_generation(
        const dispatcher::GenerationRequest& /*request*/,
        dispatcher::GenerationCallbacks generation_callbacks) override {
        started = true;
        callbacks = std::move(generation_callbacks);
        return std::make_unique<FakeHandle>();
    }

    void estimate_context(const nlohmann::json& messages, EstimateCallback callback) override {
        if (defer_estimate) {
            saved_messages = &messages;
            saved_callback = std::move(callback);
            return;
        }
        if (callback) {
            callback(estimate_value, estimate_code);
        }
    }
};

[[nodiscard]] dispatcher::ParseResult make_request(std::string_view request_id = kRequestId) {
    nlohmann::json body{
        {"request_id", std::string{request_id}},
        {"messages", nlohmann::json::array({nlohmann::json{{"role", "user"}, {"content", "hello"}}})},
        {"params", nlohmann::json::object()},
    };
    return dispatcher::parse_chat_request(body.dump());
}

TEST(DispatcherChatBackend, TracksSubmitAttachDisconnectLifecycle) {
    FakeEngine engine;
    dispatcher::ChatDispatcher dispatcher{engine};
    dispatcher.set_model_status(dispatcher::ModelStatus{
        .availability = dispatcher::ModelAvailability::Placing, .deployment_id = 1, .predicted_tok_s = 0.0});
    DispatcherChatBackend backend{dispatcher};

    const auto parsed = make_request();
    ASSERT_EQ(parsed.status, dispatcher::ParseStatus::Ok);
    const auto id = parsed.request.id;
    EXPECT_EQ(backend.check_attach(id), dispatcher::AttachStatus::UnknownRequest);

    const auto submitted = backend.submit(parsed.request);
    ASSERT_EQ(submitted.status, dispatcher::SubmitStatus::Accepted);
    EXPECT_EQ(submitted.request_id_text, std::string{kRequestId});
    EXPECT_EQ(submitted.events_url, "/api/v1/chat/" + std::string{kRequestId} + "/events");
    EXPECT_EQ(backend.check_attach(id), dispatcher::AttachStatus::Ok);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(backend.attach(id, sink, 1), dispatcher::AttachStatus::Ok);
    EXPECT_EQ(backend.check_attach(id), dispatcher::AttachStatus::AlreadyAttached);

    backend.disconnect(id, 99);
    EXPECT_EQ(backend.check_attach(id), dispatcher::AttachStatus::AlreadyAttached);
    backend.disconnect(id, 1);
    EXPECT_EQ(backend.check_attach(id), dispatcher::AttachStatus::Finished);
}

TEST(DispatcherChatBackend, NormalTerminalClosesLifecycleSink) {
    FakeEngine engine;
    dispatcher::ChatDispatcher dispatcher{engine};
    dispatcher.set_model_status(dispatcher::ModelStatus{
        .availability = dispatcher::ModelAvailability::Ready, .deployment_id = 1, .predicted_tok_s = 0.0});
    DispatcherChatBackend backend{dispatcher};

    const auto parsed = make_request();
    ASSERT_EQ(parsed.status, dispatcher::ParseStatus::Ok);
    const auto id = parsed.request.id;
    const auto submitted = backend.submit(parsed.request);
    ASSERT_EQ(submitted.status, dispatcher::SubmitStatus::Accepted);
    ASSERT_TRUE(engine.started);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(backend.attach(id, sink, 1), dispatcher::AttachStatus::Ok);
    EXPECT_EQ(backend.check_attach(id), dispatcher::AttachStatus::AlreadyAttached);

    engine.callbacks.on_started(dispatcher::EngineStartedInfo{
        .request_id = id,
        .input_tokens = 5,
        .deployment_id = 1,
        .generation_epoch = 0,
    });
    engine.callbacks.on_done(dispatcher::GenerationDone{
        .reason = types::DoneReason::Eos,
        .output_tokens = 2,
        .context_tokens = 7,
        .predicted_tok_s = 1.0,
        .timings = std::nullopt,
        .generation_epoch = 0,
    });
    EXPECT_TRUE(sink->closed);
    EXPECT_EQ(backend.check_attach(id), dispatcher::AttachStatus::Finished);
}

TEST(DispatcherChatBackend, ReusedRequestIdAfterTtlBecomesAttachableAgain) {
    std::chrono::steady_clock::time_point now{};
    const auto clock = [&now] { return now; };
    FakeEngine engine;
    dispatcher::ChatDispatcher dispatcher{engine, clock};
    dispatcher.set_model_status(dispatcher::ModelStatus{
        .availability = dispatcher::ModelAvailability::Ready, .deployment_id = 1, .predicted_tok_s = 0.0});
    DispatcherChatBackend backend{dispatcher};

    const auto parsed = make_request();
    ASSERT_EQ(parsed.status, dispatcher::ParseStatus::Ok);
    const auto id = parsed.request.id;
    ASSERT_EQ(backend.submit(parsed.request).status, dispatcher::SubmitStatus::Accepted);
    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(backend.attach(id, sink, 1), dispatcher::AttachStatus::Ok);
    engine.callbacks.on_done(dispatcher::GenerationDone{
        .reason = types::DoneReason::Eos,
        .output_tokens = 1,
        .context_tokens = 1,
        .predicted_tok_s = 1.0,
        .timings = std::nullopt,
        .generation_epoch = 0,
    });
    EXPECT_EQ(backend.check_attach(id), dispatcher::AttachStatus::Finished);

    now += std::chrono::minutes{11};
    dispatcher.on_tick(now);
    EXPECT_EQ(backend.submit(parsed.request).status, dispatcher::SubmitStatus::Accepted);
    EXPECT_EQ(backend.check_attach(id), dispatcher::AttachStatus::Ok);
}

TEST(DispatcherChatBackend, QueuedRequestRemainsAttachableBeyondTtl) {
    std::chrono::steady_clock::time_point now{};
    const auto clock = [&now] { return now; };
    FakeEngine engine;
    dispatcher::ChatDispatcher dispatcher{engine, clock};
    dispatcher.set_model_status(dispatcher::ModelStatus{
        .availability = dispatcher::ModelAvailability::Placing, .deployment_id = 1, .predicted_tok_s = 0.0});
    DispatcherChatBackend backend{dispatcher};
    const auto parsed = make_request();
    ASSERT_EQ(parsed.status, dispatcher::ParseStatus::Ok);
    const auto id = parsed.request.id;
    ASSERT_EQ(backend.submit(parsed.request).status, dispatcher::SubmitStatus::Accepted);

    now += std::chrono::minutes{11};
    dispatcher.on_tick(now);
    EXPECT_EQ(backend.check_attach(id), dispatcher::AttachStatus::Ok);
    EXPECT_EQ(backend.attach(id, std::make_shared<RecordingSink>(), 1), dispatcher::AttachStatus::Ok);
}

TEST(DispatcherChatBackend, ExpiredTerminalRecordBecomesUnknownAfterDispatcherTick) {
    std::chrono::steady_clock::time_point now{};
    const auto clock = [&now] { return now; };
    FakeEngine engine;
    dispatcher::ChatDispatcher dispatcher{engine, clock};
    dispatcher.set_model_status(dispatcher::ModelStatus{
        .availability = dispatcher::ModelAvailability::Placing, .deployment_id = 1, .predicted_tok_s = 0.0});
    DispatcherChatBackend backend{dispatcher};
    const auto parsed = make_request();
    ASSERT_EQ(parsed.status, dispatcher::ParseStatus::Ok);
    const auto id = parsed.request.id;
    ASSERT_EQ(backend.submit(parsed.request).status, dispatcher::SubmitStatus::Accepted);
    ASSERT_EQ(backend.attach(id, std::make_shared<RecordingSink>(), 1), dispatcher::AttachStatus::Ok);
    backend.disconnect(id, 1);
    EXPECT_EQ(backend.check_attach(id), dispatcher::AttachStatus::Finished);

    now += std::chrono::minutes{11};
    EXPECT_EQ(backend.check_attach(id), dispatcher::AttachStatus::Finished);
    dispatcher.on_tick(now);
    EXPECT_EQ(backend.check_attach(id), dispatcher::AttachStatus::UnknownRequest);
}

TEST(DispatcherChatBackend, ContextEstimatorDelegatesToEngineGateway) {
    FakeEngine engine;
    engine.estimate_value = dispatcher::ContextEstimate{.tokens = 100, .limit = 8192, .pct = 1.22};
    engine.estimate_code = types::ErrorCode::ProtocolError;
    EngineContextEstimator estimator{engine};

    std::optional<dispatcher::ContextEstimate> received;
    types::ErrorCode received_code = types::ErrorCode::ProtocolError;
    estimator.estimate(nlohmann::json::array(),
                       [&](std::optional<dispatcher::ContextEstimate> estimate, types::ErrorCode code) {
                           received = estimate;
                           received_code = code;
                       });
    ASSERT_TRUE(received.has_value());
    EXPECT_EQ(received->tokens, 100U);
    EXPECT_EQ(received->limit, 8192U);
    EXPECT_DOUBLE_EQ(received->pct, 1.22);
    EXPECT_EQ(received_code, types::ErrorCode::ProtocolError);
}

TEST(DispatcherChatBackend, ContextEstimatorKeepsMessagesAliveForDeferredCallback) {
    FakeEngine engine;
    engine.defer_estimate = true;
    EngineContextEstimator estimator{engine};

    std::optional<dispatcher::ContextEstimate> received;
    bool called = false;
    {
        nlohmann::json messages = nlohmann::json::array({nlohmann::json{{"role", "user"}, {"content", "alive"}}});
        estimator.estimate(messages, [&](std::optional<dispatcher::ContextEstimate> estimate, types::ErrorCode) {
            received = estimate;
            called = true;
        });
    }
    ASSERT_NE(engine.saved_messages, nullptr);
    EXPECT_EQ(engine.saved_messages->at(0).at("content"), "alive");
    ASSERT_TRUE(static_cast<bool>(engine.saved_callback));
    engine.saved_callback(dispatcher::ContextEstimate{.tokens = 7, .limit = 8192, .pct = 0.08},
                          types::ErrorCode::ProtocolError);
    EXPECT_TRUE(called);
    ASSERT_TRUE(received.has_value());
    EXPECT_EQ(received->tokens, 7U);
}

}  // namespace

}  // namespace swarm::initiator::http
