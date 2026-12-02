#include "net/router.hpp"

#include <gtest/gtest.h>

#include <array>
#include <stdexcept>
#include <string>

namespace {

using swarm::net::HttpMethod;
using swarm::net::percent_decode_path;
using swarm::net::Router;

TEST(PercentDecode, DecodesNormalEscapes) {
    EXPECT_EQ(percent_decode_path("/api/v1/chat").value(), "/api/v1/chat");
    EXPECT_EQ(percent_decode_path("/a%20b").value(), "/a b");
    EXPECT_EQ(percent_decode_path("/a%2Bb").value(), "/a+b");
    EXPECT_EQ(percent_decode_path("/").value(), "/");
    EXPECT_EQ(percent_decode_path("/a/").value(), "/a/");
}

TEST(PercentDecode, RejectsUnsafeInput) {
    EXPECT_FALSE(percent_decode_path("").has_value());
    EXPECT_FALSE(percent_decode_path("api").has_value());
    EXPECT_FALSE(percent_decode_path("/a%2Fb").has_value());
    EXPECT_FALSE(percent_decode_path("/a%2fb").has_value());
    EXPECT_FALSE(percent_decode_path("/a%00b").has_value());
    EXPECT_FALSE(percent_decode_path("/a%ZZ").has_value());
    EXPECT_FALSE(percent_decode_path("/a%2").has_value());
    EXPECT_FALSE(percent_decode_path("/a/../b").has_value());
    EXPECT_FALSE(percent_decode_path("/a//b").has_value());
}

TEST(Router, MatchesStaticRoute) {
    Router router;
    const auto id = router.add(HttpMethod::Get, "/api/v1/state");
    const auto match = router.match(HttpMethod::Get, "/api/v1/state");
    ASSERT_TRUE(match.has_value());
    EXPECT_EQ(match->id, id);
    EXPECT_TRUE(match->params.empty());
    EXPECT_FALSE(router.match(HttpMethod::Post, "/api/v1/state").has_value());
}

TEST(Router, CapturesPathParameters) {
    Router router;
    const auto id = router.add(HttpMethod::Get, "/api/v1/chat/{request_id}/events");
    const auto match = router.match(HttpMethod::Get, "/api/v1/chat/abc-123/events");
    ASSERT_TRUE(match.has_value());
    EXPECT_EQ(match->id, id);
    ASSERT_EQ(match->params.size(), 1U);
    EXPECT_EQ(match->params.at("request_id"), "abc-123");
}

TEST(Router, StaticSegmentWinsOverParameter) {
    Router router;
    const auto parameter = router.add(HttpMethod::Get, "/users/{id}");
    const auto static_route = router.add(HttpMethod::Get, "/users/me");
    const auto match = router.match(HttpMethod::Get, "/users/me");
    ASSERT_TRUE(match.has_value());
    EXPECT_EQ(match->id, static_route);
    EXPECT_NE(match->id, parameter);
}

TEST(Router, StaticSegmentWinsPerPosition) {
    Router router;
    const auto parameter_first = router.add(HttpMethod::Get, "/{section}/me/events");
    const auto static_first = router.add(HttpMethod::Get, "/users/{id}/events");
    const auto match = router.match(HttpMethod::Get, "/users/me/events");
    ASSERT_TRUE(match.has_value());
    EXPECT_EQ(match->id, static_first);
    EXPECT_NE(match->id, parameter_first);
}

TEST(Router, TrailingSlashIsSignificant) {
    Router router;
    const auto without = router.add(HttpMethod::Get, "/api/v1/chat");
    const auto with = router.add(HttpMethod::Get, "/api/v1/chat/");
    EXPECT_EQ(router.match(HttpMethod::Get, "/api/v1/chat")->id, without);
    EXPECT_EQ(router.match(HttpMethod::Get, "/api/v1/chat/")->id, with);
    EXPECT_FALSE(router.match(HttpMethod::Get, "/api/v1/chat//").has_value());
}

TEST(Router, MatchesRoot) {
    Router router;
    const auto id = router.add(HttpMethod::Get, "/");
    const auto match = router.match(HttpMethod::Get, "/");
    ASSERT_TRUE(match.has_value());
    EXPECT_EQ(match->id, id);
}

TEST(Router, RejectsDuplicateRoutes) {
    Router router;
    router.add(HttpMethod::Get, "/users/{id}");
    EXPECT_THROW(router.add(HttpMethod::Get, "/users/{id}"), std::logic_error);
    EXPECT_THROW(router.add(HttpMethod::Get, "/users/{user_id}"), std::logic_error);
    EXPECT_NO_THROW(router.add(HttpMethod::Post, "/users/{id}"));
}

TEST(Router, RejectsInvalidPatterns) {
    Router router;
    const std::array patterns{
        "", "api", "/{", "/}", "/{}", "/{1id}", "/a//b", "/a/{id}/{id}", "/a/{id", "/a/id}", "/a b",
    };
    for (const char* pattern : patterns) {
        EXPECT_THROW(router.add(HttpMethod::Get, pattern), std::invalid_argument) << pattern;
    }
}

TEST(Router, ReportsAllowedMethods) {
    Router router;
    router.add(HttpMethod::Get, "/api/v1/chat/{id}");
    router.add(HttpMethod::Post, "/api/v1/chat/{id}");
    const auto methods = router.allowed_methods("/api/v1/chat/42");
    ASSERT_EQ(methods.size(), 2U);
    EXPECT_EQ(methods[0], HttpMethod::Get);
    EXPECT_EQ(methods[1], HttpMethod::Post);
    EXPECT_TRUE(router.allowed_methods("/unknown").empty());
}

TEST(Router, MatchAnyFindsRouteWithDifferentMethod) {
    Router router;
    const auto id = router.add(HttpMethod::Post, "/api/v1/chat");
    const auto match = router.match_any("/api/v1/chat");
    ASSERT_TRUE(match.has_value());
    EXPECT_EQ(match->id, id);
}

TEST(Router, ClearRemovesRoutes) {
    Router router;
    router.add(HttpMethod::Get, "/");
    EXPECT_EQ(router.size(), 1U);
    router.clear();
    EXPECT_EQ(router.size(), 0U);
    EXPECT_FALSE(router.match(HttpMethod::Get, "/").has_value());
}

TEST(Router, DecodedParametersAreCaptured) {
    Router router;
    router.add(HttpMethod::Get, "/files/{name}");
    const auto decoded = percent_decode_path("/files/a%20b");
    ASSERT_TRUE(decoded.has_value());
    const auto match = router.match(HttpMethod::Get, *decoded);
    ASSERT_TRUE(match.has_value());
    EXPECT_EQ(match->params.at("name"), "a b");
}

}  // namespace
