#include "http/http_server.hpp"

#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/stream_file.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "dispatcher/sse_chat_sink.hpp"
#include "http/chat_protocol.hpp"
#include "http/static_files.hpp"
#include "loop/event.hpp"
#include "net/endpoint.hpp"
#include "net/http_server.hpp"
#include "net/http_types.hpp"
#include "net/interfaces.hpp"
#include "net/rate_limiter.hpp"

namespace asio = boost::asio;
namespace snet = swarm::net;

namespace swarm::initiator::http {
namespace {

constexpr std::size_t kJoinBurst = 5;
constexpr std::chrono::milliseconds kJoinRefill{500};
constexpr std::size_t kHeartbeatBurst = 20;
constexpr std::chrono::milliseconds kHeartbeatRefill{100};
constexpr std::chrono::seconds kHttpEventTimeout{3};
constexpr std::string_view kProtocolErrorBody = R"({"error":{"code":"protocol_error"}})";

struct DispatchWaiter {
    explicit DispatchWaiter(asio::io_context& io) : timer(io) { timer.expires_after(kHttpEventTimeout); }
    asio::steady_timer timer;
    std::optional<HttpResponse> response;
};

template <typename RequestEvent>
asio::awaitable<HttpResponse> dispatch_http_event(EventLoop& loop, RequestEvent event) {
    auto waiter = std::make_shared<DispatchWaiter>(loop.ioc());
    event.reply = [waiter](HttpResponse response) {
        waiter->response = std::move(response);
        waiter->timer.cancel();
    };
    loop.post(std::move(event));

    boost::system::error_code ec;
    co_await waiter->timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    if (!waiter->response.has_value()) {
        co_return HttpResponse{
            .status = 503,
            .content_type = "application/json",
            .headers = {},
            .body = R"({"error":{"code":"cancelled"}})",
        };
    }
    co_return std::move(*waiter->response);
}

[[nodiscard]] snet::Response make_net_response(HttpResponse response) {
    snet::Response result;
    result.status = static_cast<std::uint16_t>(response.status);
    if (!response.content_type.empty()) {
        result.headers.set("Content-Type", response.content_type);
    }
    for (const auto& [name, value] : response.headers) {
        result.headers.set(name, value);
    }
    result.body = std::move(response.body);
    return result;
}

[[nodiscard]] HttpResponse rate_limited_response() {
    HttpResponse response;
    response.status = 429;
    response.content_type = "application/json";
    response.headers.emplace_back("Retry-After", "1");
    response.body = std::string{kProtocolErrorBody};
    return response;
}

asio::awaitable<void> send_response(snet::ResponseWriter& writer, HttpResponse response) {
    co_await writer.send(make_net_response(std::move(response)));
}

[[nodiscard]] std::string path_param(const snet::Request& request, std::string_view name) {
    const auto it = request.params.find(std::string{name});
    return it == request.params.end() ? std::string{} : it->second;
}

asio::awaitable<void> handle_join(EventLoop& loop, snet::RateLimiter& limiter, const snet::Request& request,
                                  snet::ResponseWriter& writer) {
    if (!limiter.try_acquire(request.remote.host)) {
        co_await send_response(writer, rate_limited_response());
        co_return;
    }
    auto response =
        co_await dispatch_http_event(loop, HttpAgentJoinRequest{
                                               .body = std::string{request.body},
                                               .protocol_version = std::string{request.header("X-Protocol-Version")},
                                               .content_type = std::string{request.header("Content-Type")},
                                               .reply = {},
                                           });
    co_await send_response(writer, std::move(response));
}

asio::awaitable<void> handle_heartbeat(EventLoop& loop, snet::RateLimiter& limiter, const snet::Request& request,
                                       snet::ResponseWriter& writer) {
    if (!limiter.try_acquire(request.remote.host)) {
        co_await send_response(writer, rate_limited_response());
        co_return;
    }
    auto response =
        co_await dispatch_http_event(loop, HttpAgentHeartbeatRequest{
                                               .body = std::string{request.body},
                                               .authorization = std::string{request.header("Authorization")},
                                               .protocol_version = std::string{request.header("X-Protocol-Version")},
                                               .content_type = std::string{request.header("Content-Type")},
                                               .reply = {},
                                           });
    co_await send_response(writer, std::move(response));
}

asio::awaitable<void> handle_leave(EventLoop& loop, const snet::Request& request, snet::ResponseWriter& writer) {
    auto response =
        co_await dispatch_http_event(loop, HttpAgentLeaveRequest{
                                               .body = std::string{request.body},
                                               .protocol_version = std::string{request.header("X-Protocol-Version")},
                                               .content_type = std::string{request.header("Content-Type")},
                                               .reply = {},
                                           });
    co_await send_response(writer, std::move(response));
}

asio::awaitable<void> handle_state(EventLoop& loop, snet::ResponseWriter& writer) {
    auto response = co_await dispatch_http_event(loop, HttpGetStateRequest{.reply = {}});
    co_await send_response(writer, std::move(response));
}

asio::awaitable<void> handle_chat_submit(EventLoop& loop, const snet::Request& request, snet::ResponseWriter& writer) {
    if (!is_json_content_type(request.header("Content-Type"))) {
        co_await send_response(writer, make_error_response(415, "protocol_error"));
        co_return;
    }
    auto response = co_await dispatch_http_event(loop, HttpChatSubmitRequest{
                                                           .body = std::string{request.body},
                                                           .reply = {},
                                                       });
    co_await send_response(writer, std::move(response));
}

asio::awaitable<void> handle_chat_cancel(EventLoop& loop, const snet::Request& request, snet::ResponseWriter& writer) {
    auto response = co_await dispatch_http_event(loop, HttpChatCancelRequest{
                                                           .request_id_text = path_param(request, "request_id"),
                                                           .reply = {},
                                                       });
    co_await send_response(writer, std::move(response));
}

asio::awaitable<void> handle_context_estimate(EventLoop& loop, const snet::Request& request,
                                              snet::ResponseWriter& writer) {
    if (!is_json_content_type(request.header("Content-Type"))) {
        co_await send_response(writer, make_error_response(415, "protocol_error"));
        co_return;
    }
    auto response = co_await dispatch_http_event(loop, HttpContextEstimateRequest{
                                                           .body = std::string{request.body},
                                                           .reply = {},
                                                       });
    co_await send_response(writer, std::move(response));
}

asio::awaitable<void> handle_chat_events(EventLoop& loop, std::shared_ptr<std::uint64_t> next_attach_epoch,
                                         const snet::Request& request, snet::ResponseWriter& writer) {
    const auto request_id = path_param(request, "request_id");
    auto precheck = co_await dispatch_http_event(loop, HttpChatEventsPrecheckRequest{
                                                           .request_id_text = request_id,
                                                           .reply = {},
                                                       });
    if (precheck.status != 200) {
        co_await send_response(writer, std::move(precheck));
        co_return;
    }

    const auto epoch = ++(*next_attach_epoch);
    snet::SseOptions options;
    options.ping_interval = std::chrono::seconds{10};
    options.retry_ms = 3000;
    auto* loop_ptr = &loop;
    options.on_disconnect = [loop_ptr, request_id, epoch]() {
        HttpChatStreamDisconnected event;
        event.request_id_text = request_id;
        event.attach_epoch = epoch;
        loop_ptr->post(std::move(event));
    };

    std::shared_ptr<snet::SseStream> stream;
    bool start_failed = false;
    try {
        stream = co_await writer.start_sse(std::move(options));
    } catch (...) {
        start_failed = true;
    }
    if (start_failed) {
        co_await send_response(writer, make_error_response(503, "protocol_error"));
        co_return;
    }

    auto sink = std::make_shared<dispatcher::SseChatSink>(loop.ioc(), stream);
    auto attach = co_await dispatch_http_event(loop, HttpChatAttachRequest{
                                                         .request_id_text = request_id,
                                                         .sink = sink,
                                                         .attach_epoch = epoch,
                                                         .reply = {},
                                                     });
    if (attach.status != 200) {
        // The stream headers are already sent; close the stream so the client
        // sees an ended event stream after the race.
        sink->close();
    }
    co_return;
}

[[nodiscard]] std::string cache_control_for(std::string_view request_path, const std::filesystem::path& file_path) {
    if (file_path.filename() == "index.html") {
        return "no-cache";
    }
    if (request_path.starts_with("/assets/")) {
        return "public, max-age=31536000, immutable";
    }
    return "no-cache";
}

[[nodiscard]] bool is_reserved_api_path(std::string_view path) {
    return path == "/api" || path.starts_with("/api/") || path == "/agent" || path.starts_with("/agent/");
}

asio::awaitable<void> handle_static(EventLoop& loop, const std::shared_ptr<StaticFiles>& files,
                                    const snet::Request& request, snet::ResponseWriter& writer) {
    if (is_reserved_api_path(request.path) || !files || !files->available()) {
        co_await send_response(writer, make_error_response(404, "protocol_error"));
        co_return;
    }
    const auto path = files->resolve(request.path);
    if (!path.has_value()) {
        co_await send_response(writer, make_error_response(404, "protocol_error"));
        co_return;
    }

    boost::system::error_code ec;
    asio::stream_file file(loop.ioc());
    file.open(path->string(), asio::stream_file::read_only, ec);
    if (ec) {
        co_await send_response(writer, make_error_response(404, "protocol_error"));
        co_return;
    }
    const auto size = file.size(ec);
    if (ec) {
        boost::system::error_code ignored;
        file.close(ignored);
        co_await send_response(writer, make_error_response(404, "protocol_error"));
        co_return;
    }
    if (size > kMaxStaticFileBytes) {
        boost::system::error_code ignored;
        file.close(ignored);
        co_await send_response(writer, make_error_response(413, "protocol_error"));
        co_return;
    }

    std::string body(static_cast<std::size_t>(size), '\0');
    std::size_t offset = 0;
    while (offset < body.size()) {
        const auto read = co_await file.async_read_some(asio::buffer(body.data() + offset, body.size() - offset),
                                                        asio::redirect_error(asio::use_awaitable, ec));
        if (ec) {
            break;
        }
        if (read == 0) {
            break;
        }
        offset += read;
    }
    boost::system::error_code close_ec;
    file.close(close_ec);
    if (ec || offset != body.size()) {
        co_await send_response(writer, make_error_response(500, "protocol_error"));
        co_return;
    }

    snet::Response response;
    response.status = 200;
    response.headers.set("Content-Type", std::string{StaticFiles::mime_type(*path)});
    response.headers.set("X-Content-Type-Options", "nosniff");
    response.headers.set("Cache-Control", cache_control_for(request.path, *path));
    response.body = std::move(body);
    co_await writer.send(std::move(response));
}

}  // namespace

[[nodiscard]] std::string bind_host_for_port(int port) {
    if (port == 0) {
        return "127.0.0.1";  // ephemeral ports are used by tests
    }
    const auto lan = snet::detect_lan_address();
    return lan ? lan->to_string() : std::string{"127.0.0.1"};
}

struct HttpServer::Impl {
    Impl(EventLoop& loop, int port, StaticOptions static_options)
        : bind_host(bind_host_for_port(port)),
          server(loop.ioc(),
                 snet::ServerConfig{
                     .bind = snet::Endpoint{bind_host, static_cast<std::uint16_t>(port)},
                 }),
          join_limiter(std::make_shared<snet::RateLimiter>(
              snet::RateLimitRule{.burst = kJoinBurst, .refill_interval = kJoinRefill})),
          heartbeat_limiter(std::make_shared<snet::RateLimiter>(
              snet::RateLimitRule{.burst = kHeartbeatBurst, .refill_interval = kHeartbeatRefill})),
          static_files(std::make_shared<StaticFiles>(static_options)),
          next_attach_epoch(std::make_shared<std::uint64_t>(0)) {
        if (!static_options.root.empty() && (!static_files->available() || !static_files->has_index())) {
            static bool warned = false;
            if (!warned) {
                warned = true;
                std::clog << "[http] UI static root is unavailable: " << static_options.root.string() << '\n';
            }
        }
        // Capture the EventLoop pointer and shared state, not `this`:
        // HttpServer may be destroyed before all session coroutines drain.
        auto* loop_ptr = &loop;
        server.post("/agent/v1/join",
                    [loop_ptr, limiter = join_limiter](const snet::Request& request, snet::ResponseWriter& writer)
                        -> asio::awaitable<void> { co_await handle_join(*loop_ptr, *limiter, request, writer); });
        server.post("/agent/v1/heartbeat",
                    [loop_ptr, limiter = heartbeat_limiter](const snet::Request& request, snet::ResponseWriter& writer)
                        -> asio::awaitable<void> { co_await handle_heartbeat(*loop_ptr, *limiter, request, writer); });
        server.post("/agent/v1/leave",
                    [loop_ptr](const snet::Request& request, snet::ResponseWriter& writer) -> asio::awaitable<void> {
                        co_await handle_leave(*loop_ptr, request, writer);
                    });

        server.get("/api/v1/state",
                   [loop_ptr](const snet::Request&, snet::ResponseWriter& writer) -> asio::awaitable<void> {
                       co_await handle_state(*loop_ptr, writer);
                   });
        server.post("/api/v1/chat",
                    [loop_ptr](const snet::Request& request, snet::ResponseWriter& writer) -> asio::awaitable<void> {
                        co_await handle_chat_submit(*loop_ptr, request, writer);
                    });
        server.post("/api/v1/chat/{request_id}/cancel",
                    [loop_ptr](const snet::Request& request, snet::ResponseWriter& writer) -> asio::awaitable<void> {
                        co_await handle_chat_cancel(*loop_ptr, request, writer);
                    });
        server.post("/api/v1/context/estimate",
                    [loop_ptr](const snet::Request& request, snet::ResponseWriter& writer) -> asio::awaitable<void> {
                        co_await handle_context_estimate(*loop_ptr, request, writer);
                    });
        server.get("/api/v1/chat/{request_id}/events",
                   [loop_ptr, epoch = next_attach_epoch](const snet::Request& request, snet::ResponseWriter& writer)
                       -> asio::awaitable<void> { co_await handle_chat_events(*loop_ptr, epoch, request, writer); });

        const auto files = static_files;
        const auto static_handler = [loop_ptr, files](const snet::Request& request,
                                                      snet::ResponseWriter& writer) -> asio::awaitable<void> {
            co_await handle_static(*loop_ptr, files, request, writer);
        };
        server.get("/", static_handler);
        server.get("/index.html", static_handler);
        for (int depth = 1; depth <= 31; ++depth) {
            std::string pattern = "/assets";
            for (int index = 1; index <= depth; ++index) {
                pattern += "/{s" + std::to_string(index) + "}";
            }
            server.get(pattern, static_handler);
        }
    }

    std::string bind_host;
    snet::HttpServer server;
    std::shared_ptr<snet::RateLimiter> join_limiter;
    std::shared_ptr<snet::RateLimiter> heartbeat_limiter;
    std::shared_ptr<StaticFiles> static_files;
    std::shared_ptr<std::uint64_t> next_attach_epoch;
    int bound_port = 0;
    std::string address;
};

HttpServer::HttpServer(EventLoop& loop, int port, StaticOptions static_options)
    : impl_(std::make_shared<Impl>(loop, port, std::move(static_options))) {}

bool HttpServer::bind() {
    try {
        impl_->server.bind();
    } catch (const std::system_error&) {
        // Covers NetErrc::address_in_use (ФТ-1 п.5.3) and any other bind-time
        // system error; the caller prints the port-busy message.
        return false;
    }
    impl_->server.start();

    const auto endpoint = impl_->server.local_endpoint();
    impl_->bound_port = static_cast<int>(endpoint.port);
    impl_->address = impl_->bind_host + ":" + std::to_string(impl_->bound_port);
    return true;
}

const std::string& HttpServer::address() const { return impl_->address; }

int HttpServer::port() const { return impl_->bound_port; }

}  // namespace swarm::initiator::http
