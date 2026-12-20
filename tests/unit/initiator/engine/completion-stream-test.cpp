#include <gtest/gtest.h>

#include <string>
#include <variant>

#include "engine/completion_stream.hpp"

namespace swarm::initiator::engine {
namespace {

// The emulator sends SSE frames terminated by a blank line.
std::string sse(const std::string& payload) { return "data: " + payload + "\n\n"; }

TEST(CompletionStream, NormalStreamEmitsTokensThenDone) {
    CompletionStream stream;
    EXPECT_TRUE(stream.feed(sse(R"({"content":"hello","stop":false})")).has_value());
    EXPECT_TRUE(stream.feed(sse(R"({"content":" world","stop":false})")).has_value());
    EXPECT_TRUE(stream
                    .feed(sse(R"({"content":"","stop":true,"stop_type":"eos",)"
                              R"("tokens_evaluated":10,"tokens_predicted":2,)"
                              R"("timings":{"prompt_n":10,"predicted_n":2,)"
                              R"("predicted_per_second":20.5}})"))
                    .has_value());

    // Token 1
    {
        auto r = stream.next();
        auto* tok = std::get_if<TokenText>(&r);
        ASSERT_NE(tok, nullptr);
        EXPECT_EQ(tok->text, "hello");
    }
    // Token 2
    {
        auto r = stream.next();
        auto* tok = std::get_if<TokenText>(&r);
        ASSERT_NE(tok, nullptr);
        EXPECT_EQ(tok->text, " world");
    }
    // Done
    {
        auto r = stream.next();
        auto* done = std::get_if<DoneInfo>(&r);
        ASSERT_NE(done, nullptr);
        EXPECT_EQ(done->reason, types::DoneReason::Eos);
        EXPECT_EQ(done->output_tokens, 2U);
        EXPECT_EQ(done->context_tokens, 12U);
        EXPECT_DOUBLE_EQ(done->predicted_tok_s, 20.5);
    }
    // No more events
    {
        auto r = stream.next();
        EXPECT_NE(std::get_if<NoEvent>(&r), nullptr);
    }
    EXPECT_TRUE(stream.done());
    EXPECT_TRUE(stream.finish().has_value());
}

TEST(CompletionStream, LimitReason) {
    CompletionStream stream;
    ASSERT_TRUE(stream
                    .feed(sse(R"({"content":"","stop":true,"stop_type":"limit",)"
                              R"("tokens_evaluated":8190,"tokens_predicted":2,)"
                              R"("timings":{"predicted_per_second":5.0}})"))
                    .has_value());

    auto r = stream.next();
    auto* done = std::get_if<DoneInfo>(&r);
    ASSERT_NE(done, nullptr);
    EXPECT_EQ(done->reason, types::DoneReason::ContextLimit);
    EXPECT_FALSE(done->max_new_tokens_reached);
    EXPECT_EQ(done->output_tokens, 2U);
    EXPECT_EQ(done->context_tokens, 8192U);
    EXPECT_DOUBLE_EQ(done->predicted_tok_s, 5.0);
    EXPECT_TRUE(stream.finish().has_value());
}

TEST(CompletionStream, ShortAnswerLimitLeavesContextAvailable) {
    CompletionStream stream{{.remaining_context = 8138, .max_tokens = 8}};
    ASSERT_TRUE(stream
                    .feed(sse(R"({"stop":true,"stop_type":"limit","truncated":false,)"
                              R"("tokens_evaluated":54,"tokens_predicted":8})"))
                    .has_value());

    const auto result = stream.next();
    const auto* done = std::get_if<DoneInfo>(&result);
    ASSERT_NE(done, nullptr);
    EXPECT_EQ(done->reason, types::DoneReason::Eos);
    EXPECT_TRUE(done->max_new_tokens_reached);
    EXPECT_EQ(done->context_tokens, 62U);
}

TEST(CompletionStream, TruncationTakesPriorityOverAnswerLimit) {
    CompletionStream stream{{.remaining_context = 9, .max_tokens = 8}};
    ASSERT_TRUE(stream
                    .feed(sse(R"({"stop":true,"stop_type":"limit","truncated":true,)"
                              R"("tokens_evaluated":8183,"tokens_predicted":8})"))
                    .has_value());

    const auto result = stream.next();
    const auto* done = std::get_if<DoneInfo>(&result);
    ASSERT_NE(done, nullptr);
    EXPECT_EQ(done->reason, types::DoneReason::ContextLimit);
    EXPECT_FALSE(done->max_new_tokens_reached);
}

TEST(CompletionStream, LastAvailableTokenFillsContextEvenWithCachedPrompt) {
    CompletionStream stream{{.remaining_context = 1, .max_tokens = 1}};
    ASSERT_TRUE(
        stream.feed(sse(R"({"stop":true,"stop_type":"limit","timings":{"prompt_n":4,"predicted_n":1}})")).has_value());

    const auto result = stream.next();
    const auto* done = std::get_if<DoneInfo>(&result);
    ASSERT_NE(done, nullptr);
    EXPECT_EQ(done->reason, types::DoneReason::ContextLimit);
    EXPECT_FALSE(done->max_new_tokens_reached);
}

TEST(CompletionStream, NaturalEosAtAnswerLimitIsNotMarkedAsCutOff) {
    CompletionStream stream{{.remaining_context = 8138, .max_tokens = 8}};
    ASSERT_TRUE(
        stream.feed(sse(R"({"stop":true,"stop_type":"eos","tokens_evaluated":54,"tokens_predicted":8})")).has_value());

    const auto result = stream.next();
    const auto* done = std::get_if<DoneInfo>(&result);
    ASSERT_NE(done, nullptr);
    EXPECT_EQ(done->reason, types::DoneReason::Eos);
    EXPECT_FALSE(done->max_new_tokens_reached);
}

TEST(CompletionStream, DoneMarkerAfterStopIsNoOp) {
    CompletionStream stream;
    ASSERT_TRUE(stream.feed(sse(R"({"content":"","stop":true,"stop_type":"eos"})")).has_value());
    ASSERT_TRUE(stream.feed(sse("[DONE]")).has_value());

    auto r = stream.next();
    ASSERT_NE(std::get_if<DoneInfo>(&r), nullptr);

    auto r2 = stream.next();
    EXPECT_NE(std::get_if<NoEvent>(&r2), nullptr);

    EXPECT_TRUE(stream.finish().has_value());
}

TEST(CompletionStream, EofWithoutStopIsMalformed) {
    CompletionStream stream;
    ASSERT_TRUE(stream.feed(sse(R"({"content":"foo","stop":false})")).has_value());

    auto r = stream.next();
    ASSERT_NE(std::get_if<TokenText>(&r), nullptr);

    // No stop=true ever came: EOF -> malformed.
    EXPECT_FALSE(stream.finish().has_value());
    EXPECT_EQ(stream.finish().error(), EngineError::MalformedResponse);
    EXPECT_FALSE(stream.done());
}

TEST(CompletionStream, DoneMarkerAloneIsMalformed) {
    // [DONE] without preceding stop=true: no timing/token info, cannot
    // emit DoneInfo. finish() reports malformed.
    CompletionStream stream;
    ASSERT_TRUE(stream.feed(sse("[DONE]")).has_value());

    auto r = stream.next();
    EXPECT_NE(std::get_if<NoEvent>(&r), nullptr);

    EXPECT_FALSE(stream.finish().has_value());
}

TEST(CompletionStream, MalformedJsonReturnsError) {
    CompletionStream stream;
    ASSERT_TRUE(stream.feed(sse("not json")).has_value());

    auto r = stream.next();
    auto* err = std::get_if<EngineError>(&r);
    ASSERT_NE(err, nullptr);
    EXPECT_EQ(*err, EngineError::MalformedResponse);
    EXPECT_FALSE(stream.finish().has_value());
}

TEST(CompletionStream, ErrorObjectInChunk) {
    CompletionStream stream;
    ASSERT_TRUE(stream.feed(sse(R"({"error":{"message":"boom","n_prompt_tokens":9000,"n_ctx":8192}})")).has_value());

    auto r = stream.next();
    auto* info = std::get_if<ErrorInfo>(&r);
    ASSERT_NE(info, nullptr);
    EXPECT_EQ(info->message, "boom");
    ASSERT_TRUE(info->input_tokens.has_value());
    EXPECT_EQ(*info->input_tokens, 9000U);
    ASSERT_TRUE(info->limit.has_value());
    EXPECT_EQ(*info->limit, 8192U);
    EXPECT_TRUE(stream.finish().has_value());
}

TEST(CompletionStream, ByteByByteFeed) {
    const std::string body = sse(R"({"content":"hi","stop":false})");
    CompletionStream stream;

    bool got_token = false;
    for (const char ch : body) {
        ASSERT_TRUE(stream.feed(std::string_view(&ch, 1)).has_value());
        auto r = stream.next();
        if (auto* tok = std::get_if<TokenText>(&r)) {
            EXPECT_EQ(tok->text, "hi");
            got_token = true;
        }
    }
    EXPECT_TRUE(got_token);
}

TEST(CompletionStream, MultipleEventsInOneFeed) {
    CompletionStream stream;
    std::string body;
    body += sse(R"({"content":"a","stop":false})");
    body += sse(R"({"content":"b","stop":false})");
    body += sse(R"({"content":"","stop":true,"stop_type":"eos"})");
    ASSERT_TRUE(stream.feed(body).has_value());

    auto first = stream.next();
    ASSERT_NE(std::get_if<TokenText>(&first), nullptr);
    auto second = stream.next();
    ASSERT_NE(std::get_if<TokenText>(&second), nullptr);
    auto done = stream.next();
    ASSERT_NE(std::get_if<DoneInfo>(&done), nullptr);
    auto empty = stream.next();
    EXPECT_NE(std::get_if<NoEvent>(&empty), nullptr);
    EXPECT_TRUE(stream.finish().has_value());
}

TEST(CompletionStream, FeedAfterDoneIsNoOp) {
    CompletionStream stream;
    ASSERT_TRUE(stream.feed(sse(R"({"content":"","stop":true,"stop_type":"eos"})")).has_value());
    auto done = stream.next();
    ASSERT_NE(std::get_if<DoneInfo>(&done), nullptr);

    EXPECT_TRUE(stream.feed(sse(R"({"content":"late"})")).has_value());
    auto empty = stream.next();
    EXPECT_NE(std::get_if<NoEvent>(&empty), nullptr);
}

TEST(CompletionStream, FeedAfterMalformedReturnsError) {
    CompletionStream stream;
    ASSERT_TRUE(stream.feed(sse("garbage")).has_value());
    auto first = stream.next();
    ASSERT_NE(std::get_if<EngineError>(&first), nullptr);

    auto r = stream.feed(sse(R"({"content":"ok"})"));
    EXPECT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), EngineError::MalformedResponse);
}

TEST(CompletionStream, EmptyContentTokenIsEmitted) {
    // Dispatcher filters empty tokens — the parser still surfaces them.
    CompletionStream stream;
    ASSERT_TRUE(stream.feed(sse(R"({"content":"","stop":false})")).has_value());

    auto r = stream.next();
    auto* tok = std::get_if<TokenText>(&r);
    ASSERT_NE(tok, nullptr);
    EXPECT_TRUE(tok->text.empty());
}

TEST(CompletionStream, DoneWithoutTimingsDefaultsToZero) {
    CompletionStream stream;
    ASSERT_TRUE(stream.feed(sse(R"({"stop":true,"stop_type":"eos"})")).has_value());

    auto r = stream.next();
    auto* done = std::get_if<DoneInfo>(&r);
    ASSERT_NE(done, nullptr);
    EXPECT_EQ(done->reason, types::DoneReason::Eos);
    EXPECT_EQ(done->output_tokens, 0U);
    EXPECT_EQ(done->context_tokens, 0U);
    EXPECT_DOUBLE_EQ(done->predicted_tok_s, 0.0);
    EXPECT_FALSE(done->timings.has_value());
}

}  // namespace
}  // namespace swarm::initiator::engine