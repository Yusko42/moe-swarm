#pragma once  // NOLINT(llvm-header-guard)

#include <boost/asio/steady_timer.hpp>
#include <chrono>
#include <cstdint>
#include <memory>

// #include "loop/event.hpp"
#include "loop/event_loop.hpp"

namespace swarm::initiator {

// Schedules events on the EventLoop's io_context using std::chrono::steady_clock
// (monotonic, immune to NTP). No worker thread, no mutex — schedule() and
// cancel() must be called from the io thread (typically from the dispatcher).
//
// Lifetime: pending async_wait handlers may run on the io_context thread after
// ~TimerService; they hold a weak_ptr to the internal state and return early if
// the service is gone.
class TimerService {
   public:
    explicit TimerService(EventLoop& loop);
    ~TimerService();

    TimerService(const TimerService&) = delete;
    TimerService& operator=(const TimerService&) = delete;
    TimerService(TimerService&&) = delete;
    TimerService& operator=(TimerService&&) = delete;

    // For TimerExpired events, schedule() writes the assigned id into the event.
    std::uint64_t schedule(std::chrono::steady_clock::duration delay, Event event);
    bool cancel(std::uint64_t timer_id);

   private:
    struct Context;
    std::shared_ptr<Context> ctx_;
};

}  // namespace swarm::initiator