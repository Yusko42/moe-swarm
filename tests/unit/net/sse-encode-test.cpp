#include <gtest/gtest.h>

#include <stdexcept>
#include <string>

#include "net/sse.hpp"

namespace {

using swarm::net::encode;
using swarm::net::encode_comment;
using swarm::net::encode_event;
using swarm::net::make_error_code;
using swarm::net::NetErrc;
using swarm::net::SseEvent;
using swarm::net::SseLimits;

TEST(SseEncode, EncodesFullEvent) {
    SseEvent event;
    event.id = "1";
    event.event = "token";
    event.data = R"({"text":"hi"})";
    EXPECT_EQ(encode(event), "id: 1\nevent: token\ndata: {\"text\":\"hi\"}\n\n");
}

TEST(SseEncode, OmitsEmptyIdAndEvent) {
    SseEvent event;
    event.data = "hello";
    EXPECT_EQ(encode(event), "data: hello\n\n");
}

TEST(SseEncode, SplitsMultilineData) {
    SseEvent event;
    event.data = "a\nb";
    EXPECT_EQ(encode(event), "data: a\ndata: b\n\n");
}

TEST(SseEncode, NormalizesCarriageReturns) {
    SseEvent event;
    event.data = "a\r\nb\rc";
    EXPECT_EQ(encode(event), "data: a\ndata: b\ndata: c\n\n");
}

TEST(SseEncode, EncodesEmptyDataLine) {
    SseEvent event;
    EXPECT_EQ(encode(event), "data:\n\n");
}

TEST(SseEncode, EncodesRetryBeforeData) {
    SseEvent event;
    event.retry_ms = 3000;
    event.data = "x";
    EXPECT_EQ(encode(event), "retry: 3000\ndata: x\n\n");
}

TEST(SseEncode, RejectsControlCharactersInFields) {
    SseEvent event;
    event.data = "ok";
    event.id = "bad\nid";
    EXPECT_THROW((void)encode(event), std::invalid_argument);

    event.id.clear();
    event.event = "bad\rid";
    EXPECT_THROW((void)encode(event), std::invalid_argument);

    event.event.clear();
    event.id = std::string{"bad\0id", 6};
    EXPECT_THROW((void)encode(event), std::invalid_argument);
}

TEST(SseEncode, EnforcesLimits) {
    SseEvent event;
    event.data = "hello";
    std::string out;
    SseLimits limits;
    limits.max_line_bytes = 5;
    EXPECT_EQ(encode_event(event, out, limits), make_error_code(NetErrc::sse_too_large));
    EXPECT_TRUE(out.empty());

    limits = {};
    limits.max_event_bytes = 5;
    EXPECT_EQ(encode_event(event, out, limits), make_error_code(NetErrc::sse_too_large));
}

TEST(SseEncode, EncodesComments) {
    EXPECT_EQ(encode_comment("ping"), ": ping\n\n");
    EXPECT_EQ(encode_comment("a\nb"), ": a\n: b\n\n");
    EXPECT_EQ(encode_comment(""), ": \n\n");
}

TEST(SseEncode, RoundTripsThroughParser) {
    SseEvent event;
    event.id = "42";
    event.event = "token";
    event.data = "line1\nline2";
    event.retry_ms = 3000;

    swarm::net::SseParser parser;
    ASSERT_FALSE(parser.feed(encode(event)));
    SseEvent parsed;
    std::error_code ec;
    ASSERT_TRUE(parser.next(parsed, ec));
    EXPECT_FALSE(ec);
    EXPECT_EQ(parsed.id, event.id);
    EXPECT_EQ(parsed.event, event.event);
    EXPECT_EQ(parsed.data, event.data);
    EXPECT_EQ(parsed.retry_ms, event.retry_ms);
}

}  // namespace
