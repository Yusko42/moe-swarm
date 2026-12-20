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

TEST(DispatcherGenerationTest, StreamsStartedTokensAndDone) {
    Harness harness;
    auto model = ready_status();
    model.predicted_tok_s = 137.56;
    harness.dispatcher.set_model_status(model);

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Ok);
    ASSERT_EQ(harness.engine.starts.size(), 1U);
    ASSERT_EQ(sink->events.size(), 1U);
    EXPECT_EQ(sink->events[0].event, event_names::kAccepted);

    harness.engine.started(0, 12, 7);
    harness.engine.token(0, "Hel");
    harness.engine.token(0, "lo");
    harness.engine.done(0, GenerationDone{
                               .reason = types::DoneReason::Eos,
                               .output_tokens = 2,
                               .context_tokens = 14,
                               .predicted_tok_s = 7.19,
                               .timings = nlohmann::json{{"predicted_per_second", 7.19}},
                               .generation_epoch = 0,
                           });

    ASSERT_EQ(sink->events.size(), 5U);
    EXPECT_EQ(sink->events[1].event, event_names::kStarted);
    EXPECT_EQ(sink->events[2].event, event_names::kToken);
    EXPECT_EQ(sink->events[3].event, event_names::kToken);
    EXPECT_EQ(sink->events[4].event, event_names::kDone);
    EXPECT_TRUE(sink->closed);

    const auto done = nlohmann::json::parse(sink->events[4].data);
    EXPECT_EQ(done.at("reason"), "eos");
    EXPECT_FALSE(done.contains("max_new_tokens_reached"));
    EXPECT_EQ(done.at("output_tokens"), 2U);
    EXPECT_EQ(done.at("context_tokens"), 14U);
    EXPECT_DOUBLE_EQ(done.at("predicted_tok_s").get<double>(), 137.56);
    EXPECT_DOUBLE_EQ(done.at("timings").at("predicted_per_second").get<double>(), 7.19);

    const auto snapshot = harness.dispatcher.snapshot();
    EXPECT_EQ(snapshot.active, 0U);
    EXPECT_EQ(snapshot.waiting, 0U);
    ASSERT_TRUE(snapshot.last_answer_tok_s.has_value());
    EXPECT_DOUBLE_EQ(snapshot.last_answer_tok_s.value_or(0.0), 7.19);
    ASSERT_EQ(harness.engine.starts.size(), 1U);
    EXPECT_TRUE(harness.engine.starts[0].payload_weak.expired());
}

TEST(DispatcherGenerationTest, AnswerLimitPreservesDoneReasonAndAddsFlag) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());
    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Ok);
    harness.engine.started(0, 54, 7);
    harness.engine.done(0, GenerationDone{
                               .reason = types::DoneReason::Eos,
                               .output_tokens = 8,
                               .context_tokens = 62,
                               .timings = std::nullopt,
                               .max_new_tokens_reached = true,
                           });

    ASSERT_FALSE(sink->events.empty());
    ASSERT_EQ(sink->events.back().event, event_names::kDone);
    const auto done = nlohmann::json::parse(sink->events.back().data);
    EXPECT_EQ(done.at("reason"), "eos");
    EXPECT_EQ(done.at("max_new_tokens_reached"), true);
    EXPECT_EQ(done.at("context_tokens"), 62U);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
}

TEST(DispatcherGenerationTest, LateCompletionSkipsForecastFromNewDeployment) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status(7));
    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Ok);
    harness.engine.started(0, 4, 7);

    harness.dispatcher.set_model_status(ready_status(8));
    harness.engine.done(0, GenerationDone{.predicted_tok_s = 7.19, .timings = std::nullopt});

    ASSERT_FALSE(sink->events.empty());
    ASSERT_EQ(sink->events.back().event, event_names::kDone);
    const auto done = nlohmann::json::parse(sink->events.back().data);
    EXPECT_DOUBLE_EQ(done.at("predicted_tok_s").get<double>(), 0.0);
}

TEST(DispatcherGenerationTest, PublicTokenWithCurrentEpochIsDelivered) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Ok);
    harness.engine.started(0, 4, 7);

    harness.dispatcher.on_engine_token(submitted.request_id, "public", 1);

    ASSERT_FALSE(sink->events.empty());
    EXPECT_EQ(sink->events.back().event, event_names::kToken);
    EXPECT_EQ(nlohmann::json::parse(sink->events.back().data).at("text"), "public");
}

TEST(DispatcherGenerationTest, StartedWithoutDeploymentIdUsesModelDeployment) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Ok);
    harness.engine.started(0, 4, 0);

    ASSERT_EQ(sink->events.size(), 2U);
    EXPECT_EQ(sink->events[1].event, event_names::kStarted);
    EXPECT_EQ(nlohmann::json::parse(sink->events[1].data).at("deployment_id"), 7U);

    const auto snapshot = harness.dispatcher.snapshot();
    EXPECT_EQ(snapshot.active, 1U);
    ASSERT_TRUE(snapshot.active_deployment_id.has_value());
    EXPECT_EQ(snapshot.active_deployment_id.value_or(0), 7U);
}

TEST(DispatcherGenerationTest, WrongDeploymentInStartedFailsRequest) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Ok);
    harness.engine.started(0, 4, 99);

    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
    ASSERT_FALSE(sink->events.empty());
    EXPECT_EQ(sink->events.back().event, event_names::kError);
    EXPECT_EQ(nlohmann::json::parse(sink->events.back().data).at("code"), "placement_mismatch");
}

TEST(DispatcherGenerationTest, TooLongFailsBeforeStartedAndFreesSlot) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto first = harness.dispatcher.submit(make_request(uuid_for(1)));
    const auto second = harness.dispatcher.submit(make_request(uuid_for(2)));
    ASSERT_EQ(first.status, SubmitStatus::Accepted);
    ASSERT_EQ(second.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(first.request_id, sink, 1), AttachStatus::Ok);

    harness.engine.error(0, GenerationFailure{
                                .code = types::ErrorCode::TooLong,
                                .message = "too long",
                                .input_tokens = 8193,
                                .limit = types::kContextLimit,
                            });

    ASSERT_EQ(sink->events.size(), 2U);
    EXPECT_EQ(sink->events[1].event, event_names::kError);
    const auto error = nlohmann::json::parse(sink->events[1].data);
    EXPECT_EQ(error.at("code"), "too_long");
    EXPECT_EQ(error.at("input_tokens"), 8193U);
    EXPECT_EQ(error.at("limit"), 8192U);
    EXPECT_TRUE(sink->closed);

    const auto snapshot = harness.dispatcher.snapshot();
    EXPECT_EQ(snapshot.active, 1U);
    EXPECT_EQ(snapshot.waiting, 0U);
    EXPECT_EQ(harness.engine.starts.size(), 2U);
}

TEST(DispatcherGenerationTest, EngineErrorFreesSlot) {
    Harness harness;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Ok);

    harness.engine.error(0, GenerationFailure{
                                .code = types::ErrorCode::EngineCrashed,
                                .message = "crash",
                                .input_tokens = std::nullopt,
                                .limit = std::nullopt,
                                .generation_epoch = 0,
                            });

    ASSERT_EQ(sink->events.size(), 2U);
    EXPECT_EQ(sink->events[1].event, event_names::kError);
    EXPECT_TRUE(sink->closed);
    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
}

TEST(DispatcherGenerationTest, NullHandleFailsAcceptedRequest) {
    Harness harness;
    harness.engine.fail_start = true;
    harness.dispatcher.set_model_status(ready_status());

    const auto submitted = harness.dispatcher.submit(make_request(uuid_for(1)));
    ASSERT_EQ(submitted.status, SubmitStatus::Accepted);

    auto sink = std::make_shared<RecordingSink>();
    ASSERT_EQ(harness.dispatcher.attach(submitted.request_id, sink, 1), AttachStatus::Ok);

    ASSERT_EQ(sink->events.size(), 2U);
    EXPECT_EQ(sink->events[1].event, event_names::kError);
    const auto error = nlohmann::json::parse(sink->events[1].data);
    EXPECT_EQ(error.at("code"), "engine_crashed");
    EXPECT_EQ(harness.dispatcher.snapshot().active, 0U);
}

}  // namespace
}  // namespace swarm::initiator::dispatcher::test
