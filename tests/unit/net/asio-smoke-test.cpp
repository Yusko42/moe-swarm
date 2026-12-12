#include <gtest/gtest.h>

#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <chrono>

namespace {

TEST(AsioSmoke, SteadyTimerCompletes) {
    boost::asio::io_context io;
    bool fired = false;
    boost::asio::steady_timer timer{io, std::chrono::milliseconds{1}};
    timer.async_wait([&fired](const boost::system::error_code& error) { fired = !error; });
    io.run();
    EXPECT_TRUE(fired);
}

TEST(AsioSmoke, IoContextStopsWithPendingWorkCancelled) {
    boost::asio::io_context io;
    boost::asio::steady_timer timer{io, std::chrono::hours{1}};
    timer.async_wait([](const boost::system::error_code&) {});
    io.run_for(std::chrono::milliseconds{1});
    timer.cancel();
    EXPECT_NO_THROW(io.run());
}

}  // namespace
