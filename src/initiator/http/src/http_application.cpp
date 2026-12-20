#include "http/http_application.hpp"

#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "dispatcher/chat_request.hpp"
#include "dispatcher/uuid.hpp"
#include "http/agent_protocol.hpp"
#include "http/chat_protocol.hpp"
#include "http/state_json.hpp"
#include "http/stubs.hpp"
#include "loop/event.hpp"
#include "types/types.hpp"

namespace swarm::initiator::http {
namespace {

[[nodiscard]] HttpResponse agent_parse_error(const AgentParseError& error) {
    switch (error.kind) {
        case AgentErrorKind::UnsupportedMediaType:
            return make_error_response(415, "protocol_error");
        case AgentErrorKind::Incompatible:
            return make_error_response(409, "node_incompatible");
        case AgentErrorKind::Protocol:
            return make_error_response(400, "protocol_error");
    }
    return make_error_response(400, "protocol_error");
}

void reply_to(const std::function<void(HttpResponse)>& reply, HttpResponse response) {
    if (reply) {
        reply(std::move(response));
    }
}

void handle_agent_join(const HttpAgentJoinRequest& request, const HttpDependencies& dependencies) {
    try {
        const auto parsed = parse_join_request(request.body, request.protocol_version, request.content_type);
        if (!parsed.has_value()) {
            reply_to(request.reply, agent_parse_error(parsed.error()));
            return;
        }
        reply_to(request.reply, make_json_response(200, to_json(dependencies.agent->join(*parsed))));
    } catch (const ExpiredAgentInstance&) {
        reply_to(request.reply, make_error_response(409, "protocol_error"));
    } catch (...) {
        reply_to(request.reply, make_error_response(500, "protocol_error"));
    }
}

void handle_agent_heartbeat(const HttpAgentHeartbeatRequest& request, const HttpDependencies& dependencies) {
    try {
        const auto parsed = parse_heartbeat_request(request.body, request.protocol_version, request.content_type);
        if (!parsed.has_value()) {
            reply_to(request.reply, agent_parse_error(parsed.error()));
            return;
        }
        const auto result = dependencies.agent->heartbeat(*parsed);
        if (!result.has_value()) {
            reply_to(request.reply, make_error_response(404, "protocol_error"));
            return;
        }
        reply_to(request.reply, make_json_response(200, to_json(*result)));
    } catch (...) {
        reply_to(request.reply, make_error_response(500, "protocol_error"));
    }
}

void handle_agent_leave(const HttpAgentLeaveRequest& request, const HttpDependencies& dependencies) {
    try {
        const auto parsed = parse_leave_request(request.body, request.protocol_version, request.content_type);
        if (!parsed.has_value()) {
            reply_to(request.reply, agent_parse_error(parsed.error()));
            return;
        }
        const auto result = dependencies.agent->leave(*parsed);
        if (!result.has_value()) {
            reply_to(request.reply, make_error_response(404, "protocol_error"));
            return;
        }
        reply_to(request.reply, make_json_response(202, to_json(*result)));
    } catch (...) {
        reply_to(request.reply, make_error_response(500, "protocol_error"));
    }
}

void handle_state(const HttpGetStateRequest& request, const HttpDependencies& dependencies) {
    try {
        reply_to(request.reply, make_json_response(200, to_json(dependencies.state->snapshot())));
    } catch (...) {
        reply_to(request.reply, make_error_response(500, "protocol_error"));
    }
}

void handle_chat_submit(const HttpChatSubmitRequest& request, const HttpDependencies& dependencies) {
    try {
        auto parsed = dispatcher::parse_chat_request(request.body);
        if (parsed.status != dispatcher::ParseStatus::Ok) {
            reply_to(request.reply, make_error_response(400, "protocol_error"));
            return;
        }
        const auto canonical_id = parsed.request.id_text;
        const auto result = dependencies.chat->submit(std::move(parsed.request));
        switch (result.status) {
            case dispatcher::SubmitStatus::Accepted:
            case dispatcher::SubmitStatus::Duplicate: {
                auto id_text = result.request_id_text.empty() ? canonical_id : result.request_id_text;
                auto events_url = result.events_url.empty() ? "/api/v1/chat/" + id_text + "/events" : result.events_url;
                const auto attempt = result.attempt == 0 ? 1U : static_cast<unsigned int>(result.attempt);
                reply_to(request.reply, make_json_response(202, nlohmann::json{{"request_id", id_text},
                                                                               {"events_url", events_url},
                                                                               {"attempt", attempt}}));
                return;
            }
            case dispatcher::SubmitStatus::QueueFull: {
                auto response = make_error_response(429, "queue_full");
                response.headers.emplace_back("Retry-After", "1");
                reply_to(request.reply, std::move(response));
                return;
            }
            case dispatcher::SubmitStatus::PageBusy:
                reply_to(request.reply, make_error_response(409, "page_busy"));
                return;
            case dispatcher::SubmitStatus::ModelNotStarted:
                reply_to(request.reply, make_error_response(409, "model_not_started"));
                return;
            case dispatcher::SubmitStatus::Disbanded:
                reply_to(request.reply, make_error_response(409, "disbanded"));
                return;
            case dispatcher::SubmitStatus::ProtocolError:
                reply_to(request.reply, make_error_response(400, "protocol_error"));
                return;
        }
        reply_to(request.reply, make_error_response(400, "protocol_error"));
    } catch (...) {
        reply_to(request.reply, make_error_response(500, "protocol_error"));
    }
}

void handle_chat_cancel(const HttpChatCancelRequest& request, const HttpDependencies& dependencies) {
    try {
        const auto id = dispatcher::parse_uuid(request.request_id_text);
        if (!id.has_value()) {
            reply_to(request.reply, make_error_response(400, "protocol_error"));
            return;
        }
        const auto id_text = dispatcher::format_uuid(*id);
        const auto status = dependencies.chat->cancel(*id);
        switch (status) {
            case dispatcher::CancelStatus::CancelledWaiting:
                reply_to(request.reply,
                         make_json_response(200, nlohmann::json{{"request_id", id_text}, {"status", "cancelled"}}));
                return;
            case dispatcher::CancelStatus::CancelledActive:
            case dispatcher::CancelStatus::Recovering:
                reply_to(request.reply,
                         make_json_response(200, nlohmann::json{{"request_id", id_text}, {"status", "stopping"}}));
                return;
            case dispatcher::CancelStatus::AlreadyTerminal:
                reply_to(request.reply, make_json_response(200, nlohmann::json{{"request_id", id_text},
                                                                               {"status", "already_terminal"}}));
                return;
            case dispatcher::CancelStatus::UnknownRequest:
                reply_to(request.reply, make_error_response(404, "protocol_error"));
                return;
        }
        reply_to(request.reply, make_error_response(400, "protocol_error"));
    } catch (...) {
        reply_to(request.reply, make_error_response(500, "protocol_error"));
    }
}

void handle_context_estimate(const HttpContextEstimateRequest& request, const HttpDependencies& dependencies) {
    std::optional<nlohmann::json> body;
    try {
        auto parsed = nlohmann::json::parse(request.body, nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object()) {
            body = std::move(parsed);
        }
    } catch (...) {
        body.reset();
    }
    if (!body.has_value()) {
        reply_to(request.reply, make_error_response(400, "protocol_error"));
        return;
    }
    const auto messages_it = body->find("messages");
    if (messages_it == body->end() || !messages_it->is_array()) {
        reply_to(request.reply, make_error_response(400, "protocol_error"));
        return;
    }
    for (const auto& message : *messages_it) {
        if (!message.is_object()) {
            reply_to(request.reply, make_error_response(400, "protocol_error"));
            return;
        }
    }

    // NOLINTNEXTLINE(bugprone-exception-escape): intentionally owns nlohmann::json.
    struct ReplyState {
        std::function<void(HttpResponse)> reply;
        nlohmann::json messages;
        bool replied = false;
    };
    auto state = std::make_shared<ReplyState>();
    state->reply = request.reply;
    state->messages = *messages_it;
    auto callback = [state](std::optional<dispatcher::ContextEstimate> estimate, types::ErrorCode code) {
        if (!state->reply || state->replied) {
            return;
        }
        state->replied = true;
        if (estimate.has_value()) {
            state->reply(make_json_response(200, nlohmann::json{{"tokens", estimate->tokens},
                                                                {"limit", estimate->limit},
                                                                {"pct", estimate->pct},
                                                                {"available", true}}));
            return;
        }
        if (code == types::ErrorCode::ModelNotStarted) {
            state->reply(make_json_response(
                200,
                nlohmann::json{{"tokens", 0}, {"limit", types::kContextLimit}, {"pct", 0.0}, {"available", false}}));
            return;
        }
        const auto code_name = types::to_string(code);
        state->reply(make_error_response(503, code_name.empty() ? "protocol_error" : code_name));
    };
    try {
        dependencies.context->estimate(state->messages, callback);
    } catch (...) {
        callback(std::nullopt, types::ErrorCode::EngineCrashed);
    }
}  // NOLINT(clang-analyzer-cplusplus.NewDeleteLeaks): false positive on shared_ptr callback state

void handle_chat_precheck(const HttpChatEventsPrecheckRequest& request, const HttpDependencies& dependencies) {
    try {
        const auto id = dispatcher::parse_uuid(request.request_id_text);
        if (!id.has_value()) {
            reply_to(request.reply, make_error_response(400, "protocol_error"));
            return;
        }
        switch (dependencies.chat->check_attach(*id)) {
            case dispatcher::AttachStatus::Ok:
                reply_to(request.reply, make_json_response(200, nlohmann::json::object()));
                return;
            case dispatcher::AttachStatus::UnknownRequest:
                reply_to(request.reply, make_error_response(404, "protocol_error"));
                return;
            case dispatcher::AttachStatus::AlreadyAttached:
            case dispatcher::AttachStatus::Finished:
                reply_to(request.reply, make_error_response(409, "protocol_error"));
                return;
        }
        reply_to(request.reply, make_error_response(400, "protocol_error"));
    } catch (...) {
        reply_to(request.reply, make_error_response(500, "protocol_error"));
    }
}

void handle_chat_attach(const HttpChatAttachRequest& request, const HttpDependencies& dependencies) {
    try {
        const auto id = dispatcher::parse_uuid(request.request_id_text);
        if (!id.has_value()) {
            reply_to(request.reply, make_error_response(400, "protocol_error"));
            return;
        }
        switch (dependencies.chat->attach(*id, request.sink, request.attach_epoch)) {
            case dispatcher::AttachStatus::Ok:
                reply_to(request.reply, make_json_response(200, nlohmann::json::object()));
                return;
            case dispatcher::AttachStatus::UnknownRequest:
                reply_to(request.reply, make_error_response(404, "protocol_error"));
                return;
            case dispatcher::AttachStatus::AlreadyAttached:
            case dispatcher::AttachStatus::Finished:
                reply_to(request.reply, make_error_response(409, "protocol_error"));
                return;
        }
        reply_to(request.reply, make_error_response(400, "protocol_error"));
    } catch (...) {
        reply_to(request.reply, make_error_response(500, "protocol_error"));
    }
}

void handle_chat_disconnect(const HttpChatStreamDisconnected& request, const HttpDependencies& dependencies) {
    const auto id = dispatcher::parse_uuid(request.request_id_text);
    if (!id.has_value()) {
        return;
    }
    try {
        dependencies.chat->disconnect(*id, request.attach_epoch);
    } catch (...) {
        (void)0;
    }
}

void handle_event(const Event& event, const HttpDependencies& dependencies) {
    if (const auto* request = std::get_if<HttpAgentJoinRequest>(&event)) {
        handle_agent_join(*request, dependencies);
    } else if (const auto* request = std::get_if<HttpAgentHeartbeatRequest>(&event)) {
        handle_agent_heartbeat(*request, dependencies);
    } else if (const auto* request = std::get_if<HttpAgentLeaveRequest>(&event)) {
        handle_agent_leave(*request, dependencies);
    } else if (const auto* request = std::get_if<HttpGetStateRequest>(&event)) {
        handle_state(*request, dependencies);
    } else if (const auto* request = std::get_if<HttpChatSubmitRequest>(&event)) {
        handle_chat_submit(*request, dependencies);
    } else if (const auto* request = std::get_if<HttpChatCancelRequest>(&event)) {
        handle_chat_cancel(*request, dependencies);
    } else if (const auto* request = std::get_if<HttpContextEstimateRequest>(&event)) {
        handle_context_estimate(*request, dependencies);
    } else if (const auto* request = std::get_if<HttpChatEventsPrecheckRequest>(&event)) {
        handle_chat_precheck(*request, dependencies);
    } else if (const auto* request = std::get_if<HttpChatAttachRequest>(&event)) {
        handle_chat_attach(*request, dependencies);
    } else if (const auto* request = std::get_if<HttpChatStreamDisconnected>(&event)) {
        handle_chat_disconnect(*request, dependencies);
    }
}

}  // namespace

EventLoop::Dispatcher make_event_dispatcher(HttpDependencies dependencies) {
    auto defaults = make_default_dependencies();
    if (!dependencies.agent) {
        dependencies.agent = std::move(defaults.agent);
    }
    if (!dependencies.chat) {
        dependencies.chat = std::move(defaults.chat);
    }
    if (!dependencies.state) {
        dependencies.state = std::move(defaults.state);
    }
    if (!dependencies.context) {
        dependencies.context = std::move(defaults.context);
    }

    auto shared_dependencies = std::make_shared<HttpDependencies>(std::move(dependencies));
    return [shared_dependencies](const Event& event) { handle_event(event, *shared_dependencies); };
}

}  // namespace swarm::initiator::http
