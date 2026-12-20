#pragma once

#include <cstddef>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

#include "types/types.hpp"

namespace swarm::initiator::dispatcher {

namespace event_names {

inline constexpr std::string_view kAccepted = "accepted";
inline constexpr std::string_view kQueued = "queued";
inline constexpr std::string_view kStarted = "started";
inline constexpr std::string_view kToken = "token";
inline constexpr std::string_view kNotice = "notice";
inline constexpr std::string_view kReset = "reset";
inline constexpr std::string_view kDone = "done";
inline constexpr std::string_view kError = "error";

}  // namespace event_names

struct ChatEvent {
    std::uint64_t id = 0;
    std::string event;
    std::string data;
};

class ChatEventSink {
   public:
    ChatEventSink() = default;
    virtual ~ChatEventSink() = default;

    ChatEventSink(const ChatEventSink&) = delete;
    ChatEventSink& operator=(const ChatEventSink&) = delete;
    ChatEventSink(ChatEventSink&&) = delete;
    ChatEventSink& operator=(ChatEventSink&&) = delete;

    // Returns false when the client cannot accept more events (overflow or
    // disconnect). The dispatcher treats this as a lost stream.
    [[nodiscard]] virtual bool send(const ChatEvent& event) = 0;

    // Graceful close: the implementation drains already queued events.
    virtual void close() = 0;
};

struct NoticeData {
    types::NoticeCode code = types::NoticeCode::Rebuilding;
    std::optional<int> progress_pct;
    std::optional<std::int64_t> eta_ms;
};

struct DoneData {
    types::DoneReason reason = types::DoneReason::Eos;
    std::uint32_t output_tokens = 0;
    types::ContextTokens context_tokens = 0;
    double predicted_tok_s = 0.0;
    std::optional<nlohmann::json> timings;
    bool max_new_tokens_reached = false;
};

struct ErrorData {
    types::ErrorCode code = types::ErrorCode::ProtocolError;
    std::string message;
    std::optional<types::ContextTokens> input_tokens;
    std::optional<types::ContextTokens> limit;
};

// The event id is always the first positional argument; the remaining fields
// follow the SSE schema and are intentionally ordered as on the wire.
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
[[nodiscard]] ChatEvent accepted_event(std::uint64_t id, std::string_view request_id, types::Attempt attempt);
[[nodiscard]] ChatEvent queued_event(std::uint64_t id, std::size_t position, types::QueueReason reason);
[[nodiscard]] ChatEvent started_event(std::uint64_t id, types::ContextTokens input_tokens, types::Attempt attempt,
                                      types::DeploymentId deployment_id);
[[nodiscard]] ChatEvent token_event(std::uint64_t id, std::string_view text);
[[nodiscard]] ChatEvent notice_event(std::uint64_t id, const NoticeData& data);
[[nodiscard]] ChatEvent reset_event(std::uint64_t id, types::DeploymentId deployment_id);
[[nodiscard]] ChatEvent done_event(std::uint64_t id, const DoneData& data);
[[nodiscard]] ChatEvent error_event(std::uint64_t id, const ErrorData& data);
// NOLINTEND(bugprone-easily-swappable-parameters)

}  // namespace swarm::initiator::dispatcher
