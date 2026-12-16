#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <nlohmann/json.hpp>

#include "fakes.hpp"

namespace swarm::initiator::dispatcher::test {
namespace {

[[nodiscard]] ModelStatus ready_status(types::DeploymentId deployment_id = 7) {
    return ModelStatus{
        .availability = ModelAvailability::Ready,
        .deployment_id = deployment_id,
        .predicted_tok_s = 5.0,
    };
}

TEST(DispatcherCancelTest, CancelsQueuedRequestAndUpdatesPosition) {
    Harness harness;
    harness.dispatcher.set_model_status(ModelStatus{.availability = ModelAvailability::Placing});

    const auto first = harness.dispatcher.submit(make_request(uuid_for(1)));
    const auto second = harness.dispatcher.submit(make_request(uuid_for(2)));
    ASSERT_EQ(first.status, SubmitStatus::Accepted);
    ASSERT_EQ(second.status, SubmitStatus::Accepted);

    EXPECT_EQ(harness.dispatcher.cancel(first.request_id), CancelStatus::CancelledWaiting);
    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 1U);
    EXPECT_EQ(harness.dispatcher.cancel(first.request_id), CancelStatus::AlreadyTerminal);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(second.request_id, sink, 1), AttachStatus::Ok);
    const auto queued = nlohmann::json::parse(sink->events.back().data);
    EXPECT_EQ(sink->events.back().event, event_names::kQueued);
    EXPECT_EQ(queued.at("position"), 1U);
}

TEST(DispatcherCancelTest, CancelsActiveRequestAndWaitsForEngine) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);
    ASSERT_EQ(harness.engine.starts.size(), 1U);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Ok);

    harness.engine.started(0, 4, 7);
    EXPECT_EQ(harness.dispatcher.cancel(submitted.request_id), CancelStatus::CancelledActive);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 1U);
    EXPECT_TRUE(sink->closed);
    ASSERT_FALSE(harness.engine.starts.empty());
    ASSERT_NE(harness.engine.starts[0].handle, nullptr);
    EXPECT_TRUE(harness.engine.starts[0].state->cancelled);

    ASSERT_EQ(sink->events.size(), 3U);
    EXPECT_EQ(sink->events[2].event, event_names::kDone);
    const auto done = nlohmann::json::parse(sink->events[2].data);
    EXPECT_EQ(done.at("reason"), "stopped");

    harness.engine.done(0, GenerationDone{
                               .reason = types::DoneReason::Eos,
                               .output_tokens = 1,
                               .context_tokens = 5,
                               .predicted_tok_s = 0.0,
                               .timings = std::nullopt,
                               .generation_epoch = 0,
                           });
    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
    EXPECT_EQ(sink->events.size(), 3U);
}

TEST(DispatcherCancelTest, SynchronousTerminalCallbackDuringCancelDoesNotWin) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Ok);
    harness.engine.started(0, 4, 7);
    ASSERT_FALSE(harness.engine.starts.empty());
    ASSERT_NE(harness.engine.starts[0].handle, nullptr);

    harness.engine.starts[0].handle->on_cancel = [&harness] {
        harness.engine.done(0, GenerationDone{
                                   .reason = types::DoneReason::Eos,
                                   .output_tokens = 1,
                                   .context_tokens = 5,
                                   .predicted_tok_s = 0.0,
                                   .timings = std::nullopt,
                                   .generation_epoch = 0,
                               });
    };

    EXPECT_EQ(harness.dispatcher.cancel(submitted.request_id), CancelStatus::CancelledActive);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
    ASSERT_EQ(sink->events.size(), 3U);
    EXPECT_EQ(sink->events[2].event, event_names::kDone);
    EXPECT_EQ(nlohmann::json::parse(sink->events[2].data).at("reason"), "stopped");
    ASSERT_FALSE(harness.engine.starts.empty());
    EXPECT_TRUE(harness.engine.starts[0].state->cancelled);
    EXPECT_TRUE(harness.engine.starts[0].state->alive_after_cancel);
    EXPECT_TRUE(harness.engine.starts[0].state->destroyed);
}

TEST(DispatcherCancelTest, CancelledActiveReleasesSlotByGraceDeadline) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto first = harness.dispatcher.submit(make_request(uuid_for(1)));
    const auto second = harness.dispatcher.submit(make_request(uuid_for(2)));
    ASSERT_EQ(first.status, SubmitStatus::Accepted);
    ASSERT_EQ(second.status, SubmitStatus::Accepted);
    ASSERT_EQ(harness.engine.starts.size(), 1U);

    harness.engine.started(0, 4, 7);
    EXPECT_EQ(harness.dispatcher.cancel(first.request_id), CancelStatus::CancelledActive);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 1U);

    harness.clock.advance(std::chrono::seconds{3});
    harness.dispatcher.on_tick(harness.clock.now);

    EXPECT_EQ(harness.dispatcher.snapshot().active, 1U);
    EXPECT_EQ(harness.engine.starts.size(), 2U);
}

TEST(DispatcherCancelTest, RepeatedCancelReleasesExpiredGraceWithoutTick) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);
    harness.engine.started(0, 4, 7);
    ASSERT_EQ(harness.dispatcher.cancel(submitted.request_id), CancelStatus::CancelledActive);

    harness.clock.advance(std::chrono::seconds{3});
    EXPECT_EQ(harness.dispatcher.cancel(submitted.request_id), CancelStatus::AlreadyTerminal);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
}

TEST(DispatcherCancelTest, LateEngineCallbacksAfterCancelAreIgnored) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Ok);
    harness.engine.started(0, 4, 7);
    ASSERT_EQ(harness.dispatcher.cancel(submitted.request_id), CancelStatus::CancelledActive);
    const auto events_before = sink->events.size();

    harness.engine.token(0, "late");
    harness.engine.error(0, GenerationFailure{
                                .code = types::ErrorCode::EngineCrashed,
                                .message = "late",
                                .input_tokens = std::nullopt,
                                .limit = std::nullopt,
                                .generation_epoch = 0,
                            });

    EXPECT_EQ(sink->events.size(), events_before);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
}

}  // namespace
}  // namespace swarm::initiator::dispatcher::test
