#pragma once

#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>

#include "net/sse.hpp"

namespace swarm::net {

struct SseOptions {
    std::chrono::milliseconds ping_interval{10'000};
    std::chrono::milliseconds write_timeout{15'000};
    std::uint32_t retry_ms{3'000};
    types::Bytes max_queued_bytes{256ULL * 1024ULL};
    std::size_t max_queued_events{1024};
    SseLimits limits{};
    std::function<void()> on_disconnect;
};

// Server-side SSE stream. Frames are serialized through one writer; the
// transport is provided by the HTTP session as two callbacks.
class SseStream {
   public:
    using WriteFn = std::function<boost::asio::awaitable<void>(std::string_view)>;
    using AbortFn = std::function<void()>;

    struct Transport {
        WriteFn write;
        WriteFn raw_write;
        AbortFn abort;
    };

    SseStream(const SseStream&) = delete;
    SseStream& operator=(const SseStream&) = delete;
    SseStream(SseStream&& other) = delete;
    SseStream& operator=(SseStream&& other) = delete;
    ~SseStream() = default;

    [[nodiscard]] static std::shared_ptr<SseStream> create(boost::asio::io_context& io, SseOptions options,
                                                           Transport transport);

    [[nodiscard]] bool send_event(const SseEvent& event);
    [[nodiscard]] bool send_comment(std::string_view text);
    [[nodiscard]] boost::asio::awaitable<void> close();
    [[nodiscard]] boost::asio::awaitable<void> wait_closed();
    void notify_disconnect();
    void abort();
    [[nodiscard]] bool closed() const;

   private:
    struct Impl;
    explicit SseStream(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
    std::shared_ptr<Impl> impl_;
};

}  // namespace swarm::net
