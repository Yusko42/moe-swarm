#include <gtest/gtest.h>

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

TEST(DispatcherQueueTest, StartsFirstAndQueuesSixteen) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto first = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(first.status, SubmitStatus::Accepted);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 1U);
    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 0U);
    ASSERT_EQ(harness.engine.starts.size(), 1U);

    for (std::uint32_t index = 2; index <= 17; ++index) {
        const auto result = harness.dispatcher.submit(make_request(uuid_for(index)));
        ASSERT_EQ(result.status, SubmitStatus::Accepted);
        ASSERT_TRUE(result.queue_position.has_value());
    }

    EXPECT_EQ(harness.dispatcher.snapshot().active, 1U);
    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 16U);

    const auto full = harness.dispatcher.submit(make_request(uuid_for(18)));
    EXPECT_EQ(full.status, SubmitStatus::QueueFull);
    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 16U);
}

TEST(DispatcherQueueTest, StartsNextAfterDone) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto first = harness.dispatcher.submit(make_request(uuid_for(1)));
    const auto second = harness.dispatcher.submit(make_request(uuid_for(2)));
    ASSERT_EQ(first.status, SubmitStatus::Accepted);
    ASSERT_EQ(second.status, SubmitStatus::Accepted);
    ASSERT_EQ(harness.engine.starts.size(), 1U);

    harness.engine.started(0, 10, 7);
    harness.engine.done(0, GenerationDone{
                               .reason = types::DoneReason::Eos,
                               .output_tokens = 5,
                               .context_tokens = 15,
                               .predicted_tok_s = 4.5,
                               .timings = std::nullopt,
                               .generation_epoch = 0,
                           });

    const auto snapshot = harness.dispatcher.snapshot();
    EXPECT_EQ(snapshot.active, 1U);
    EXPECT_EQ(snapshot.waiting, 0U);
    EXPECT_EQ(harness.engine.starts.size(), 2U);
    ASSERT_TRUE(snapshot.last_answer_tok_s.has_value());
    EXPECT_DOUBLE_EQ(snapshot.last_answer_tok_s.value_or(0.0), 4.5);
}

TEST(DispatcherQueueTest, EmitsPositionsAndReasons) {
    Harness harness;
    harness.dispatcher.set_model_status(ModelStatus{.availability = ModelAvailability::Placing});

    const auto first = harness.dispatcher.submit(make_request(uuid_for(1)));
    const auto second = harness.dispatcher.submit(make_request(uuid_for(2)));
    ASSERT_EQ(first.status, SubmitStatus::Accepted);
    ASSERT_EQ(second.status, SubmitStatus::Accepted);

    auto first_sink = std::make_shared<RecordingSink>();
    auto second_sink = std::make_shared<RecordingSink>();
    EXPECT_EQ(harness.dispatcher.attach(first.request_id, first_sink, 1), AttachStatus::Ok);
    EXPECT_EQ(harness.dispatcher.attach(second.request_id, second_sink, 2), AttachStatus::Ok);

    ASSERT_GE(first_sink->events.size(), 2U);
    EXPECT_EQ(first_sink->events[0].event, event_names::kAccepted);
    auto first_queued = nlohmann::json::parse(first_sink->events[1].data);
    EXPECT_EQ(first_queued.at("position"), 1U);
    EXPECT_EQ(first_queued.at("reason"), "placing");

    ASSERT_GE(second_sink->events.size(), 2U);
    auto second_queued = nlohmann::json::parse(second_sink->events[1].data);
    EXPECT_EQ(second_queued.at("position"), 2U);
    EXPECT_EQ(second_queued.at("reason"), "placing");

    harness.dispatcher.set_model_status(ready_status());

    ASSERT_FALSE(second_sink->events.empty());
    const auto updated = nlohmann::json::parse(second_sink->events.back().data);
    EXPECT_EQ(second_sink->events.back().event, event_names::kQueued);
    EXPECT_EQ(updated.at("position"), 1U);
    EXPECT_EQ(updated.at("reason"), "busy");
}

TEST(DispatcherQueueTest, PageBusyAndRelease) {
    Harness harness;
    harness.dispatcher.set_model_status(ModelStatus{.availability = ModelAvailability::Placing});

    const auto first = harness.dispatcher.submit(make_request(uuid_for(1), "page-1"));
    ASSERT_EQ(first.status, SubmitStatus::Accepted);

    const auto busy = harness.dispatcher.submit(make_request(uuid_for(2), "page-1"));
    EXPECT_EQ(busy.status, SubmitStatus::PageBusy);

    const auto other = harness.dispatcher.submit(make_request(uuid_for(3), "page-2"));
    EXPECT_EQ(other.status, SubmitStatus::Accepted);

    EXPECT_EQ(harness.dispatcher.cancel(first.request_id), CancelStatus::CancelledWaiting);

    const auto reused = harness.dispatcher.submit(make_request(uuid_for(4), "page-1"));
    EXPECT_EQ(reused.status, SubmitStatus::Accepted);
}

TEST(DispatcherQueueTest, RejectsWhenModelIsNotStartedOrDisbanding) {
    Harness harness;

    const auto not_started = harness.dispatcher.submit(make_request(uuid_for(1)));
    EXPECT_EQ(not_started.status, SubmitStatus::ModelNotStarted);

    harness.dispatcher.set_model_status(ModelStatus{.availability = ModelAvailability::Disbanding});
    const auto disbanded = harness.dispatcher.submit(make_request(uuid_for(2)));
    EXPECT_EQ(disbanded.status, SubmitStatus::Disbanded);
}

TEST(DispatcherQueueTest, SnapshotReportsModelAndActiveDeployment) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status(42));

    const auto first = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(first.status, SubmitStatus::Accepted);

    const auto snapshot = harness.dispatcher.snapshot();
    EXPECT_EQ(snapshot.model.availability, ModelAvailability::Ready);
    EXPECT_EQ(snapshot.model.deployment_id, 42U);
    ASSERT_TRUE(snapshot.active_deployment_id.has_value());
    EXPECT_EQ(snapshot.active_deployment_id.value_or(0), 42U);
}

}  // namespace
}  // namespace swarm::initiator::dispatcher::test
