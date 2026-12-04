#include "loop/timer_service.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace swarm::initiator {

TimerService::TimerService(Callback callback) : callback_(std::move(callback)) {
    worker_ = std::thread([this] { worker_body(); });
}

TimerService::~TimerService() { stop(); }

std::uint64_t TimerService::schedule(std::chrono::steady_clock::duration delay, Event event) {
    const auto deadline = std::chrono::steady_clock::now() + delay;
    std::uint64_t id = 0;
    {
        std::lock_guard lock{mu_};
        id = next_id_++;
        timers_.emplace(id, Entry{deadline, std::move(event), false});
    }
    cv_.notify_one();
    return id;
}

bool TimerService::cancel(std::uint64_t timer_id) {
    std::lock_guard lock{mu_};
    const auto it = timers_.find(timer_id);
    if (it == timers_.end() || it->second.cancelled) {
        return false;
    }
    it->second.cancelled = true;
    return true;
}

void TimerService::stop() {
    {
        std::lock_guard lock{mu_};
        if (shutdown_) {
            return;
        }
        shutdown_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void TimerService::worker_body() {
    std::unique_lock lock{mu_};
    while (!shutdown_) {
        if (timers_.empty()) {
            cv_.wait(lock);
            continue;
        }

        // Find earliest non-cancelled deadline
        auto earliest = std::min_element(timers_.begin(), timers_.end(), [](const auto& a, const auto& b) {
            return a.second.cancelled ? false : b.second.cancelled ? true : a.second.deadline < b.second.deadline;
        });

        if (earliest == timers_.end() || earliest->second.cancelled) {
            // All cancelled — wait for new
            cv_.wait(lock);
            continue;
        }

        const auto now = std::chrono::steady_clock::now();
        if (earliest->second.deadline > now) {
            cv_.wait_until(lock, earliest->second.deadline);
            continue;
        }

        // Fire
        Event event = std::move(earliest->second.event);
        timers_.erase(earliest);
        lock.unlock();
        callback_(std::move(event));
        lock.lock();
    }
}

}  // namespace swarm::initiator