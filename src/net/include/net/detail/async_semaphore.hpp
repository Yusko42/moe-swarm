#pragma once

#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <cstddef>
#include <deque>
#include <memory>

namespace swarm::net::detail {

// FIFO semaphore for the single-threaded client pool. acquire() returns false
// when the semaphore was closed before a slot became available.
class AsyncSemaphore {
   public:
    AsyncSemaphore(boost::asio::io_context& io, std::size_t capacity) : io_(io), capacity_(capacity) {}
    ~AsyncSemaphore() = default;

    AsyncSemaphore(const AsyncSemaphore&) = delete;
    AsyncSemaphore& operator=(const AsyncSemaphore&) = delete;
    AsyncSemaphore(AsyncSemaphore&& other) = delete;
    AsyncSemaphore& operator=(AsyncSemaphore&& other) = delete;

    [[nodiscard]] boost::asio::awaitable<bool> acquire() {
        if (closed_) {
            co_return false;
        }
        if (active_ < capacity_) {
            ++active_;
            co_return true;
        }

        auto waiter = std::make_shared<Waiter>(io_);
        waiter->timer.expires_at(std::chrono::steady_clock::time_point::max());
        waiters_.push_back(waiter);
        boost::system::error_code ec;
        co_await waiter->timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        if (closed_) {
            co_return false;
        }
        co_return true;
    }

    void release() {
        if (closed_) {
            return;
        }
        if (!waiters_.empty()) {
            const auto waiter = waiters_.front();
            waiters_.pop_front();
            waiter->timer.cancel();
            return;
        }
        if (active_ > 0) {
            --active_;
        }
    }

    void close() {
        closed_ = true;
        for (const auto& waiter : waiters_) {
            waiter->timer.cancel();
        }
        waiters_.clear();
        active_ = 0;
    }

    [[nodiscard]] std::size_t active() const { return active_; }
    [[nodiscard]] bool closed() const { return closed_; }

   private:
    struct Waiter {
        explicit Waiter(boost::asio::io_context& io) : timer(io) {}
        boost::asio::steady_timer timer;
    };

    boost::asio::io_context& io_;
    std::size_t capacity_;
    std::size_t active_ = 0;
    bool closed_ = false;
    std::deque<std::shared_ptr<Waiter>> waiters_;
};

}  // namespace swarm::net::detail
