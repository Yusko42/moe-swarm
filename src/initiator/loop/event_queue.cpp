#include "loop/event_queue.hpp"

#include <utility>

namespace swarm::initiator {

void EventQueue::push(Event event) {
    {
        std::lock_guard lock{mu_};
        if (shutdown_) {
            return;  // swallow
        }
        queue_.push(std::move(event));
    }
    cv_.notify_one();
}

std::optional<Event> EventQueue::pop() {
    std::unique_lock lock{mu_};
    cv_.wait(lock, [this] { return shutdown_ || !queue_.empty(); });
    if (queue_.empty()) {
        return std::nullopt;  // shutdown_ с пустой очередью
    }
    Event e = std::move(queue_.front());
    queue_.pop();
    return e;
}

void EventQueue::shutdown() {
    {
        std::lock_guard lock{mu_};
        shutdown_ = true;
    }
    cv_.notify_all();
}

}  // namespace swarm::initiator