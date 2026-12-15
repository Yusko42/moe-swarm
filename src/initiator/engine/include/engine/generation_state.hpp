#pragma once  // NOLINT(llvm-header-guard)

#include <atomic>

#include <boost/asio/cancellation_signal.hpp>

namespace swarm::initiator::engine {

// Shared between the Engine coroutine and the EngineGenerationHandle
// returned to the dispatcher. Both hold a shared_ptr to the same instance.
//
// Contract:
//  - cancel() (via EngineGenerationHandle) flips `cancelled` and emits
//    `signal` exactly once, on the io thread.
//  - boost::asio::cancellation_signal is NOT retroactive: if cancel() was
//    called before a slot was assigned, that slot will not fire. The
//    engine coroutine MUST check `cancelled.load()` at safe points
//    (between awaits) and abort explicitly.
//  - Not thread-safe: emit() must run on the io thread. The dispatcher
//    guarantees this (all cancel() calls happen on the io thread).
struct GenerationState {
    std::atomic<bool> cancelled{false};
    boost::asio::cancellation_signal signal;
};

}  // namespace swarm::initiator::engine