#pragma once  // NOLINT(llvm-header-guard)

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <functional>

#include "loop/event.hpp"

namespace swarm::initiator {
// Wrapper around boost::asio::io_context
// Single-threaded execution context. io_context IS the event loop.
// All state mutation happens inside Dispatcher, which runs on the thread that
// calls run(). HTTP sessions, timers and signals only post() events.
class EventLoop {
   public:
    using Dispatcher = std::function<void(const Event&)>;

    explicit EventLoop(Dispatcher dispatcher)
        : ioc_(1), work_guard_(boost::asio::make_work_guard(ioc_)), dispatcher_(std::move(dispatcher)) {}

    ~EventLoop() = default;

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;
    EventLoop(EventLoop&&) = delete;
    EventLoop& operator=(EventLoop&&) = delete;

    // Thread-safe. Defers dispatch to the next io_context iteration.
    void post(Event event) {
        boost::asio::post(ioc_, [this, e = std::move(event)]() mutable { dispatcher_(e); });
    }

    // Blocks until stop(). Must be called from exactly one thread.
    void run() { ioc_.run(); }

    // Thread-safe. Wakes run() and makes it return.
    void stop() {
        work_guard_.reset();
        ioc_.stop();
    }

    // For components (HTTP acceptor, timers) that need to register async ops.
    boost::asio::io_context& ioc() { return ioc_; }

   private:
    boost::asio::io_context ioc_;
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work_guard_;
    Dispatcher dispatcher_;
};

}  // namespace swarm::initiator