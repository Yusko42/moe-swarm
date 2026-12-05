#pragma once  // NOLINT(llvm-header-guard)

#include <functional>

#include "loop/event.hpp"
#include "loop/event_queue.hpp"

namespace swarm::initiator {

class EventLoop {
   public:
    using Dispatcher = std::function<void(const Event&)>;

    explicit EventLoop(Dispatcher dispatcher);
    ~EventLoop() = default;

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;
    EventLoop(EventLoop&&) = delete;
    EventLoop& operator=(EventLoop&&) = delete;

    void post(Event event);
    void run();
    void stop();

   private:
    EventQueue queue_;
    Dispatcher dispatcher_;
};

}  // namespace swarm::initiator