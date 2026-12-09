#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "net/sse.hpp"

namespace {

using swarm::net::make_error_code;
using swarm::net::NetErrc;
using swarm::net::SseEvent;
using swarm::net::SseLimits;
using swarm::net::SseParser;

std::vector<SseEvent> parse_all(std::string_view text, SseLimits limits = {}) {
    SseParser parser{limits};
    std::vector<SseEvent> events;
    if (parser.feed(text)) {
        return events;
    }
    while (true) {
        SseEvent event;
        std::error_code ec;
        if (!parser.next(event, ec)) {
            break;
        }
        events.push_back(std::move(event));
    }
    return events;
}

TEST(SseParse, ParsesSingleEvent) {
    const auto events = parse_all("id: 7\nevent: token\ndata: hello\n\n");
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].id, "7");
    EXPECT_EQ(events[0].event, "token");
    EXPECT_EQ(events[0].data, "hello");
}

TEST(SseParse, DefaultsEventTypeToMessage) {
    const auto events = parse_all("data: hello\n\n");
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].event, "message");
    EXPECT_EQ(events[0].data, "hello");
}

TEST(SseParse, JoinsMultilineData) {
    const auto events = parse_all("data: a\ndata: b\ndata: c\n\n");
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].data, "a\nb\nc");
}

TEST(SseParse, HandlesEmptyDataField) {
    const auto events = parse_all("data:\n\n");
    ASSERT_EQ(events.size(), 1U);
    EXPECT_TRUE(events[0].data.empty());
}

TEST(SseParse, HandlesFieldWithoutColonAndWithoutSpace) {
    const auto events = parse_all("data\n\ndata:value\n\n");
    ASSERT_EQ(events.size(), 2U);
    EXPECT_TRUE(events[0].data.empty());
    EXPECT_EQ(events[1].data, "value");
}

TEST(SseParse, AcceptsCrlfAndBareCr) {
    const auto crlf = parse_all("id: 1\r\ndata: a\r\n\r\n");
    ASSERT_EQ(crlf.size(), 1U);
    EXPECT_EQ(crlf[0].id, "1");
    EXPECT_EQ(crlf[0].data, "a");

    const auto bare = parse_all("id: 2\rdata: b\r\r\n");
    ASSERT_EQ(bare.size(), 1U);
    EXPECT_EQ(bare[0].id, "2");
    EXPECT_EQ(bare[0].data, "b");
}

TEST(SseParse, StripsUtf8Bom) {
    const auto events = parse_all(
        "\xEF\xBB\xBF"
        "data: x\n\n");
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].data, "x");
}

TEST(SseParse, IgnoresCommentsAndUnknownFields) {
    const auto events = parse_all(": ping\nfoo: bar\nretry: 1000\ndata: x\n\n");
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].data, "x");
    EXPECT_EQ(events[0].retry_ms, 1000U);
}

TEST(SseParse, IgnoresEventWithoutData) {
    const auto events = parse_all("event: token\n\n");
    EXPECT_TRUE(events.empty());
}

TEST(SseParse, PersistsLastEventId) {
    const auto events = parse_all("id: 1\ndata: a\n\nid: 2\ndata: b\n\ndata: c\n\n");
    ASSERT_EQ(events.size(), 3U);
    EXPECT_EQ(events[0].id, "1");
    EXPECT_EQ(events[1].id, "2");
    EXPECT_EQ(events[2].id, "2");
}

TEST(SseParse, EmptyIdResetsLastEventId) {
    const auto events = parse_all("id: 1\ndata: a\n\nid:\ndata: b\n\n");
    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(events[0].id, "1");
    EXPECT_TRUE(events[1].id.empty());
}

TEST(SseParse, ParsesRetryAndIgnoresInvalidValues) {
    const auto valid = parse_all("retry: 3000\ndata: x\n\n");
    ASSERT_EQ(valid.size(), 1U);
    EXPECT_EQ(valid[0].retry_ms, 3000U);

    const auto invalid = parse_all("retry: 3x\ndata: x\n\n");
    ASSERT_EQ(invalid.size(), 1U);
    EXPECT_FALSE(invalid[0].retry_ms.has_value());

    const auto overflow = parse_all("retry: 99999999999\ndata: x\n\n");
    ASSERT_EQ(overflow.size(), 1U);
    EXPECT_FALSE(overflow[0].retry_ms.has_value());
}

TEST(SseParse, HandlesMultipleEventsInOneFeed) {
    const auto events = parse_all("data: a\n\ndata: b\n\n");
    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(events[0].data, "a");
    EXPECT_EQ(events[1].data, "b");
}

TEST(SseParse, HandlesArbitraryChunkBoundaries) {
    const std::string text = "\xEF\xBB\xBFid: 9\r\nevent: token\r\ndata: a\r\ndata: b\r\n\r\n";
    SseParser parser;
    std::vector<SseEvent> events;
    for (const char ch : text) {
        ASSERT_FALSE(parser.feed(std::string_view{&ch, 1}));
        while (true) {
            SseEvent event;
            std::error_code ec;
            if (!parser.next(event, ec)) {
                break;
            }
            events.push_back(std::move(event));
        }
    }
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].id, "9");
    EXPECT_EQ(events[0].event, "token");
    EXPECT_EQ(events[0].data, "a\nb");
}

TEST(SseParse, WaitsForSplitCrlf) {
    SseParser parser;
    SseEvent event;
    std::error_code ec;
    ASSERT_FALSE(parser.feed("data: x\r"));
    EXPECT_FALSE(parser.next(event, ec));
    ASSERT_FALSE(parser.feed("\n\n"));
    ASSERT_TRUE(parser.next(event, ec));
    EXPECT_EQ(event.data, "x");
}

TEST(SseParse, RejectsOverlongLine) {
    SseLimits limits;
    limits.max_line_bytes = 8;
    SseParser parser{limits};
    ASSERT_FALSE(parser.feed("data: hello\n\n"));
    SseEvent event;
    std::error_code ec;
    EXPECT_FALSE(parser.next(event, ec));
    EXPECT_EQ(ec, make_error_code(NetErrc::sse_too_large));
}

TEST(SseParse, RejectsOverlongEvent) {
    SseLimits limits;
    limits.max_event_bytes = 5;
    SseParser parser{limits};
    ASSERT_FALSE(parser.feed("data: hello\n\n"));
    SseEvent event;
    std::error_code ec;
    EXPECT_FALSE(parser.next(event, ec));
    EXPECT_EQ(ec, make_error_code(NetErrc::sse_too_large));
}

TEST(SseParse, ResetClearsState) {
    SseParser parser;
    ASSERT_FALSE(parser.feed("id: 1\ndata: a\n\n"));
    SseEvent event;
    std::error_code ec;
    ASSERT_TRUE(parser.next(event, ec));
    parser.reset();
    EXPECT_EQ(parser.buffered_bytes(), 0U);
    ASSERT_FALSE(parser.feed("data: b\n\n"));
    ASSERT_TRUE(parser.next(event, ec));
    EXPECT_TRUE(event.id.empty());
    EXPECT_EQ(event.data, "b");
}

TEST(SseParse, AcceptsDoubleCrTerminator) {
    SseParser parser;
    SseEvent event;
    std::error_code ec;

    ASSERT_FALSE(parser.feed("data: example\r\r"));
    ASSERT_TRUE(parser.next(event, ec));
    EXPECT_FALSE(ec);
    EXPECT_EQ(event.data, "example");
}

TEST(SseParse, HandlesTwoEventsWithBareCr) {
    SseParser parser;
    SseEvent event;
    std::error_code ec;

    ASSERT_FALSE(parser.feed("data: a\r\rdata: b\r\r"));
    ASSERT_TRUE(parser.next(event, ec));
    EXPECT_EQ(event.data, "a");
    ASSERT_TRUE(parser.next(event, ec));
    EXPECT_EQ(event.data, "b");
    EXPECT_FALSE(parser.next(event, ec));
}

TEST(SseParse, KeepsCrlfAcrossMultilineData) {
    SseParser parser;
    SseEvent event;
    std::error_code ec;

    ASSERT_FALSE(parser.feed("data: a\r"));
    EXPECT_FALSE(parser.next(event, ec));
    ASSERT_FALSE(parser.feed("\ndata: b\r\n\r\n"));
    ASSERT_TRUE(parser.next(event, ec));
    EXPECT_EQ(event.data, "a\nb");
}

TEST(SseParse, ByteByByteCrTerminators) {
    const std::string text = "data: x\r\r";
    SseParser parser;
    SseEvent event;
    std::error_code ec;
    bool received = false;

    for (const char ch : text) {
        ASSERT_FALSE(parser.feed(std::string_view{&ch, 1}));
        if (parser.next(event, ec)) {
            received = true;
        }
    }

    EXPECT_TRUE(received);
    EXPECT_EQ(event.data, "x");
    EXPECT_FALSE(ec);
}

TEST(SseParse, LoneCrIsIgnoredWithoutData) {
    SseParser parser;
    SseEvent event;
    std::error_code ec;

    ASSERT_FALSE(parser.feed("\r"));
    EXPECT_FALSE(parser.next(event, ec));
    EXPECT_FALSE(ec);
}

TEST(SseParse, KeepsSplitCrlfSupport) {
    SseParser parser;
    SseEvent event;
    std::error_code ec;

    ASSERT_FALSE(parser.feed("data: x\r"));
    EXPECT_FALSE(parser.next(event, ec));
    ASSERT_FALSE(parser.feed("\n\n"));
    ASSERT_TRUE(parser.next(event, ec));
    EXPECT_EQ(event.data, "x");
}

}  // namespace
