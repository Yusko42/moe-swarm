#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "dispatcher/dispatcher_config.hpp"
#include "fakes.hpp"

namespace swarm::initiator::dispatcher::test {
namespace {

static_assert(kPreAttachMaxEvents <= 1024, "pre-attach buffer must fit SseStream defaults");

[[nodiscard]] ModelStatus ready_status(types::DeploymentId deployment_id = 7) {
    return ModelStatus{
        .availability = ModelAvailability::Ready,
        .deployment_id = deployment_id,
        .predicted_tok_s = 5.0,
    };
}

TEST(DispatcherEventsTest, AttachesAfterTerminalAndClosesExactlyOnce) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);
    harness.engine.started(0, 10, 7);
    harness.engine.token(0, "text");
    harness.engine.done(0, GenerationDone{
                               .reason = types::DoneReason::Eos,
                               .output_tokens = 1,
                               .context_tokens = 11,
                               .predicted_tok_s = 4.0,
                               .timings = std::nullopt,
                               .generation_epoch = 0,
                           });

    auto first = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, first, 1), AttachStatus::Ok);
    ASSERT_EQ(first->events.size(), 4U);
    EXPECT_EQ(first->events[0].event, event_names::kAccepted);
    EXPECT_EQ(first->events[1].event, event_names::kStarted);
    EXPECT_EQ(first->events[2].event, event_names::kToken);
    EXPECT_EQ(first->events[3].event, event_names::kDone);
    EXPECT_TRUE(first->closed);

    auto second = std::make_shared<RecordingSink>();
    EXPECT_EQ(harness.dispatcher.attach(submitted.request_id, second, 2), AttachStatus::Finished);
}

TEST(DispatcherEventsTest, SecondAttachWhileStreamIsOpenIsRejected) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto first = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, first, 1), AttachStatus::Ok);

    auto second = std::make_shared<RecordingSink>();
    EXPECT_EQ(harness.dispatcher.attach(submitted.request_id, second, 2), AttachStatus::AlreadyAttached);

    harness.engine.started(0, 10, 7);
    harness.engine.done(0, GenerationDone{
                               .reason = types::DoneReason::Eos,
                               .output_tokens = 1,
                               .context_tokens = 11,
                               .predicted_tok_s = 4.0,
                               .timings = std::nullopt,
                               .generation_epoch = 0,
                           });

    auto third = std::make_shared<RecordingSink>();
    EXPECT_EQ(harness.dispatcher.attach(submitted.request_id, third, 3), AttachStatus::Finished);
}

TEST(DispatcherEventsTest, BufferOverflowCancelsActiveRequest) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);
    harness.engine.started(0, 10, 7);

    const std::string chunk(256, 'x');
    for (std::size_t index = 0; index < 1000; ++index) {
        harness.engine.token(0, chunk);
    }

    EXPECT_EQ(harness.dispatcher.snapshot().active, 1U);
    ASSERT_FALSE(harness.engine.starts.empty());
    ASSERT_NE(harness.engine.starts[0].handle, nullptr);
    EXPECT_TRUE(harness.engine.starts[0].state->cancelled);

    harness.clock.advance(std::chrono::seconds{3});
    harness.dispatcher.on_tick(harness.clock.now);

    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
}

TEST(DispatcherEventsTest, QueuedBufferOverflowRemovesRequest) {
    Harness harness;
    harness.dispatcher.set_model_status(ModelStatus{.availability = ModelAvailability::Placing});

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    for (std::size_t index = 0; index < 5000; ++index) {
        harness.dispatcher.broadcast_notice(Notice{
            .code = types::NoticeCode::Rebuilding,
            .progress_pct = std::nullopt,
            .eta_ms = std::nullopt,
        });
    }

    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 0U);
    EXPECT_EQ(harness.dispatcher.cancel(submitted.request_id), CancelStatus::AlreadyTerminal);
}

TEST(DispatcherEventsTest, LiveSinkFailureAbortsQueuedRequest) {
    Harness harness;
    harness.dispatcher.set_model_status(ModelStatus{.availability = ModelAvailability::Placing});

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Ok);
    sink->fail = true;
    harness.dispatcher.broadcast_notice(Notice{
        .code = types::NoticeCode::Rebuilding,
        .progress_pct = std::nullopt,
        .eta_ms = std::nullopt,
    });

    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 0U);
    EXPECT_EQ(harness.dispatcher.cancel(submitted.request_id), CancelStatus::AlreadyTerminal);
}

TEST(DispatcherEventsTest, QueuedOverflowUpdatesRemainingPosition) {
    Harness harness;
    harness.dispatcher.set_model_status(ModelStatus{.availability = ModelAvailability::Placing});

    const auto first = harness.dispatcher.submit(make_request(uuid_for(1)));
    const auto second = harness.dispatcher.submit(make_request(uuid_for(2)));
    ASSERT_EQ(first.status, SubmitStatus::Accepted);
    ASSERT_EQ(second.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(second.request_id, sink, 1), AttachStatus::Ok);

    for (std::size_t index = 0; index < 5000; ++index) {
        harness.dispatcher.broadcast_notice(Notice{
            .code = types::NoticeCode::Rebuilding,
            .progress_pct = std::nullopt,
            .eta_ms = std::nullopt,
        });
    }

    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 1U);
    std::optional<nlohmann::json> last_queued;
    for (const auto& event : sink->events) {
        if (event.event == event_names::kQueued) {
            last_queued = nlohmann::json::parse(event.data);
        }
    }
    ASSERT_TRUE(last_queued.has_value());
    const auto queued = last_queued.value_or(nlohmann::json{});
    EXPECT_EQ(queued.at("position"), 1U);
}

TEST(DispatcherEventsTest, AttachReplayFailureAbortsQueuedRequest) {
    Harness harness;
    harness.dispatcher.set_model_status(ModelStatus{.availability = ModelAvailability::Placing});

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    sink->fail = true;
    EXPECT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Finished);
    EXPECT_TRUE(sink->closed);
    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 0U);
    EXPECT_EQ(harness.dispatcher.cancel(submitted.request_id), CancelStatus::AlreadyTerminal);
}

TEST(DispatcherEventsTest, TerminalDoneSendFailureStillClosesSink) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Ok);
    harness.engine.started(0, 10, 7);

    sink->fail = true;
    harness.engine.done(0, GenerationDone{
                               .reason = types::DoneReason::Eos,
                               .output_tokens = 1,
                               .context_tokens = 11,
                               .predicted_tok_s = 4.0,
                               .timings = std::nullopt,
                               .generation_epoch = 0,
                           });

    EXPECT_TRUE(sink->closed);
    EXPECT_EQ(sink->events.size(), 2U);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
}

TEST(DispatcherEventsTest, TerminalErrorSendFailureStillClosesSink) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Ok);
    harness.engine.started(0, 10, 7);

    sink->fail = true;
    harness.engine.error(0, GenerationFailure{
                                .code = types::ErrorCode::EngineCrashed,
                                .message = "crash",
                                .input_tokens = std::nullopt,
                                .limit = std::nullopt,
                                .generation_epoch = 0,
                            });

    EXPECT_TRUE(sink->closed);
    EXPECT_EQ(sink->events.size(), 2U);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
}

TEST(DispatcherEventsTest, DisconnectRemovesQueuedRequest) {
    Harness harness;
    harness.dispatcher.set_model_status(ModelStatus{.availability = ModelAvailability::Placing});

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 7), AttachStatus::Ok);
    harness.dispatcher.on_stream_disconnected(submitted.request_id, 7);

    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 0U);
    EXPECT_EQ(harness.dispatcher.cancel(submitted.request_id), CancelStatus::AlreadyTerminal);
}

TEST(DispatcherEventsTest, DisconnectCancelsActiveRequest) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 7), AttachStatus::Ok);
    harness.engine.started(0, 10, 7);
    harness.dispatcher.on_stream_disconnected(submitted.request_id, 7);

    EXPECT_EQ(harness.dispatcher.snapshot().active, 1U);
    ASSERT_FALSE(harness.engine.starts.empty());
    ASSERT_NE(harness.engine.starts[0].handle, nullptr);
    EXPECT_TRUE(harness.engine.starts[0].state->cancelled);

    harness.clock.advance(std::chrono::seconds{3});
    harness.dispatcher.on_tick(harness.clock.now);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
}

}  // namespace
}  // namespace swarm::initiator::dispatcher::test
