#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "dispatcher/chat_dispatcher.hpp"
#include "dispatcher/chat_request.hpp"
#include "dispatcher/engine_gateway.hpp"

namespace swarm::initiator::dispatcher::test {

struct FakeClock {
    std::chrono::steady_clock::time_point now{};

    void advance(std::chrono::seconds duration) { now += duration; }
};

[[nodiscard]] inline std::string uuid_for(std::uint32_t value) {
    std::array<char, 37> buffer{};
    std::snprintf(buffer.data(), buffer.size(), "00000000-0000-4000-8000-%012x", static_cast<unsigned int>(value));
    return buffer.data();
}

[[nodiscard]] inline ChatRequest make_request(std::string_view request_id,
                                              std::optional<std::string> page_id = std::nullopt,
                                              std::string_view content = "hello") {
    nlohmann::json body{
        {"request_id", std::string{request_id}},
        {"messages", nlohmann::json::array({nlohmann::json{{"role", "user"}, {"content", content}}})},
        {"params", nlohmann::json::object()},
    };
    if (page_id.has_value()) {
        body["page_id"] = *page_id;
    }

    auto result = parse_chat_request(body.dump());
    if (result.status != ParseStatus::Ok) {
        throw std::runtime_error("invalid test request");
    }
    return std::move(result.request);
}

class RecordingSink : public ChatEventSink {
   public:
    [[nodiscard]] bool send(const ChatEvent& event) override {
        if (fail) {
            return false;
        }
        events.push_back(event);
        return true;
    }

    void close() override { closed = true; }

    std::vector<ChatEvent> events;
    bool closed = false;
    bool fail = false;
};

struct FakeGenerationState {
    bool cancelled = false;
    bool destroyed = false;
    bool alive_after_cancel = false;
};

class FakeGeneration : public GenerationHandle {
   public:
    explicit FakeGeneration(std::shared_ptr<FakeGenerationState> value) : state(std::move(value)) {}
    ~FakeGeneration() override { state->destroyed = true; }

    void cancel() override {
        state->cancelled = true;
        if (on_cancel) {
            on_cancel();
        }
        state->alive_after_cancel = !state->destroyed;
    }

    std::shared_ptr<FakeGenerationState> state;
    std::function<void()> on_cancel;
};

// NOLINTNEXTLINE(bugprone-exception-escape): test aggregate intentionally owns nlohmann::json.
struct FakeStart {
    GenerationRequest request;
    nlohmann::json payload;
    std::weak_ptr<const nlohmann::json> payload_weak;
    GenerationCallbacks callbacks;
    FakeGeneration* handle = nullptr;
    std::shared_ptr<FakeGenerationState> state;
};

class FakeEngineGateway : public EngineGateway {
   public:
    [[nodiscard]] std::unique_ptr<GenerationHandle> start_generation(const GenerationRequest& request,
                                                                     GenerationCallbacks callbacks) override {
        if (fail_start) {
            return nullptr;
        }

        auto state = std::make_shared<FakeGenerationState>();
        auto handle = std::make_unique<FakeGeneration>(state);
        FakeStart start;
        start.request = request;
        start.request.payload.reset();
        start.payload = request.payload != nullptr ? *request.payload : nlohmann::json{};
        start.payload_weak = request.payload;
        start.callbacks = std::move(callbacks);
        start.handle = handle.get();
        start.state = std::move(state);
        starts.push_back(std::move(start));
        return handle;
    }

    void estimate_context(const nlohmann::json&, EstimateCallback callback) override {
        if (callback) {
            callback(std::nullopt, types::ErrorCode::ModelNotStarted);
        }
    }

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): input tokens and deployment id are distinct event fields.
    void started(std::size_t index, types::ContextTokens input_tokens, types::DeploymentId deployment_id) {
        auto& start = starts.at(index);
        if (start.callbacks.on_started) {
            start.callbacks.on_started(EngineStartedInfo{
                .request_id = start.request.request_id,
                .input_tokens = input_tokens,
                .deployment_id = deployment_id,
                .generation_epoch = 0,
            });
        }
    }

    void token(std::size_t index, std::string text) {
        auto& start = starts.at(index);
        if (start.callbacks.on_token) {
            start.callbacks.on_token(std::move(text));
        }
    }

    void done(std::size_t index, GenerationDone done) {
        auto& start = starts.at(index);
        if (start.callbacks.on_done) {
            start.callbacks.on_done(std::move(done));
        }
    }

    void error(std::size_t index, GenerationFailure failure) {
        auto& start = starts.at(index);
        if (start.callbacks.on_error) {
            start.callbacks.on_error(std::move(failure));
        }
    }

    std::vector<FakeStart> starts;
    bool fail_start = false;
};

class Harness {
   public:
    Harness() : dispatcher(engine, [this] { return clock.now; }) {}

    FakeEngineGateway engine;
    FakeClock clock;
    ChatDispatcher dispatcher;
};

}  // namespace swarm::initiator::dispatcher::test
