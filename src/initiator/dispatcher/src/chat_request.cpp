#include "dispatcher/chat_request.hpp"

#include <cstdint>
#include <utility>

#include "dispatcher/dispatcher_config.hpp"
#include "dispatcher/uuid.hpp"

namespace swarm::initiator::dispatcher {
namespace {

[[nodiscard]] bool has_control_characters(const std::string& text) {
    for (const char value : text) {
        const auto byte = static_cast<unsigned char>(value);
        if (byte < 0x20U || byte == 0x7FU) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::size_t utf8_length(std::string_view text) {
    std::size_t length = 0;
    for (const auto value : text) {
        if ((static_cast<unsigned char>(value) & 0xC0U) != 0x80U) {
            ++length;
        }
    }
    return length;
}

[[nodiscard]] bool is_valid_page_id(const std::string& page_id) {
    return !page_id.empty() && utf8_length(page_id) <= kMaxPageIdLength && !has_control_characters(page_id);
}

[[nodiscard]] bool is_valid_messages(const nlohmann::json& messages) {
    if (!messages.is_array() || messages.empty()) {
        return false;
    }
    for (const auto& message : messages) {
        if (!message.is_object()) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] ParseResult failure(ParseStatus status) {
    ParseResult result;
    result.status = status;
    return result;
}

[[nodiscard]] bool is_valid_max_new_tokens(const nlohmann::json& value) {
    std::uint64_t parsed = 0;
    if (value.is_number_unsigned()) {
        parsed = value.get<std::uint64_t>();
    } else if (value.is_number_integer()) {
        const auto signed_value = value.get<std::int64_t>();
        if (signed_value <= 0) {
            return false;
        }
        parsed = static_cast<std::uint64_t>(signed_value);
    } else {
        return false;
    }
    return parsed > 0 && parsed <= types::kContextLimit;
}

}  // namespace

ParseResult parse_chat_request(std::string_view body) {
    auto json = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
    if (json.is_discarded() || !json.is_object()) {
        return failure(ParseStatus::InvalidJson);
    }

    const auto request_id = json.find("request_id");
    if (request_id == json.end()) {
        return failure(ParseStatus::MissingRequestId);
    }
    if (!request_id->is_string()) {
        return failure(ParseStatus::InvalidRequestId);
    }

    const auto request_id_text = request_id->get<std::string>();
    const auto parsed_id = parse_uuid(request_id_text);
    if (!parsed_id.has_value()) {
        return failure(ParseStatus::InvalidRequestId);
    }

    std::optional<std::string> page_id;
    if (const auto page = json.find("page_id"); page != json.end()) {
        if (!page->is_string()) {
            return failure(ParseStatus::InvalidPageId);
        }
        auto value = page->get<std::string>();
        if (!is_valid_page_id(value)) {
            return failure(ParseStatus::InvalidPageId);
        }
        page_id = std::move(value);
    }

    const auto messages = json.find("messages");
    if (messages == json.end() || (messages->is_array() && messages->empty())) {
        return failure(ParseStatus::EmptyMessages);
    }
    if (!is_valid_messages(*messages)) {
        return failure(ParseStatus::InvalidMessages);
    }

    if (const auto max_new_tokens = json.find("max_new_tokens");
        max_new_tokens != json.end() && !is_valid_max_new_tokens(*max_new_tokens)) {
        return failure(ParseStatus::InvalidMaxNewTokens);
    }

    if (const auto params = json.find("params"); params != json.end() && !params->is_object()) {
        return failure(ParseStatus::InvalidParams);
    }

    ChatRequest request;
    request.id = *parsed_id;
    request.id_text = format_uuid(*parsed_id);
    request.page_id = std::move(page_id);
    request.payload = std::move(json);
    ParseResult result;
    result.status = ParseStatus::Ok;
    result.request = std::move(request);
    return result;
}

}  // namespace swarm::initiator::dispatcher
