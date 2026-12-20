#include "engine/completion_stream.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include "net/sse.hpp"

namespace swarm::initiator::engine {
namespace {

std::optional<std::uint32_t> get_u32(const nlohmann::json& json, const char* key) {
    const auto it = json.find(key);
    if (it == json.end() || !it->is_number_unsigned()) {
        return std::nullopt;
    }
    return it->get<std::uint32_t>();
}

std::optional<double> get_double(const nlohmann::json& json, const char* key) {
    const auto it = json.find(key);
    if (it == json.end() || !it->is_number()) {
        return std::nullopt;
    }
    return it->get<double>();
}

DoneInfo parse_done(const nlohmann::json& json, CompletionBudget budget) {
    DoneInfo info;
    if (const auto it = json.find("timings"); it != json.end() && it->is_object()) {
        info.timings = *it;
    }
    if (const auto v = get_u32(json, "tokens_predicted"); v) {
        info.output_tokens = *v;
    } else if (info.timings) {
        if (const auto v = get_u32(*info.timings, "predicted_n"); v) {
            info.output_tokens = *v;
        }
    }
    std::uint32_t input = 0;
    if (const auto v = get_u32(json, "tokens_evaluated"); v) {
        input = *v;
    } else if (info.timings) {
        if (const auto v = get_u32(*info.timings, "prompt_n"); v) {
            input = *v;
        }
    }
    info.context_tokens = input + info.output_tokens;
    if (const auto stop = json.find("stop_type"); stop != json.end() && *stop == "limit") {
        // With --no-context-shift llama.cpp sets truncated when the slot fills.
        // Older streams may omit it or report only uncached prompt tokens.
        const auto truncated = json.find("truncated");
        if ((truncated != json.end() && *truncated == true) || info.context_tokens >= types::kContextLimit ||
            info.output_tokens >= budget.remaining_context) {
            info.reason = types::DoneReason::ContextLimit;
        } else if (info.output_tokens == budget.max_tokens) {
            info.max_new_tokens_reached = true;
        }
    }
    if (info.timings) {
        if (const auto v = get_double(*info.timings, "predicted_per_second"); v) {
            info.predicted_tok_s = *v;
        }
    }
    return info;
}

ErrorInfo parse_error(const nlohmann::json& json) {
    ErrorInfo info;
    if (json.is_object()) {
        if (const auto it = json.find("message"); it != json.end() && it->is_string()) {
            info.message = it->get<std::string>();
        }
        if (const auto v = get_u32(json, "n_prompt_tokens"); v) {
            info.input_tokens = *v;
        }
        if (const auto v = get_u32(json, "n_ctx"); v) {
            info.limit = *v;
        }
    } else if (json.is_string()) {
        info.message = json.get<std::string>();
    }
    return info;
}

}  // namespace

ErrorInfo parse_error_response(const nlohmann::json& json) {
    if (!json.is_object()) {
        return {};
    }
    if (const auto it = json.find("error"); it != json.end() && it->is_object()) {
        return parse_error(*it);
    }
    return parse_error(json);
}

struct CompletionStream::Impl {
    explicit Impl(CompletionBudget limits) : budget(limits) {}

    CompletionBudget budget;
    net::SseParser sse_parser;
    bool done = false;
    bool malformed = false;
};

CompletionStream::CompletionStream(CompletionBudget budget) : impl_(std::make_unique<Impl>(budget)) {}
CompletionStream::~CompletionStream() = default;
CompletionStream::CompletionStream(CompletionStream&&) noexcept = default;
CompletionStream& CompletionStream::operator=(CompletionStream&&) noexcept = default;

tl::expected<void, EngineError> CompletionStream::feed(std::string_view bytes) {
    if (impl_->malformed) {
        return tl::unexpected{EngineError::MalformedResponse};
    }
    if (impl_->done) {
        return {};  // already terminal — ignore trailing bytes
    }
    if (const auto ec = impl_->sse_parser.feed(bytes); ec) {
        impl_->malformed = true;
        return tl::unexpected{EngineError::MalformedResponse};
    }
    return {};
}

NextResult CompletionStream::next() {
    if (impl_->malformed || impl_->done) {
        return NoEvent{};
    }
    while (true) {
        net::SseEvent sse;
        std::error_code ec;
        if (!impl_->sse_parser.next(sse, ec)) {
            if (ec) {
                impl_->malformed = true;
                return EngineError::MalformedResponse;
            }
            return NoEvent{};  // need more bytes
        }
        if (sse.data == "[DONE]") {
            continue;  // standard terminator; DoneInfo already emitted via stop=true
        }
        auto json = nlohmann::json::parse(sse.data, nullptr, false);
        if (json.is_discarded() || !json.is_object()) {
            impl_->malformed = true;
            return EngineError::MalformedResponse;
        }
        if (const auto it = json.find("error"); it != json.end()) {
            ErrorInfo info = parse_error(*it);
            impl_->done = true;
            return info;
        }
        if (json.value("stop", false)) {
            DoneInfo info = parse_done(json, impl_->budget);
            impl_->done = true;
            return info;
        }
        if (const auto it = json.find("content"); it != json.end() && it->is_string()) {
            return TokenText{it->get<std::string>()};
        }
        // Unknown shape — skip this event, keep iterating.
    }
}

tl::expected<void, EngineError> CompletionStream::finish() {
    if (impl_->done) {
        return {};
    }
    return tl::unexpected{EngineError::MalformedResponse};
}

bool CompletionStream::done() const noexcept { return impl_->done; }

}  // namespace swarm::initiator::engine