#include "dispatcher/sse_chat_sink.hpp"

#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <string>
#include <utility>

namespace swarm::initiator::dispatcher {

SseChatSink::SseChatSink(boost::asio::io_context& io, std::shared_ptr<net::SseStream> stream)
    : io_(io), stream_(std::move(stream)) {}

bool SseChatSink::send(const ChatEvent& event) {
    if (!stream_) {
        return false;
    }
    return stream_->send_event(net::SseEvent{
        .id = std::to_string(event.id),
        .event = event.event,
        .data = event.data,
    });
}

void SseChatSink::close() {
    if (closing_ || !stream_) {
        return;
    }
    closing_ = true;
    auto stream = stream_;
    boost::asio::co_spawn(
        io_, [stream]() -> boost::asio::awaitable<void> { co_await stream->close(); }, boost::asio::detached);
}

}  // namespace swarm::initiator::dispatcher
