#pragma once  // NOLINT(llvm-header-guard)

#include <condition_variable>
#include <mutex>
#include <optional>
#include <queue>

#include "loop/event.hpp"

namespace swarm::initiator {

// Несколько producers (HTTP threads, timer thread, signal watcher),
// Один consumer (loop thread).
class EventQueue {
   public:
    EventQueue() = default;
    ~EventQueue() = default;

    EventQueue(const EventQueue&) = delete;
    EventQueue& operator=(const EventQueue&) = delete;
    EventQueue(EventQueue&&) = delete;
    EventQueue& operator=(EventQueue&&) = delete;

    void push(Event event);

    // Блокирующий/ожидающий вызов
    std::optional<Event> pop();

    // Wakes up pop() and makes it return nullopt. Idempotent.
    void shutdown();

   private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::queue<Event> queue_;
    bool shutdown_ = false;
};

}  // namespace swarm::initiator