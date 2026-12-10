#include "http_server.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include "loop/event.hpp"
#include "net/endpoint.hpp"
#include "net/http_types.hpp"
#include "net/interfaces.hpp"

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = boost::asio::ip::tcp;

namespace swarm::initiator {
namespace {

// Waiter bridges a coroutine handler and the event-loop dispatcher.
//
// The handler posts an Event carrying a reply callback that fills `response`
// and cancels `timer`. The handler suspends on the timer; when the dispatcher
// runs (next io_context tick on the same thread) it invokes the callback,
// cancels the timer, and the coroutine resumes with the response ready.
//
// This keeps the "HTTP handlers only post events; dispatcher mutates state"
// invariant intact even though both pieces run on the same io thread.
struct DispatchWaiter {
    explicit DispatchWaiter(boost::asio::io_context& io) : timer(io) {
        timer.expires_at(std::chrono::steady_clock::time_point::max());
    }
    boost::asio::steady_timer timer;
    std::optional<HttpResponse> response;
};

template <typename RequestEvent>
boost::asio::awaitable<HttpResponse> dispatch_http_event(EventLoop& loop, std::string body) {
    auto waiter = std::make_shared<DispatchWaiter>(loop.ioc());
    RequestEvent event;
    event.body = std::move(body);
    event.reply = [waiter](HttpResponse response) {
        waiter->response = std::move(response);
        waiter->timer.cancel();
    };
    loop.post(std::move(event));

    boost::system::error_code ec;
    co_await waiter->timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
    if (!waiter->response.has_value()) {
        // Loop stopped before the dispatcher replied (e.g. shutdown).
        co_return HttpResponse{
            .status = 503,
            .content_type = "application/json",
            .body = R"({"error":{"code":"cancelled"}})",
        };
    }
    co_return std::move(*waiter->response);
}

boost::asio::awaitable<void> handle_join(EventLoop& loop, const net::Request& request, net::ResponseWriter& writer) {
    auto response = co_await dispatch_http_event<HttpJoinRequest>(loop, std::string{request.body});
    co_await writer.send(net::Response::json(std::move(response.body), static_cast<std::uint16_t>(response.status)));
}

boost::asio::awaitable<void> handle_heartbeat(EventLoop& loop, const net::Request& request,
                                              net::ResponseWriter& writer) {
    auto response = co_await dispatch_http_event<HttpHeartbeatRequest>(loop, std::string{request.body});
    co_await writer.send(net::Response::json(std::move(response.body), static_cast<std::uint16_t>(response.status)));
}

}  // namespace

HttpServer::HttpServer(EventLoop& loop, int port)
    : loop_(loop),
      server_(loop.ioc(),
              net::ServerConfig{
                  .bind = net::Endpoint{"0.0.0.0", static_cast<std::uint16_t>(port)},
              }),
      requested_port_(port) {
    // Capture the EventLoop pointer, not `this`: HttpServer may be destroyed
    // before all session coroutines drain (they abort on io_context::stop).
    server_.post(
        "/agent/v1/join",
        [loop_ptr = &loop_](const net::Request& request, net::ResponseWriter& writer) -> boost::asio::awaitable<void> {
            co_await handle_join(*loop_ptr, request, writer);
        });
    server_.post(
        "/agent/v1/heartbeat",
        [loop_ptr = &loop_](const net::Request& request, net::ResponseWriter& writer) -> boost::asio::awaitable<void> {
            co_await handle_heartbeat(*loop_ptr, request, writer);
        });
}

bool HttpServer::bind() {
    try {
        server_.bind();
    } catch (const std::system_error&) {
        // Covers NetErrc::address_in_use (ФТ-1 п.5.3) and any other bind-time
        // system error; the caller prints the port-busy message.
        return false;
    }
    server_.start();

    const auto endpoint = server_.local_endpoint();
    bound_port_ = static_cast<int>(endpoint.port);
    const auto lan = net::detect_lan_address();
    address_ = (lan ? lan->to_string() : std::string{"127.0.0.1"}) + ":" + std::to_string(bound_port_);
    return true;
}

}  // namespace swarm::initiator