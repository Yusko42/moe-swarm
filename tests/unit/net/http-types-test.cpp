#include <gtest/gtest.h>

#include <stdexcept>

#include "net/http_types.hpp"

namespace {

using swarm::net::Headers;
using swarm::net::HttpMethod;
using swarm::net::parse_http_method;
using swarm::net::Request;
using swarm::net::Response;
using swarm::net::to_string;

TEST(Headers, SetGetAndCaseInsensitiveLookup) {
    Headers headers;
    headers.set("Content-Type", "application/json");
    const auto value = headers.get("content-type");
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(*value, "application/json");
    EXPECT_TRUE(headers.contains("CONTENT-TYPE"));
    EXPECT_EQ(headers.count(), 1U);
}

TEST(Headers, AddPreservesOrderAndDuplicates) {
    Headers headers;
    headers.add("X-Test", "one");
    headers.add("x-test", "two");
    ASSERT_EQ(headers.count(), 2U);
    EXPECT_EQ(headers.get("X-TEST").value(), "one");
    EXPECT_EQ(headers.items()[0].second, "one");
    EXPECT_EQ(headers.items()[1].second, "two");
}

TEST(Headers, SetReplacesAllExistingValues) {
    Headers headers;
    headers.add("X-Test", "one");
    headers.add("x-test", "two");
    headers.set("X-TEST", "three");
    ASSERT_EQ(headers.count(), 1U);
    EXPECT_EQ(headers.get("x-test").value(), "three");
}

TEST(Headers, EraseRemovesAllMatches) {
    Headers headers;
    headers.add("X-Test", "one");
    headers.add("x-test", "two");
    headers.add("Other", "value");
    headers.erase("X-TEST");
    EXPECT_FALSE(headers.contains("x-test"));
    EXPECT_EQ(headers.count(), 1U);
}

TEST(Headers, RejectsInjectionAndInvalidNames) {
    Headers headers;
    EXPECT_THROW(headers.set("Bad Name", "value"), std::invalid_argument);
    EXPECT_THROW(headers.set("", "value"), std::invalid_argument);
    EXPECT_THROW(headers.set("X-Test", "line\r\ninjection"), std::invalid_argument);
    EXPECT_THROW(headers.add("X-Test", std::string{"nul\0byte", 8}), std::invalid_argument);
}

TEST(HttpMethod, StringConversion) {
    EXPECT_EQ(to_string(HttpMethod::Get), "GET");
    EXPECT_EQ(to_string(HttpMethod::Post), "POST");
    ASSERT_TRUE(parse_http_method("GET").has_value());
    EXPECT_EQ(*parse_http_method("GET"), HttpMethod::Get);
    ASSERT_TRUE(parse_http_method("POST").has_value());
    EXPECT_FALSE(parse_http_method("PUT").has_value());
    EXPECT_FALSE(parse_http_method("get").has_value());
}

TEST(Request, HeaderLookupReturnsEmptyForMissingField) {
    Request request;
    request.headers.set("X-Test", "value");
    EXPECT_EQ(request.header("x-test"), "value");
    EXPECT_TRUE(request.header("missing").empty());
}

TEST(Response, FactoriesSetStatusAndContentType) {
    const auto json = Response::json(R"({"ok":true})", 201);
    EXPECT_EQ(json.status, 201);
    EXPECT_EQ(json.body, R"({"ok":true})");
    EXPECT_EQ(json.headers.get("Content-Type").value(), "application/json");

    const auto text = Response::text("hello");
    EXPECT_EQ(text.status, 200);
    EXPECT_EQ(text.body, "hello");
    EXPECT_EQ(text.headers.get("Content-Type").value(), "text/plain; charset=utf-8");

    const auto empty = Response::empty(204);
    EXPECT_EQ(empty.status, 204);
    EXPECT_TRUE(empty.body.empty());
    EXPECT_TRUE(empty.headers.empty());
}

}  // namespace
