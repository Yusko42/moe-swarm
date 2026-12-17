#pragma once  // NOLINT(llvm-header-guard)

#include "http/backend.hpp"
#include "loop/event_loop.hpp"

namespace swarm::initiator::http {

// Builds the EventLoop dispatcher for HTTP events. Missing dependencies are
// filled with the in-module stubs, so tests and the default wiring can run
// without registry/autopilot/engine implementations.
[[nodiscard]] EventLoop::Dispatcher make_event_dispatcher(HttpDependencies dependencies);

}  // namespace swarm::initiator::http
