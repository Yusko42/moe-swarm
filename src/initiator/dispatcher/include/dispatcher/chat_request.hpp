#pragma once

#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

#include "types/types.hpp"

namespace swarm::initiator::dispatcher {

enum class ParseStatus : std::uint8_t {
    Ok,
    InvalidJson,
    MissingRequestId,
    InvalidRequestId,
    InvalidPageId,
    EmptyMessages,
    InvalidMessages,
    InvalidMaxNewTokens,
    InvalidParams,
};

[[nodiscard]] constexpr std::string_view to_string(ParseStatus status) {
    switch (status) {
        case ParseStatus::Ok:
            return "ok";
        case ParseStatus::InvalidJson:
            return "invalid_json";
        case ParseStatus::MissingRequestId:
            return "missing_request_id";
        case ParseStatus::InvalidRequestId:
            return "invalid_request_id";
        case ParseStatus::InvalidPageId:
            return "invalid_page_id";
        case ParseStatus::EmptyMessages:
            return "empty_messages";
        case ParseStatus::InvalidMessages:
            return "invalid_messages";
        case ParseStatus::InvalidMaxNewTokens:
            return "invalid_max_new_tokens";
        case ParseStatus::InvalidParams:
            return "invalid_params";
    }
    return {};
}

// NOLINTNEXTLINE(bugprone-exception-escape): nlohmann::json is intentionally stored by value.
struct ChatRequest {
    types::RequestId id{};
    std::string id_text;
    std::optional<std::string> page_id;
    nlohmann::json payload;
};

// NOLINTNEXTLINE(bugprone-exception-escape): aggregates ChatRequest by value.
struct ParseResult {
    ParseStatus status = ParseStatus::Ok;
    ChatRequest request;
};

// Parses POST /api/v1/chat. `payload` keeps the original JSON object so the
// request can be replayed verbatim after a rebuild.
[[nodiscard]] ParseResult parse_chat_request(std::string_view body);

}  // namespace swarm::initiator::dispatcher
