#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

#include "loop/event_loop.hpp"

using swarm::initiator::ConsoleCommand;
using swarm::initiator::Event;
using swarm::initiator::EventLoop;

TEST(EventLoop, DispatchesEventsInOrder) {
    std::vector<std::string> seen;
    EventLoop loop{[&seen](const Event& event) {
        if (const auto* command = std::get_if<ConsoleCommand>(&event)) {
            seen.push_back(command->line);
        }
    }};
    std::thread worker{[&] { loop.run(); }};

    loop.post(ConsoleCommand{"a"});
    loop.post(ConsoleCommand{"b"});
    loop.post(ConsoleCommand{"c"});
    while (seen.size() < 3) {
        std::this_thread::yield();
    }
    loop.stop();
    worker.join();

    ASSERT_EQ(seen.size(), 3U);
    EXPECT_EQ(seen[0], "a");
    EXPECT_EQ(seen[1], "b");
    EXPECT_EQ(seen[2], "c");
}

TEST(EventLoop, DispatcherRunsOnRunThread) {
    std::thread::id dispatcher_thread;
    std::atomic<int> count{0};
    EventLoop loop{[&](const Event&) {
        dispatcher_thread = std::this_thread::get_id();
        ++count;
    }};
    std::thread worker{[&] { loop.run(); }};

    loop.post(ConsoleCommand{"x"});
    while (count < 1) {
        std::this_thread::yield();
    }

    // Capture before join
    const std::thread::id worker_id = worker.get_id();

    loop.stop();
    worker.join();

    EXPECT_EQ(dispatcher_thread, worker_id);
}

TEST(EventLoop, StopUnblocksRun) {
    std::atomic<bool> returned{false};
    EventLoop loop{[](const Event&) {}};
    std::thread worker{[&] {
        loop.run();
        returned = true;
    }};
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    EXPECT_FALSE(returned.load());
    loop.stop();
    worker.join();
    EXPECT_TRUE(returned.load());
}

TEST(EventLoop, PostAfterStopIsSafe) {
    std::atomic<int> count{0};
    EventLoop loop{[&](const Event&) { ++count; }};
    std::thread worker{[&] { loop.run(); }};

    loop.post(ConsoleCommand{"a"});
    while (count < 1) {
        std::this_thread::yield();
    }
    loop.stop();
    worker.join();

    // post() after stop() queues the handler, but ioc is stopped and no one
    // processes it. Must not crash, must not increment count.
    loop.post(ConsoleCommand{"b"});
    EXPECT_EQ(count.load(), 1);
}

TEST(EventLoop, DispatcherExceptionPropagatesFromRun) {
    EventLoop loop{[](const Event&) { throw std::runtime_error("boom"); }};
    loop.post(ConsoleCommand{"x"});
    EXPECT_THROW(loop.run(), std::runtime_error);
}