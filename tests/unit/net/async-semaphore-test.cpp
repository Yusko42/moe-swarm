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

}  // namespace
