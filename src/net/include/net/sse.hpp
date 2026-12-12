#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "net/error.hpp"
#include "types/types.hpp"

namespace swarm::net {

struct SseEvent {
    std::string id{};
    std::string event{};
    std::string data{};
    std::optional<std::uint32_t> retry_ms{};
};

struct SseLimits {
    types::Bytes max_line_bytes = 64ULL * 1024ULL;
    types::Bytes max_event_bytes = 1024ULL * 1024ULL;
};

// Throws std::invalid_argument when id/event contain CR, LF or NUL.
// The caller is responsible for enforcing SseLimits; use encode_event().
[[nodiscard]] std::string encode(const SseEvent& event);
[[nodiscard]] std::string encode_comment(std::string_view text);

[[nodiscard]] std::error_code encode_event(const SseEvent& event, std::string& out, SseLimits limits = {});

// Incremental WHATWG SSE parser. feed() appends bytes; next() extracts one
// complete event. A line or event exceeding SseLimits yields sse_too_large.
class SseParser {
   public:
    explicit SseParser(SseLimits limits = {});

    [[nodiscard]] std::error_code feed(std::string_view bytes);
    [[nodiscard]] bool next(SseEvent& out, std::error_code& ec);
    void reset();

    [[nodiscard]] std::size_t buffered_bytes() const { return buffer_.size(); }

   private:
    bool process_line(std::string_view line, SseEvent& out, std::error_code& ec);
    std::string_view strip_bom();

    SseLimits limits_;
    std::string buffer_{};
    std::string data_{};
    std::string event_type_{};
    std::string last_event_id_{};
    std::optional<std::uint32_t> retry_ms_{};
    bool has_data_ = false;
    bool at_start_ = true;
};

}  // namespace swarm::net
