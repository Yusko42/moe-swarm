#pragma once  // NOLINT(llvm-header-guard)

#include <boost/asio/steady_timer.hpp>
#include <chrono>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>

// #include "loop/event.hpp"
#include "loop/event_loop.hpp"

namespace swarm::initiator {

// Schedules events on the EventLoop's io_context using std::chrono::steady_clock
// (monotonic, immune to NTP). No worker thread, no mutex — schedule() and
// cancel() must be called from the io thread (typically from the dispatcher).
class TimerService {
   public:
    explicit TimerService(EventLoop& loop) : loop_(loop) {}
    ~TimerService() = default;

    TimerService(const TimerService&) = delete;
    TimerService& operator=(const TimerService&) = delete;
    TimerService(TimerService&&) = delete;
    TimerService& operator=(TimerService&&) = delete;

    std::uint64_t schedule(std::chrono::steady_clock::duration delay, Event event) {
        const auto id = next_id_++;
        auto timer = std::make_shared<boost::asio::steady_timer>(loop_.ioc(), delay);
        timer->async_wait([this, id, e = std::move(event)](const boost::system::error_code& ec) mutable {
            timers_.erase(id);
            if (!ec) {
                loop_.post(std::move(e));
            }
        });
        timers_.emplace(id, std::move(timer));
        return id;
    }

    bool cancel(std::uint64_t timer_id) {
        const auto it = timers_.find(timer_id);
        if (it == timers_.end()) {
            return false;
        }
        it->second->cancel();
        timers_.erase(it);
        return true;
    }

   private:
    EventLoop& loop_;
    std::unordered_map<std::uint64_t, std::shared_ptr<boost::asio::steady_timer>> timers_;
    std::uint64_t next_id_ = 1;
};

}  // namespace swarm::initiator