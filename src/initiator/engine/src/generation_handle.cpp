#include "engine/generation_handle.hpp"

#include <utility>

namespace swarm::initiator::engine {

EngineGenerationHandle::EngineGenerationHandle(std::shared_ptr<GenerationState> state) : state_(std::move(state)) {}

EngineGenerationHandle::~EngineGenerationHandle() = default;

void EngineGenerationHandle::cancel() {
    if (state_->cancelled.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    state_->signal.emit(boost::asio::cancellation_type::all);
}

}  // namespace swarm::initiator::engine