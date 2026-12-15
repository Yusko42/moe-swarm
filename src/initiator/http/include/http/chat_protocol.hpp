#pragma once  // NOLINT(llvm-header-guard)

#include <nlohmann/json.hpp>
#include <string_view>

#include "loop/event.hpp"

namespace swarm::initiator::http {

[[nodiscard]] bool is_json_content_type(std::string_view content_type);
[[nodiscard]] HttpResponse make_json_response(int status, const nlohmann::json& body);
[[nodiscard]] HttpResponse make_error_response(int status, std::string_view code);

}  // namespace swarm::initiator::http
