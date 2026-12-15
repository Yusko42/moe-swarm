#include "http/chat_protocol.hpp"

#include <cctype>
#include <string>
#include <string_view>

namespace swarm::initiator::http {
namespace {

[[nodiscard]] std::string_view trim(std::string_view text) {
    while (!text.empty() &&
           (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
        text.remove_suffix(1);
    }
    return text;
}

}  // namespace

bool is_json_content_type(std::string_view content_type) {
    const auto value = trim(content_type);
    const auto semicolon = value.find(';');
    const auto media_type = semicolon == std::string_view::npos ? value : value.substr(0, semicolon);
    std::string lower;
    lower.reserve(media_type.size());
    for (const char ch : media_type) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return lower == "application/json";
}

HttpResponse make_json_response(int status, const nlohmann::json& body) {
    HttpResponse response;
    response.status = status;
    response.content_type = "application/json";
    response.body = body.dump();
    return response;
}

HttpResponse make_error_response(int status, std::string_view code) {
    return make_json_response(status, nlohmann::json{{"error", {{"code", code}}}});
}

}  // namespace swarm::initiator::http
