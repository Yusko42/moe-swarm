#pragma once  // NOLINT(llvm-header-guard)

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "loop/event.hpp"

namespace swarm::initiator {

// Owns a worker thread. Sleeps until the earliest deadline, then posts
// a TimerExpired event (or a custom event) via the callback.
// All deadlines use std::chrono::steady_clock — monotonic, immune to NTP.
class TimerService {
   public:
    using Callback = std::function<void(Event)>;

    explicit TimerService(Callback callback);
    ~TimerService();

    TimerService(const TimerService&) = delete;
    TimerService& operator=(const TimerService&) = delete;
    TimerService(TimerService&&) = delete;
    TimerService& operator=(TimerService&&) = delete;

    // Returns timer_id. Event is posted to callback when delay elapses.
    std::uint64_t schedule(std::chrono::steady_clock::duration delay, Event event);

    // Returns true if the timer existed and was not yet fired.
    bool cancel(std::uint64_t timer_id);

    // Blocks until the worker thread stops. Called from destructor or explicitly.
    void stop();

   private:
    void worker_body();

    struct Entry {
        std::chrono::steady_clock::time_point deadline;
        Event event;
        bool cancelled = false;
    };

    Callback callback_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::unordered_map<std::uint64_t, Entry> timers_;
    std::uint64_t next_id_ = 1;
    bool shutdown_ = false;
    std::thread worker_;
};

}  // namespace swarm::initiator