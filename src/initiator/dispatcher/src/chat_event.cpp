#include "dispatcher/chat_event.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace swarm::initiator::dispatcher {
namespace {

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): id is positional, data is the wire payload.
[[nodiscard]] ChatEvent make_event(std::uint64_t id, std::string_view name, const nlohmann::json& data) {
    return ChatEvent{.id = id, .event = std::string{name}, .data = data.dump()};
}

}  // namespace

// NOLINTBEGIN(bugprone-easily-swappable-parameters): see chat_event.hpp.
ChatEvent accepted_event(std::uint64_t id, std::string_view request_id, types::Attempt attempt) {
    return make_event(id, event_names::kAccepted,
                      nlohmann::json{{"request_id", std::string{request_id}}, {"attempt", attempt}});
}

ChatEvent queued_event(std::uint64_t id, std::size_t position, types::QueueReason reason) {
    return make_event(id, event_names::kQueued,
                      nlohmann::json{{"position", position}, {"reason", std::string{types::to_string(reason)}}});
}

ChatEvent started_event(std::uint64_t id, types::ContextTokens input_tokens, types::Attempt attempt,
                        types::DeploymentId deployment_id) {
    return make_event(
        id, event_names::kStarted,
        nlohmann::json{{"input_tokens", input_tokens}, {"attempt", attempt}, {"deployment_id", deployment_id}});
}

ChatEvent token_event(std::uint64_t id, std::string_view text) {
    return make_event(id, event_names::kToken, nlohmann::json{{"text", std::string{text}}});
}

ChatEvent notice_event(std::uint64_t id, const NoticeData& data) {
    nlohmann::json payload{{"code", std::string{types::to_string(data.code)}}};
    if (data.progress_pct.has_value()) {
        payload["progress_pct"] = *data.progress_pct;
    }
    if (data.eta_ms.has_value()) {
        payload["eta_ms"] = *data.eta_ms;
    }
    return make_event(id, event_names::kNotice, payload);
}

ChatEvent reset_event(std::uint64_t id, types::DeploymentId deployment_id) {
    return make_event(id, event_names::kReset,
                      nlohmann::json{{"attempt", types::kMaxAttempt}, {"deployment_id", deployment_id}});
}

ChatEvent done_event(std::uint64_t id, const DoneData& data) {
    nlohmann::json payload{{"reason", std::string{types::to_string(data.reason)}},
                           {"output_tokens", data.output_tokens},
                           {"context_tokens", data.context_tokens},
                           {"predicted_tok_s", data.predicted_tok_s}};
    if (data.timings.has_value()) {
        payload["timings"] = *data.timings;
    }
    if (data.max_new_tokens_reached && data.reason == types::DoneReason::Eos) {
        payload["max_new_tokens_reached"] = true;
    }
    return make_event(id, event_names::kDone, payload);
}

ChatEvent error_event(std::uint64_t id, const ErrorData& data) {
    nlohmann::json payload{{"code", std::string{types::to_string(data.code)}}, {"message", data.message}};
    if (data.input_tokens.has_value()) {
        payload["input_tokens"] = *data.input_tokens;
    }
    if (data.limit.has_value()) {
        payload["limit"] = *data.limit;
    }
    return make_event(id, event_names::kError, payload);
}
// NOLINTEND(bugprone-easily-swappable-parameters)

}  // namespace swarm::initiator::dispatcher
