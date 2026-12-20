#pragma once  // NOLINT(llvm-header-guard)

#include <cstdint>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <tl/expected.hpp>
#include <variant>

#include "engine/engine_error.hpp"
#include "types/types.hpp"

namespace swarm::initiator::engine {

// Token fragment from /completion. May be empty (dispatcher filters empty).
struct TokenText {
    std::string text;
};

// The server uses stop_type=limit for both ends of this budget.
struct CompletionBudget {
    types::ContextTokens remaining_context = types::kContextLimit;
    types::ContextTokens max_tokens = types::kContextLimit;  // n_predict after clamping
};

// Terminal event: chunk with stop=true carrying final stats.
struct DoneInfo {
    types::DoneReason reason = types::DoneReason::Eos;
    std::uint32_t output_tokens = 0;
    types::ContextTokens context_tokens = 0;  // input + output
    double predicted_tok_s = 0.0;             // timings.predicted_per_second; 0 = not measured
    std::optional<nlohmann::json> timings;    // verbatim from llama-server
    bool max_new_tokens_reached = false;
};

// Error event from a chunk with `error` field. Terminal, like DoneInfo.
struct ErrorInfo {
    std::string message;
    std::optional<types::ContextTokens> input_tokens;
    std::optional<types::ContextTokens> limit;
};

// Alias for documentation: a stream event is one of the three concrete types.
using StreamEvent = std::variant<TokenText, DoneInfo, ErrorInfo>;

// Result of CompletionStream::next(): no event ready, a typed event,
// or a protocol error (malformed JSON / SSE). Flattened for easier matching.
struct NoEvent {};
using NextResult = std::variant<NoEvent, TokenText, DoneInfo, ErrorInfo, EngineError>;

// Incremental parser for the SSE stream of llama-server's /completion endpoint
// (stream: true). Wraps net::SseParser and parses each SSE event's JSON payload
// into typed events.
//
// Usage:
//   CompletionStream stream;
//   while (auto chunk = co_await response_stream.read_chunk()) {
//       if (auto r = stream.feed(*chunk); !r) { /* error */ break; }
//       while (true) {
//           auto next = stream.next();
//           if (auto* err = std::get_if<EngineError>(&next)) { /* error */ break; }
//           if (auto* tok = std::get_if<TokenText>(&next)) { /* token */ continue; }
//           if (auto* done = std::get_if<DoneInfo>(&next)) { /* done */ continue; }
//           if (auto* info = std::get_if<ErrorInfo>(&next)) { /* error */ continue; }
//           break;  // NoEvent — need more bytes
//       }
//   }
//   if (auto r = stream.finish(); !r) { /* truncated stream */ }
//
// Not thread-safe. One instance per HTTP stream.
class CompletionStream {
   public:
    explicit CompletionStream(CompletionBudget budget = {});
    ~CompletionStream();

    CompletionStream(const CompletionStream&) = delete;
    CompletionStream& operator=(const CompletionStream&) = delete;
    CompletionStream(CompletionStream&&) noexcept;
    CompletionStream& operator=(CompletionStream&&) noexcept;

    // Feed raw bytes from the HTTP response stream.
    // Returns error if buffer overflow or the stream is already malformed.
    [[nodiscard]] tl::expected<void, EngineError> feed(std::string_view bytes);

    // Extract one parsed event. Internally iterates SSE events (skipping
    // [DONE] and unknown shapes) until a typed event is produced or the
    // SSE buffer is drained.
    [[nodiscard]] NextResult next();

    // Call after feed() consumed all bytes and the HTTP stream closed (EOF).
    // Returns ok iff a terminal event (DoneInfo or ErrorInfo) was emitted.
    [[nodiscard]] tl::expected<void, EngineError> finish();

    // True after a terminal event (DoneInfo or ErrorInfo) was emitted.
    [[nodiscard]] bool done() const noexcept;

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Parses a llama-server error payload. Accepts either the error object
// directly (from an SSE `error` chunk) or wrapped under {"error":{...}}
// (from an HTTP 400 body). Returns empty ErrorInfo if no recognisable
// fields are present.
[[nodiscard]] ErrorInfo parse_error_response(const nlohmann::json& json);

}  // namespace swarm::initiator::engine