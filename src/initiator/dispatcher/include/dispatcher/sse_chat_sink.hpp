#pragma once

#include <boost/asio/io_context.hpp>
#include <cstdint>
#include <memory>

#include "dispatcher/chat_event.hpp"
#include "net/sse_stream.hpp"

namespace swarm::initiator::dispatcher {

// Adapts ChatEvent to net::SseStream. The stream is created by the HTTP layer,
// which also owns on_disconnect and posts ChatStreamDisconnected to EventLoop.
class SseChatSink final : public ChatEventSink {
   public:
    SseChatSink(boost::asio::io_context& io, std::shared_ptr<net::SseStream> stream);
    ~SseChatSink() override = default;

    SseChatSink(const SseChatSink&) = delete;
    SseChatSink& operator=(const SseChatSink&) = delete;
    SseChatSink(SseChatSink&&) = delete;
    SseChatSink& operator=(SseChatSink&&) = delete;

    [[nodiscard]] bool send(const ChatEvent& event) override;
    void close() override;

   private:
    boost::asio::io_context& io_;
    std::shared_ptr<net::SseStream> stream_;
    bool closing_ = false;
};

}  // namespace swarm::initiator::dispatcher
