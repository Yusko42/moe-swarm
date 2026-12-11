#include <gtest/gtest.h>

#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

#include "dispatcher/chat_event.hpp"

namespace swarm::initiator::dispatcher {
namespace {

[[nodiscard]] nlohmann::json payload(const ChatEvent& event) { return nlohmann::json::parse(event.data); }

TEST(ChatEventTest, AcceptedContainsRequestAndAttempt) {
    const auto event = accepted_event(1, "8a7f7f54-1a2b-4c3d-9e0f-123456789abc", 1);

    EXPECT_EQ(event.id, 1U);
    EXPECT_EQ(event.event, event_names::kAccepted);

    const auto data = payload(event);
    EXPECT_EQ(data.at("request_id"), "8a7f7f54-1a2b-4c3d-9e0f-123456789abc");
    EXPECT_EQ(data.at("attempt"), 1);
}

TEST(ChatEventTest, QueuedContainsPositionAndReason) {
    const auto event = queued_event(2, 3, types::QueueReason::Rebuild);

    EXPECT_EQ(event.event, event_names::kQueued);

    const auto data = payload(event);
    EXPECT_EQ(data.at("position"), 3U);
    EXPECT_EQ(data.at("reason"), "rebuild");
}

TEST(ChatEventTest, StartedContainsInputAttemptAndDeployment) {
    const auto event = started_event(3, 123, 2, 42);

    EXPECT_EQ(event.event, event_names::kStarted);

    const auto data = payload(event);
    EXPECT_EQ(data.at("input_tokens"), 123U);
    EXPECT_EQ(data.at("attempt"), 2);
    EXPECT_EQ(data.at("deployment_id"), 42U);
}

TEST(ChatEventTest, TokenEscapesUserText) {
    constexpr std::string_view kText = "кавычка \" и перевод\nстроки";
    const auto event = token_event(4, kText);

    EXPECT_EQ(event.event, event_names::kToken);

    const auto data = payload(event);
    EXPECT_EQ(data.at("text"), std::string{kText});
}

TEST(ChatEventTest, NoticeOmitsOptionalFieldsWhenUnset) {
    const auto event = notice_event(
        5, NoticeData{.code = types::NoticeCode::NodeLost, .progress_pct = std::nullopt, .eta_ms = std::nullopt});

    EXPECT_EQ(event.event, event_names::kNotice);

    const auto data = payload(event);
    EXPECT_EQ(data.at("code"), "node_lost");
    EXPECT_FALSE(data.contains("progress_pct"));
    EXPECT_FALSE(data.contains("eta_ms"));
}

TEST(ChatEventTest, NoticeIncludesProgressAndEta) {
    const auto event = notice_event(6, NoticeData{
                                           .code = types::NoticeCode::WeightsTransfer,
                                           .progress_pct = 42,
                                           .eta_ms = 1500,
                                       });

    const auto data = payload(event);
    EXPECT_EQ(data.at("code"), "weights_transfer");
    EXPECT_EQ(data.at("progress_pct"), 42);
    EXPECT_EQ(data.at("eta_ms"), 1500);
}

TEST(ChatEventTest, ResetAlwaysUsesSecondAttempt) {
    const auto event = reset_event(7, 9);

    EXPECT_EQ(event.event, event_names::kReset);

    const auto data = payload(event);
    EXPECT_EQ(data.at("attempt"), 2);
    EXPECT_EQ(data.at("deployment_id"), 9U);
}

TEST(ChatEventTest, DoneContainsCountersAndPrediction) {
    const auto event = done_event(8, DoneData{
                                         .reason = types::DoneReason::ContextLimit,
                                         .output_tokens = 12,
                                         .context_tokens = 8192,
                                         .predicted_tok_s = 7.5,
                                         .timings = nlohmann::json{{"prompt_ms", 10}},
                                     });

    EXPECT_EQ(event.event, event_names::kDone);

    const auto data = payload(event);
    EXPECT_EQ(data.at("reason"), "context_limit");
    EXPECT_EQ(data.at("output_tokens"), 12U);
    EXPECT_EQ(data.at("context_tokens"), 8192U);
    EXPECT_DOUBLE_EQ(data.at("predicted_tok_s").get<double>(), 7.5);
    EXPECT_EQ(data.at("timings").at("prompt_ms"), 10);
}

TEST(ChatEventTest, DoneOmitsTimingsWhenUnset) {
    const auto event = done_event(9, DoneData{});

    const auto data = payload(event);
    EXPECT_EQ(data.at("reason"), "eos");
    EXPECT_FALSE(data.contains("timings"));
}

TEST(ChatEventTest, ErrorCarriesOptionalContextFields) {
    const auto event = error_event(10, ErrorData{
                                           .code = types::ErrorCode::TooLong,
                                           .message = "too long",
                                           .input_tokens = 8193,
                                           .limit = types::kContextLimit,
                                       });

    EXPECT_EQ(event.event, event_names::kError);

    const auto data = payload(event);
    EXPECT_EQ(data.at("code"), "too_long");
    EXPECT_EQ(data.at("message"), "too long");
    EXPECT_EQ(data.at("input_tokens"), 8193U);
    EXPECT_EQ(data.at("limit"), 8192U);
}

TEST(ChatEventTest, ErrorOmitsOptionalContextFields) {
    const auto event = error_event(11, ErrorData{
                                           .code = types::ErrorCode::Cancelled,
                                           .message = "cancelled",
                                           .input_tokens = std::nullopt,
                                           .limit = std::nullopt,
                                       });

    const auto data = payload(event);
    EXPECT_EQ(data.at("code"), "cancelled");
    EXPECT_FALSE(data.contains("input_tokens"));
    EXPECT_FALSE(data.contains("limit"));
}

}  // namespace
}  // namespace swarm::initiator::dispatcher
