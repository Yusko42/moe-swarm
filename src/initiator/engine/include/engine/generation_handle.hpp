#pragma once  // NOLINT(llvm-header-guard)

#include <memory>
#include <utility>

#include "dispatcher/engine_gateway.hpp"
#include "engine/generation_state.hpp"

namespace swarm::initiator::engine {

// Concrete GenerationHandle returned by Engine::start_generation.
// Holds the shared state together with the engine coroutine; cancel()
// signals the coroutine to abort.
//
// Not thread-safe: cancel() is called by the dispatcher on the io thread.
class EngineGenerationHandle final : public dispatcher::GenerationHandle {
   public:
    explicit EngineGenerationHandle(std::shared_ptr<GenerationState> state);
    ~EngineGenerationHandle() override;

    EngineGenerationHandle(const EngineGenerationHandle&) = delete;
    EngineGenerationHandle& operator=(const EngineGenerationHandle&) = delete;
    EngineGenerationHandle(EngineGenerationHandle&&) = delete;
    EngineGenerationHandle& operator=(EngineGenerationHandle&&) = delete;

    // Idempotent. First call flips state.cancelled and emits the signal;
    // subsequent calls are no-ops. Non-blocking (dispatcher contract).
    void cancel() override;

    [[nodiscard]] const std::shared_ptr<GenerationState>& state() const noexcept { return state_; }

   private:
    std::shared_ptr<GenerationState> state_;
};

}  // namespace swarm::initiator::engine