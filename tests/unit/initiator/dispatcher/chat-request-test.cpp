#include <gtest/gtest.h>

#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "dispatcher/chat_request.hpp"
#include "dispatcher/uuid.hpp"

namespace swarm::initiator::dispatcher {
namespace {

constexpr std::string_view kRequestId = "8a7f7f54-1a2b-4c3d-9e0f-123456789abc";
constexpr std::string_view kUpperRequestId = "8A7F7F54-1A2B-4C3D-9E0F-123456789ABC";

[[nodiscard]] nlohmann::json base_request() {
    return nlohmann::json{
        {"request_id", std::string{kRequestId}},
        {"messages", nlohmann::json::array({nlohmann::json{{"role", "user"}, {"content", "Привет"}}})},
        {"params", nlohmann::json::object()},
    };
}

[[nodiscard]] ParseResult parse(const nlohmann::json& body) { return parse_chat_request(body.dump()); }

TEST(ChatRequestTest, ParsesMinimalRequest) {
    const auto result = parse(base_request());

    ASSERT_EQ(result.status, ParseStatus::Ok);
    EXPECT_EQ(result.request.id_text, kRequestId);
    EXPECT_FALSE(result.request.page_id.has_value());
    EXPECT_EQ(result.request.payload.at("messages").size(), 1U);
}

TEST(ChatRequestTest, NormalizesUppercaseUuid) {
    auto body = base_request();
    body["request_id"] = std::string{kUpperRequestId};

    const auto result = parse(body);

    ASSERT_EQ(result.status, ParseStatus::Ok);
    EXPECT_EQ(result.request.id_text, kRequestId);
}

TEST(ChatRequestTest, PreservesPayloadAndUnknownFields) {
    auto body = base_request();
    body["page_id"] = "tab-1";
    body["custom"] = {{"nested", true}};

    const auto result = parse(body);

    ASSERT_EQ(result.status, ParseStatus::Ok);
    ASSERT_TRUE(result.request.page_id.has_value());
    EXPECT_EQ(result.request.page_id.value_or(""), "tab-1");
    EXPECT_EQ(result.request.payload.at("custom").at("nested"), true);
}

TEST(ChatRequestTest, RejectsInvalidJson) {
    const auto result = parse_chat_request("{");

    EXPECT_EQ(result.status, ParseStatus::InvalidJson);
}

TEST(ChatRequestTest, RejectsNonObjectJson) {
    const auto result = parse_chat_request("[]");

    EXPECT_EQ(result.status, ParseStatus::InvalidJson);
}

TEST(ChatRequestTest, RejectsMissingRequestId) {
    auto body = base_request();
    body.erase("request_id");

    EXPECT_EQ(parse(body).status, ParseStatus::MissingRequestId);
}

TEST(ChatRequestTest, RejectsNonStringRequestId) {
    auto body = base_request();
    body["request_id"] = 42;

    EXPECT_EQ(parse(body).status, ParseStatus::InvalidRequestId);
}

TEST(ChatRequestTest, RejectsInvalidUuid) {
    for (const auto invalid : {"test-1", "8a7f7f54-1a2b-4c3d-9e0f-123456789ab", "8a7f7f541a2b4c3d9e0f123456789abc",
                               "zzzzzzzz-1a2b-4c3d-9e0f-123456789abc"}) {
        SCOPED_TRACE(invalid);
        auto body = base_request();
        body["request_id"] = invalid;

        EXPECT_EQ(parse(body).status, ParseStatus::InvalidRequestId);
    }
}

TEST(ChatRequestTest, RejectsInvalidPageId) {
    const std::string too_long(65, 'a');
    for (const auto& invalid :
         {nlohmann::json(""), nlohmann::json(too_long), nlohmann::json("a\nb"), nlohmann::json(42)}) {
        auto body = base_request();
        body["page_id"] = invalid;

        EXPECT_EQ(parse(body).status, ParseStatus::InvalidPageId);
    }
}

TEST(ChatRequestTest, RejectsMissingOrEmptyMessages) {
    auto missing = base_request();
    missing.erase("messages");
    EXPECT_EQ(parse(missing).status, ParseStatus::EmptyMessages);

    auto empty = base_request();
    empty["messages"] = nlohmann::json::array();
    EXPECT_EQ(parse(empty).status, ParseStatus::EmptyMessages);
}

TEST(ChatRequestTest, RejectsInvalidMessages) {
    for (const auto& invalid : {nlohmann::json("not-an-array"), nlohmann::json::array({42}),
                                nlohmann::json::array({nlohmann::json::object(), "text"})}) {
        auto body = base_request();
        body["messages"] = invalid;

        EXPECT_EQ(parse(body).status, ParseStatus::InvalidMessages);
    }
}

TEST(ChatRequestTest, ValidatesMaxNewTokens) {
    for (const auto& invalid : std::vector<nlohmann::json>{0, 8193, -1, "256", 1.5}) {
        SCOPED_TRACE(invalid.dump());
        auto body = base_request();
        body["max_new_tokens"] = invalid;

        EXPECT_EQ(parse(body).status, ParseStatus::InvalidMaxNewTokens);
    }

    for (const int valid : {1, 8192}) {
        SCOPED_TRACE(valid);
        auto body = base_request();
        body["max_new_tokens"] = valid;

        EXPECT_EQ(parse(body).status, ParseStatus::Ok);
    }
}

TEST(ChatRequestTest, RejectsNonObjectParams) {
    auto body = base_request();
    body["params"] = nlohmann::json::array();

    EXPECT_EQ(parse(body).status, ParseStatus::InvalidParams);
}

TEST(ChatRequestTest, AllowsMissingParams) {
    auto body = base_request();
    body.erase("params");

    EXPECT_EQ(parse(body).status, ParseStatus::Ok);
}

TEST(ChatRequestTest, FormatsAndParsesUuid) {
    const auto parsed = parse_uuid(kRequestId);

    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(format_uuid(parsed.value_or(types::Uuid{})), kRequestId);
}

TEST(ChatRequestTest, RequiresUuidVersionFour) {
    EXPECT_FALSE(parse_uuid("123e4567-e89b-12d3-a456-426614174000").has_value());
}

TEST(ChatRequestTest, CountsPageIdInCharacters) {
    std::string page;
    for (int index = 0; index < 64; ++index) {
        page += "я";
    }

    auto body = base_request();
    body["page_id"] = page;
    EXPECT_EQ(parse(body).status, ParseStatus::Ok);

    page += "я";
    body["page_id"] = page;
    EXPECT_EQ(parse(body).status, ParseStatus::InvalidPageId);
}

TEST(ChatRequestTest, RejectsMalformedUuid) {
    for (const auto invalid : {"", "8a7f7f54-1a2b-4c3d-9e0f-123456789abc-", "8a7f7f54_1a2b-4c3d-9e0f-123456789abc",
                               "{8a7f7f54-1a2b-4c3d-9e0f-123456789abc}"}) {
        SCOPED_TRACE(invalid);
        EXPECT_FALSE(parse_uuid(invalid).has_value());
    }
}

TEST(ChatRequestTest, ParseStatusHasProtocolName) {
    EXPECT_EQ(to_string(ParseStatus::Ok), "ok");
    EXPECT_EQ(to_string(ParseStatus::InvalidJson), "invalid_json");
    EXPECT_EQ(to_string(ParseStatus::InvalidMaxNewTokens), "invalid_max_new_tokens");
}

}  // namespace
}  // namespace swarm::initiator::dispatcher
