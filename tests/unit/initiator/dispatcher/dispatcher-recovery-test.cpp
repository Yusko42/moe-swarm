#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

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

TEST(DispatcherRecoveryTest, DrainActiveWaitsForAnswerAndKeepsQueue) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto first = harness.dispatcher.submit(make_request(uuid_for(1)));
    const auto second = harness.dispatcher.submit(make_request(uuid_for(2)));
    ASSERT_EQ(first.status, SubmitStatus::Accepted);
    ASSERT_EQ(second.status, SubmitStatus::Accepted);
    harness.engine.started(0, 10, 7);

    bool drained = false;
    harness.dispatcher.begin_rebuild({
        .policy = RebuildPolicy::DrainActive,
        .on_drained = [&drained] { drained = true; },
    });

    EXPECT_EQ(harness.dispatcher.snapshot().model.availability, ModelAvailability::Draining);
    EXPECT_FALSE(drained);
    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 1U);

    harness.engine.done(0, GenerationDone{
                               .reason = types::DoneReason::Eos,
                               .output_tokens = 1,
                               .context_tokens = 11,
                               .predicted_tok_s = 4.0,
                               .timings = std::nullopt,
                               .generation_epoch = 0,
                           });

    EXPECT_TRUE(drained);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 1U);

    harness.dispatcher.on_rebuild_ready(8, 6.0);

    EXPECT_EQ(harness.dispatcher.snapshot().model.availability, ModelAvailability::Ready);
    EXPECT_EQ(harness.dispatcher.snapshot().model.deployment_id, 8U);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 1U);
    EXPECT_EQ(harness.engine.starts.size(), 2U);
}

TEST(DispatcherRecoveryTest, RestartActiveRetriesWithOriginalPayload) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1), std::nullopt, "original"));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Ok);
    harness.engine.started(0, 10, 7);
    harness.engine.token(0, "first");

    bool drained = false;
    harness.dispatcher.begin_rebuild({
        .policy = RebuildPolicy::RestartActive,
        .on_drained = [&drained] { drained = true; },
    });

    EXPECT_TRUE(drained);
    EXPECT_EQ(harness.dispatcher.snapshot().model.availability, ModelAvailability::RebuildPending);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 1U);

    harness.dispatcher.on_rebuild_ready(8, 0.0);

    ASSERT_EQ(harness.engine.starts.size(), 2U);
    EXPECT_EQ(harness.engine.starts[1].request.attempt, 2);
    EXPECT_EQ(harness.engine.starts[1].request.deployment_id, 8U);
    EXPECT_EQ(harness.engine.starts[1].payload.at("messages")[0].at("content"), "original");

    harness.engine.started(1, 10, 8);
    harness.engine.token(1, "second");
    harness.engine.done(1, GenerationDone{
                               .reason = types::DoneReason::Eos,
                               .output_tokens = 1,
                               .context_tokens = 11,
                               .predicted_tok_s = 4.0,
                               .timings = std::nullopt,
                               .generation_epoch = 0,
                           });

    const auto names = [&sink] {
        std::vector<std::string> result;
        for (const auto& event : sink->events) {
            result.push_back(event.event);
        }
        return result;
    }();
    ASSERT_EQ(names.size(), 8U);
    EXPECT_EQ(names[0], event_names::kAccepted);
    EXPECT_EQ(names[1], event_names::kStarted);
    EXPECT_EQ(names[2], event_names::kToken);
    EXPECT_EQ(names[3], event_names::kNotice);
    EXPECT_EQ(names[4], event_names::kReset);
    EXPECT_EQ(names[5], event_names::kStarted);
    EXPECT_EQ(names[6], event_names::kToken);
    EXPECT_EQ(names[7], event_names::kDone);

    const auto done = nlohmann::json::parse(sink->events[7].data);
    EXPECT_DOUBLE_EQ(done.at("predicted_tok_s").get<double>(), 0.0);

    const auto started = nlohmann::json::parse(sink->events[5].data);
    EXPECT_EQ(started.at("attempt"), 2);
    EXPECT_EQ(started.at("deployment_id"), 8U);

    const auto reset = nlohmann::json::parse(sink->events[4].data);
    EXPECT_EQ(reset.at("attempt"), 2);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
}

TEST(DispatcherRecoveryTest, StalePublicEngineDoneAfterResetIsIgnored) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);
    harness.engine.started(0, 10, 7);
    harness.dispatcher.begin_rebuild({
        .policy = RebuildPolicy::RestartActive,
        .on_drained = {},
    });
    harness.dispatcher.on_rebuild_ready(8, 6.0);
    ASSERT_EQ(harness.engine.starts.size(), 2U);

    harness.dispatcher.on_engine_done(submitted.request_id, GenerationDone{
                                                                .reason = types::DoneReason::Eos,
                                                                .output_tokens = 1,
                                                                .context_tokens = 11,
                                                                .predicted_tok_s = 4.0,
                                                                .timings = std::nullopt,
                                                                .generation_epoch = 1,
                                                            });

    EXPECT_EQ(harness.dispatcher.snapshot().active, 1U);
    EXPECT_EQ(harness.engine.starts.size(), 2U);
}

TEST(DispatcherRecoveryTest, ReadyStatusDoesNotReviveDisbandedModel) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());
    harness.dispatcher.stop_all(StopRequest{
        .code = types::ErrorCode::Disbanded,
        .message = "disbanded",
    });

    harness.dispatcher.set_model_status(ready_status(8));

    EXPECT_EQ(harness.dispatcher.submit(make_request(uuid_for(1))).status, SubmitStatus::Disbanded);
}

TEST(DispatcherRecoveryTest, LateRebuildReadyAfterDisbandIsIgnored) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    harness.dispatcher.stop_all(StopRequest{
        .code = types::ErrorCode::Disbanded,
        .message = "disbanded",
    });
    harness.dispatcher.on_rebuild_ready(8, 6.0);

    EXPECT_EQ(harness.dispatcher.submit(make_request(uuid_for(1))).status, SubmitStatus::Disbanded);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
}

TEST(DispatcherRecoveryTest, SecondLossFailsWithoutThirdAttempt) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto first = harness.dispatcher.submit(make_request(uuid_for(1)));
    const auto second = harness.dispatcher.submit(make_request(uuid_for(2)));
    ASSERT_EQ(first.status, SubmitStatus::Accepted);
    ASSERT_EQ(second.status, SubmitStatus::Accepted);

    auto second_sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(second.request_id, second_sink, 1), AttachStatus::Ok);
    harness.engine.started(0, 10, 7);

    harness.dispatcher.begin_rebuild({
        .policy = RebuildPolicy::RestartActive,
        .on_drained = {},
    });
    harness.dispatcher.on_rebuild_ready(8, 6.0);
    harness.engine.started(1, 10, 8);

    harness.dispatcher.begin_rebuild({
        .policy = RebuildPolicy::RestartActive,
        .on_drained = {},
    });

    EXPECT_EQ(harness.engine.starts.size(), 2U);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 0U);
    ASSERT_EQ(harness.engine.starts.size(), 2U);
    EXPECT_TRUE(harness.engine.starts[1].state->cancelled);

    ASSERT_FALSE(second_sink->events.empty());
    EXPECT_EQ(second_sink->events.back().event, event_names::kError);
    const auto error = nlohmann::json::parse(second_sink->events.back().data);
    EXPECT_EQ(error.at("code"), "recovery_failed");
}

TEST(DispatcherRecoveryTest, RepeatedDrainCallbacksAreCoalesced) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);
    harness.engine.started(0, 10, 7);

    int first = 0;
    int second = 0;
    harness.dispatcher.begin_rebuild({
        .policy = RebuildPolicy::DrainActive,
        .on_drained = [&first] { ++first; },
    });
    harness.dispatcher.begin_rebuild({
        .policy = RebuildPolicy::DrainActive,
        .on_drained = [&second] { ++second; },
    });

    harness.engine.done(0, GenerationDone{
                               .reason = types::DoneReason::Eos,
                               .output_tokens = 1,
                               .context_tokens = 11,
                               .predicted_tok_s = 4.0,
                               .timings = std::nullopt,
                               .generation_epoch = 0,
                           });

    EXPECT_EQ(first, 1);
    EXPECT_EQ(second, 1);
}

TEST(DispatcherRecoveryTest, StopAllRejectsQueueAndActiveRequest) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto first = harness.dispatcher.submit(make_request(uuid_for(1)));
    const auto second = harness.dispatcher.submit(make_request(uuid_for(2)));
    ASSERT_EQ(first.status, SubmitStatus::Accepted);
    ASSERT_EQ(second.status, SubmitStatus::Accepted);

    auto first_sink = std::make_shared<RecordingSink>();
    auto second_sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(first.request_id, first_sink, 1), AttachStatus::Ok);
    ASSERT_EQ(harness.dispatcher.attach(second.request_id, second_sink, 2), AttachStatus::Ok);
    harness.engine.started(0, 10, 7);

    harness.dispatcher.stop_all(StopRequest{
        .code = types::ErrorCode::Disbanded,
        .message = "disbanded",
    });

    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 0U);
    ASSERT_FALSE(first_sink->events.empty());
    ASSERT_FALSE(second_sink->events.empty());
    EXPECT_EQ(nlohmann::json::parse(first_sink->events.back().data).at("code"), "disbanded");
    EXPECT_EQ(nlohmann::json::parse(second_sink->events.back().data).at("code"), "disbanded");
    EXPECT_EQ(harness.dispatcher.submit(make_request(uuid_for(3))).status, SubmitStatus::Disbanded);
}

TEST(DispatcherRecoveryTest, InsufficientMemoryStopsModel) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    harness.dispatcher.stop_all(StopRequest{
        .code = types::ErrorCode::InsufficientMemory,
        .message = "out of memory",
    });

    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
    EXPECT_EQ(harness.dispatcher.submit(make_request(uuid_for(2))).status, SubmitStatus::ModelNotStarted);
}

TEST(DispatcherRecoveryTest, RebuildFailureStopsRecoveringRequestAndQueue) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto first = harness.dispatcher.submit(make_request(uuid_for(1)));
    const auto second = harness.dispatcher.submit(make_request(uuid_for(2)));
    ASSERT_EQ(first.status, SubmitStatus::Accepted);
    ASSERT_EQ(second.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(first.request_id, sink, 1), AttachStatus::Ok);
    harness.engine.started(0, 10, 7);
    harness.dispatcher.begin_rebuild({
        .policy = RebuildPolicy::RestartActive,
        .on_drained = {},
    });

    harness.dispatcher.on_rebuild_failed(types::ErrorCode::InsufficientMemory, "oom");

    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 0U);
    ASSERT_FALSE(sink->events.empty());
    EXPECT_EQ(sink->events.back().event, event_names::kError);
    EXPECT_EQ(nlohmann::json::parse(sink->events.back().data).at("code"), "insufficient_memory");
    EXPECT_EQ(harness.dispatcher.submit(make_request(uuid_for(3))).status, SubmitStatus::ModelNotStarted);
}

TEST(DispatcherRecoveryTest, CancelRecoveringRequestReturnsRecovering) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);
    harness.engine.started(0, 10, 7);

    harness.dispatcher.begin_rebuild({
        .policy = RebuildPolicy::RestartActive,
        .on_drained = {},
    });

    EXPECT_EQ(harness.dispatcher.cancel(submitted.request_id), CancelStatus::Recovering);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
}

}  // namespace
}  // namespace swarm::initiator::dispatcher::test
