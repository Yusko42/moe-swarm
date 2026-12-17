#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "loop/event_loop.hpp"
#include "loop/timer_service.hpp"

using namespace std::chrono_literals;
using swarm::initiator::Event;
using swarm::initiator::EventLoop;
using swarm::initiator::TimerExpired;
using swarm::initiator::TimerService;

namespace {

// Counts TimerExpired events that reach the dispatcher.
struct Counter {
    std::atomic<int> fired{0};
    std::atomic<std::int64_t> last_fired_ns{0};
    std::atomic<std::uint64_t> last_timer_id{0};
};

std::int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

// Note: calling schedule()/cancel() before loop.run() starts is safe because
// the io_context is not yet processing. In production both calls must be made
// from the io thread (typically from the dispatcher).

TEST(TimerService, FiresAfterDelay) {
    Counter counter;
    EventLoop loop{[&](const Event& event) {
        if (std::get_if<TimerExpired>(&event)) {
            counter.fired++;
            counter.last_fired_ns = now_ns();
            counter.last_timer_id = std::get<TimerExpired>(event).timer_id;
        }
    }};
    TimerService timers{loop};
    const auto start_ns = now_ns();
    const auto timer_id = timers.schedule(50ms, TimerExpired{0});

    std::thread worker{[&] { loop.run(); }};
    while (counter.fired < 1) {
        std::this_thread::yield();
    }
    loop.stop();
    worker.join();

    EXPECT_EQ(counter.fired.load(), 1);
    EXPECT_EQ(counter.last_timer_id.load(), timer_id);
    EXPECT_GE(counter.last_fired_ns.load() - start_ns, 50'000'000);  // 50 ms in ns
}

TEST(TimerService, CancelPreventsFire) {
    Counter counter;
    EventLoop loop{[&](const Event& event) {
        if (std::get_if<TimerExpired>(&event)) {
            counter.fired++;
        }
    }};
    TimerService timers{loop};
    const auto id = timers.schedule(30ms, TimerExpired{1});
    EXPECT_TRUE(timers.cancel(id));

    std::thread worker{[&] { loop.run(); }};
    std::this_thread::sleep_for(80ms);
    loop.stop();
    worker.join();

    EXPECT_EQ(counter.fired.load(), 0);
}

TEST(TimerService, CancelUnknownReturnsFalse) {
    EventLoop loop{[](const Event&) {}};
    TimerService timers{loop};
    EXPECT_FALSE(timers.cancel(9999));
}

TEST(TimerService, CancelTwiceReturnsFalse) {
    EventLoop loop{[](const Event&) {}};
    TimerService timers{loop};
    const auto id = timers.schedule(1h, TimerExpired{1});
    EXPECT_TRUE(timers.cancel(id));
    EXPECT_FALSE(timers.cancel(id));
}

TEST(TimerService, MultipleTimersFireInOrder) {
    std::mutex mu;
    std::vector<std::uint64_t> order;
    EventLoop loop{[&](const Event& event) {
        if (const auto* timer = std::get_if<TimerExpired>(&event)) {
            std::lock_guard lock{mu};
            order.push_back(timer->timer_id);
        }
    }};
    TimerService timers{loop};
    const auto first = timers.schedule(20ms, TimerExpired{1});
    const auto second = timers.schedule(40ms, TimerExpired{2});
    const auto third = timers.schedule(60ms, TimerExpired{3});

    std::thread worker{[&] { loop.run(); }};
    std::this_thread::sleep_for(150ms);
    loop.stop();
    worker.join();

    std::lock_guard lock{mu};
    ASSERT_EQ(order.size(), 3U);
    EXPECT_EQ(order[0], first);
    EXPECT_EQ(order[1], second);
    EXPECT_EQ(order[2], third);
}

// Regression: pending async_wait handlers run after ~TimerService. The handler
// must not touch freed memory. Without the weak_ptr<Context> fix this test
// would UAF (visible under ASan).
TEST(TimerService, PendingTimersAfterDestructionDoNotCrash) {
    Counter counter;
    EventLoop loop{[&](const Event& event) {
        if (std::get_if<TimerExpired>(&event)) {
            counter.fired++;
        }
    }};
    {
        TimerService timers{loop};
        timers.schedule(20ms, TimerExpired{1});
        timers.schedule(20ms, TimerExpired{2});
    }  // ~TimerService cancels timers; handlers still queued in io_context

    std::thread worker{[&] { loop.run(); }};
    std::this_thread::sleep_for(80ms);
    loop.stop();
    worker.join();

    // Handler sees expired weak_ctx, returns early; no fire, no crash.
    EXPECT_EQ(counter.fired.load(), 0);
}