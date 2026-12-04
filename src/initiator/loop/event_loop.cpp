#include "loop/event_loop.hpp"

#include <utility>

namespace swarm::initiator {

EventLoop::EventLoop(Dispatcher dispatcher) : dispatcher_(std::move(dispatcher)) {}

void EventLoop::post(Event event) { queue_.push(std::move(event)); }

void EventLoop::run() {
    while (auto event = queue_.pop()) {
        dispatcher_(*event);
    }
}

void EventLoop::stop() { queue_.shutdown(); }

}  // namespace swarm::initiator