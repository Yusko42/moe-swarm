#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "types/types.hpp"

namespace swarm::initiator::dispatcher {

struct GenerationRequest {
    types::RequestId request_id{};
    std::shared_ptr<const nlohmann::json> payload;
    types::Attempt attempt = 1;
    types::DeploymentId deployment_id = 0;
};

struct GenerationDone {
    types::DoneReason reason = types::DoneReason::Eos;
    std::uint32_t output_tokens = 0;
    types::ContextTokens context_tokens = 0;
    double predicted_tok_s = 0.0;
    std::optional<nlohmann::json> timings;
    std::uint64_t generation_epoch = 0;
    bool max_new_tokens_reached = false;  // Eos with a response cap and space left in the context
};

struct GenerationFailure {
    types::ErrorCode code = types::ErrorCode::EngineCrashed;
    std::string message;
    std::optional<types::ContextTokens> input_tokens;
    std::optional<types::ContextTokens> limit;
    std::uint64_t generation_epoch = 0;
};

class GenerationHandle {
   public:
    GenerationHandle() = default;
    virtual ~GenerationHandle() = default;

    GenerationHandle(const GenerationHandle&) = delete;
    GenerationHandle& operator=(const GenerationHandle&) = delete;
    GenerationHandle(GenerationHandle&&) = delete;
    GenerationHandle& operator=(GenerationHandle&&) = delete;

    virtual void cancel() = 0;
};

struct EngineStartedInfo {
    types::RequestId request_id{};
    types::ContextTokens input_tokens = 0;
    types::DeploymentId deployment_id = 0;
    std::uint64_t generation_epoch = 0;
};

struct GenerationCallbacks {
    std::function<void(EngineStartedInfo)> on_started;
    std::function<void(std::string text)> on_token;
    std::function<void(GenerationDone)> on_done;
    std::function<void(GenerationFailure)> on_error;
};

struct ContextEstimate {
    types::ContextTokens tokens = 0;
    types::ContextTokens limit = types::kContextLimit;
    double pct = 0.0;
};

class EngineGateway {
   public:
    EngineGateway() = default;
    virtual ~EngineGateway() = default;

    EngineGateway(const EngineGateway&) = delete;
    EngineGateway& operator=(const EngineGateway&) = delete;
    EngineGateway(EngineGateway&&) = delete;
    EngineGateway& operator=(EngineGateway&&) = delete;

    // Returns nullptr when the engine is not ready. Callbacks are invoked on
    // the event-loop thread and never synchronously from start_generation().
    [[nodiscard]] virtual std::unique_ptr<GenerationHandle> start_generation(const GenerationRequest& request,
                                                                             GenerationCallbacks callbacks) = 0;

    using EstimateCallback = std::function<void(std::optional<ContextEstimate>, types::ErrorCode)>;
    virtual void estimate_context(const nlohmann::json& messages, EstimateCallback callback) = 0;
};

}  // namespace swarm::initiator::dispatcher
