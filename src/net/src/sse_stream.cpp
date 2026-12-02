#include "net/sse_stream.hpp"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <deque>
#include <string>
#include <utility>

#include "net/error.hpp"

namespace swarm::net {

struct SseStream::Impl : std::enable_shared_from_this<SseStream::Impl> {
    Impl(boost::asio::io_context& io_context, SseOptions stream_options, WriteFn writer, WriteFn raw_writer,
         AbortFn abort_callback)
        : io(io_context),
          options(std::move(stream_options)),
          write(std::move(writer)),
          raw_write(std::move(raw_writer)),
          abort_transport(std::move(abort_callback)),
          wakeup(io_context),
          done(io_context),
          ping(io_context) {
        wakeup.expires_at(std::chrono::steady_clock::time_point::max());
        done.expires_at(std::chrono::steady_clock::time_point::max());
    }

    bool enqueue(std::string frame, bool is_event);
    bool is_queue_full(std::size_t frame_size) const;
    void start_ping();
    boost::asio::awaitable<void> run();
    boost::asio::awaitable<void> ping_loop();
    void finish();
    void disconnect_once();

    boost::asio::io_context& io;
    SseOptions options;
    WriteFn write;
    WriteFn raw_write;
    AbortFn abort_transport;
    boost::asio::steady_timer wakeup;
    boost::asio::steady_timer done;
    boost::asio::steady_timer ping;
    std::deque<std::string> queue;
    std::size_t queued_bytes = 0;
    bool closed = false;
    bool close_requested = false;
    bool disconnect_notified = false;
};

bool SseStream::Impl::is_queue_full(std::size_t frame_size) const {
    return queue.size() >= options.max_queued_events ||
           static_cast<types::Bytes>(queued_bytes) + static_cast<types::Bytes>(frame_size) > options.max_queued_bytes;
}

bool SseStream::Impl::enqueue(std::string frame, bool is_event) {
    if (closed) {
        return false;
    }
    if (is_event && is_queue_full(frame.size())) {
        return false;
    }
    queued_bytes += frame.size();
    queue.push_back(std::move(frame));
    wakeup.cancel();
    return true;
}

void SseStream::Impl::start_ping() {
    boost::asio::co_spawn(
        io, [self = shared_from_this()]() -> boost::asio::awaitable<void> { co_await self->ping_loop(); },
        boost::asio::detached);
}

boost::asio::awaitable<void> SseStream::Impl::ping_loop() {
    while (!closed) {
        ping.expires_after(options.ping_interval);
        boost::system::error_code ec;
        co_await ping.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        if (closed) {
            co_return;
        }
        if (!enqueue(encode_comment("ping"), false)) {
            disconnect_once();
            co_return;
        }
    }
}

boost::asio::awaitable<void> SseStream::Impl::run() {
    try {
        const std::string retry = "retry: " + std::to_string(options.retry_ms) + "\n\n";
        co_await write(retry);
        start_ping();

        while (true) {
            if (closed) {
                break;
            }
            if (queue.empty()) {
                if (close_requested) {
                    break;
                }
                wakeup.expires_at(std::chrono::steady_clock::time_point::max());
                boost::system::error_code ec;
                co_await wakeup.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
                continue;
            }

            std::string frame = std::move(queue.front());
            queue.pop_front();
            queued_bytes -= frame.size();
            co_await write(frame);
        }

        if (close_requested && !closed) {
            co_await raw_write(std::string_view{"0\r\n\r\n"});
        }
    } catch (...) {
        disconnect_once();
    }
    finish();
}

void SseStream::Impl::finish() {
    closed = true;
    wakeup.cancel();
    ping.cancel();
    done.cancel();
}

void SseStream::Impl::disconnect_once() {
    if (!disconnect_notified) {
        disconnect_notified = true;
        if (options.on_disconnect) {
            options.on_disconnect();
        }
    }
    if (!closed) {
        closed = true;
        wakeup.cancel();
        ping.cancel();
        if (abort_transport) {
            abort_transport();
        }
        done.cancel();
    }
}

std::shared_ptr<SseStream> SseStream::create(boost::asio::io_context& io, SseOptions options, WriteFn write,
                                             WriteFn raw_write, AbortFn abort_transport) {
    auto impl = std::make_shared<Impl>(io, std::move(options), std::move(write), std::move(raw_write),
                                       std::move(abort_transport));
    auto stream = std::shared_ptr<SseStream>(new SseStream(impl));
    boost::asio::co_spawn(
        io, [impl]() -> boost::asio::awaitable<void> { co_await impl->run(); }, boost::asio::detached);
    return stream;
}

bool SseStream::send_event(const SseEvent& event) {
    if (impl_->closed) {
        return false;
    }
    std::string frame;
    const auto ec = encode_event(event, frame, impl_->options.limits);
    if (ec) {
        impl_->disconnect_once();
        return false;
    }
    if (!impl_->enqueue(std::move(frame), true)) {
        impl_->disconnect_once();
        return false;
    }
    return true;
}

bool SseStream::send_comment(std::string_view text) {
    if (impl_->closed) {
        return false;
    }
    return impl_->enqueue(encode_comment(text), false);
}

boost::asio::awaitable<void> SseStream::close() {
    if (impl_->closed || impl_->close_requested) {
        co_await wait_closed();
        co_return;
    }
    impl_->close_requested = true;
    impl_->wakeup.cancel();
    co_await wait_closed();
}

boost::asio::awaitable<void> SseStream::wait_closed() {
    if (impl_->closed) {
        co_return;
    }
    boost::system::error_code ec;
    co_await impl_->done.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
}

void SseStream::notify_disconnect() { impl_->disconnect_once(); }

void SseStream::abort() {
    if (impl_->closed) {
        return;
    }
    impl_->closed = true;
    impl_->wakeup.cancel();
    impl_->ping.cancel();
    if (impl_->abort_transport) {
        impl_->abort_transport();
    }
    impl_->done.cancel();
}

bool SseStream::closed() const { return impl_->closed; }

}  // namespace swarm::net
