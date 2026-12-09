#include <gtest/gtest.h>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <vector>

#include "net/detail/async_semaphore.hpp"

namespace {

using namespace std::chrono_literals;
using swarm::net::detail::AsyncSemaphore;

TEST(AsyncSemaphore, GrantsFifoAfterRelease) {
    boost::asio::io_context io;
    AsyncSemaphore semaphore{io, 1};
    std::vector<int> order;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            EXPECT_TRUE(co_await semaphore.acquire());
            order.push_back(1);

            boost::asio::co_spawn(
                io,
                [&]() -> boost::asio::awaitable<void> {
                    EXPECT_TRUE(co_await semaphore.acquire());
                    order.push_back(2);
                    semaphore.release();
                },
                boost::asio::detached);

            boost::asio::steady_timer timer{io, 1ms};
            co_await timer.async_wait(boost::asio::use_awaitable);
            semaphore.release();
            boost::asio::steady_timer wait{io, 1ms};
            co_await wait.async_wait(boost::asio::use_awaitable);
        },
        boost::asio::detached);

    io.run();
    ASSERT_EQ(order.size(), 2U);
    EXPECT_EQ(order[0], 1);
    EXPECT_EQ(order[1], 2);
}

TEST(AsyncSemaphore, CloseWakesWaiters) {
    boost::asio::io_context io;
    AsyncSemaphore semaphore{io, 1};
    bool waiter_result = true;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            EXPECT_TRUE(co_await semaphore.acquire());
            boost::asio::co_spawn(
                io, [&]() -> boost::asio::awaitable<void> { waiter_result = co_await semaphore.acquire(); },
                boost::asio::detached);
            semaphore.close();
        },
        boost::asio::detached);

    io.run();
    EXPECT_FALSE(waiter_result);
    EXPECT_TRUE(semaphore.closed());
}

TEST(AsyncSemaphore, CapacityAllowsParallelAcquires) {
    boost::asio::io_context io;
    AsyncSemaphore semaphore{io, 2};
    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            EXPECT_TRUE(co_await semaphore.acquire());
            EXPECT_TRUE(co_await semaphore.acquire());
            EXPECT_EQ(semaphore.active(), 2U);
            semaphore.release();
            semaphore.release();
        },
        boost::asio::detached);

    io.run();
}

TEST(AsyncSemaphore, DoesNotGrantOccupiedSlot) {
    boost::asio::io_context io;
    AsyncSemaphore semaphore{io, 1};
    bool second_acquired = false;
    bool second_finished = false;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            EXPECT_TRUE(co_await semaphore.acquire());

            boost::asio::co_spawn(
                io,
                [&]() -> boost::asio::awaitable<void> {
                    second_acquired = co_await semaphore.acquire();
                    second_finished = true;
                },
                boost::asio::detached);

            boost::asio::steady_timer occupied{io, 20ms};
            co_await occupied.async_wait(boost::asio::use_awaitable);
            EXPECT_FALSE(second_finished);
            EXPECT_EQ(semaphore.active(), 1U);

            semaphore.release();
            boost::asio::steady_timer granted{io, 20ms};
            co_await granted.async_wait(boost::asio::use_awaitable);
            EXPECT_TRUE(second_finished);
            EXPECT_TRUE(second_acquired);
            EXPECT_EQ(semaphore.active(), 1U);

            semaphore.release();
        },
        boost::asio::detached);

    io.run();
    EXPECT_TRUE(second_finished);
    EXPECT_TRUE(second_acquired);
}

TEST(AsyncSemaphore, GrantsWaitersInFifoOrder) {
    boost::asio::io_context io;
    AsyncSemaphore semaphore{io, 1};
    std::vector<int> order;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            EXPECT_TRUE(co_await semaphore.acquire());

            boost::asio::co_spawn(
                io,
                [&]() -> boost::asio::awaitable<void> {
                    EXPECT_TRUE(co_await semaphore.acquire());
                    order.push_back(2);
                    semaphore.release();
                },
                boost::asio::detached);

            boost::asio::co_spawn(
                io,
                [&]() -> boost::asio::awaitable<void> {
                    EXPECT_TRUE(co_await semaphore.acquire());
                    order.push_back(3);
                    semaphore.release();
                },
                boost::asio::detached);

            boost::asio::steady_timer queued{io, 1ms};
            co_await queued.async_wait(boost::asio::use_awaitable);
            semaphore.release();

            boost::asio::steady_timer drain{io, 5ms};
            co_await drain.async_wait(boost::asio::use_awaitable);
        },
        boost::asio::detached);

    io.run();
    ASSERT_EQ(order.size(), 2U);
    EXPECT_EQ(order[0], 2);
    EXPECT_EQ(order[1], 3);
}

TEST(AsyncSemaphore, CloseWakesAllWaitersWithFalse) {
    boost::asio::io_context io;
    AsyncSemaphore semaphore{io, 1};
    bool first_result = true;
    bool second_result = true;
    bool first_finished = false;
    bool second_finished = false;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            EXPECT_TRUE(co_await semaphore.acquire());

            boost::asio::co_spawn(
                io,
                [&]() -> boost::asio::awaitable<void> {
                    first_result = co_await semaphore.acquire();
                    first_finished = true;
                },
                boost::asio::detached);

            boost::asio::co_spawn(
                io,
                [&]() -> boost::asio::awaitable<void> {
                    second_result = co_await semaphore.acquire();
                    second_finished = true;
                },
                boost::asio::detached);

            boost::asio::steady_timer queued{io, 1ms};
            co_await queued.async_wait(boost::asio::use_awaitable);
            EXPECT_FALSE(first_finished);
            EXPECT_FALSE(second_finished);

            semaphore.close();
            boost::asio::steady_timer woke{io, 1ms};
            co_await woke.async_wait(boost::asio::use_awaitable);
            EXPECT_TRUE(first_finished);
            EXPECT_TRUE(second_finished);
        },
        boost::asio::detached);

    io.run();
    EXPECT_FALSE(first_result);
    EXPECT_FALSE(second_result);
    EXPECT_TRUE(semaphore.closed());
}

TEST(AsyncSemaphore, ActiveNeverExceedsCapacity) {
    boost::asio::io_context io;
    AsyncSemaphore semaphore{io, 2};

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            EXPECT_TRUE(co_await semaphore.acquire());
            EXPECT_EQ(semaphore.active(), 1U);
            EXPECT_TRUE(co_await semaphore.acquire());
            EXPECT_EQ(semaphore.active(), 2U);
            semaphore.release();
            EXPECT_EQ(semaphore.active(), 1U);
            semaphore.release();
            EXPECT_EQ(semaphore.active(), 0U);
        },
        boost::asio::detached);

    io.run();
}

}  // namespace
