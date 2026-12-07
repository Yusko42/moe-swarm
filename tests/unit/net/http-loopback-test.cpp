#include <gtest/gtest.h>

#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <chrono>
#include <exception>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include "net/error.hpp"
#include "net/http_client.hpp"
#include "net/http_server.hpp"

namespace {

using namespace std::chrono_literals;
using swarm::net::ClientConfig;
using swarm::net::HttpClient;
using swarm::net::HttpMethod;
using swarm::net::HttpServer;
using swarm::net::Request;
using swarm::net::Response;
using swarm::net::ResponseWriter;
using swarm::net::ServerConfig;
using swarm::net::SseOptions;

class RawHttpServer {
   public:
    RawHttpServer(boost::asio::io_context& io, std::string response)
        : io_(io), acceptor_(io, boost::asio::ip::tcp::v4()), response_(std::move(response)) {
        boost::system::error_code ec;
        acceptor_.set_option(boost::asio::socket_base::reuse_address{true}, ec);
        const boost::asio::ip::tcp::endpoint endpoint{boost::asio::ip::address_v4::loopback(), 0};
        acceptor_.bind(endpoint, ec);
        acceptor_.listen(1, ec);
    }

    ~RawHttpServer() { stop(); }

    RawHttpServer(const RawHttpServer&) = delete;
    RawHttpServer& operator=(const RawHttpServer&) = delete;

    void start() {
        boost::asio::co_spawn(
            io_, [this]() -> boost::asio::awaitable<void> { co_await serve(); }, boost::asio::detached);
    }

    void stop() {
        boost::system::error_code ec;
        acceptor_.close(ec);
    }

    [[nodiscard]] swarm::net::Endpoint endpoint() const {
        boost::system::error_code ec;
        const auto local = acceptor_.local_endpoint(ec);
        return swarm::net::Endpoint{local.address().to_string(), local.port()};
    }

   private:
    boost::asio::awaitable<void> serve() {
        while (acceptor_.is_open()) {
            boost::system::error_code ec;
            auto socket = co_await acceptor_.async_accept(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
            if (ec) {
                co_return;
            }

            boost::beast::flat_buffer buffer;
            boost::beast::http::request_parser<boost::beast::http::string_body> parser;
            co_await boost::beast::http::async_read(socket, buffer, parser,
                                                    boost::asio::redirect_error(boost::asio::use_awaitable, ec));
            if (!ec) {
                co_await boost::asio::async_write(socket, boost::asio::buffer(response_),
                                                  boost::asio::redirect_error(boost::asio::use_awaitable, ec));
            }

            boost::system::error_code ignored;
            socket.shutdown(boost::asio::ip::tcp::socket::shutdown_both, ignored);
            socket.close(ignored);
        }
    }

    boost::asio::io_context& io_;
    boost::asio::ip::tcp::acceptor acceptor_;
    std::string response_;
};

TEST(HttpLoopback, ServesBufferedResponseAndSseStream) {
    boost::asio::io_context io;

    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    HttpServer server{io, config};

    server.get("/ping", [](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        co_await writer.send(Response::text("pong"));
    });

    server.get("/events", [](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        SseOptions options;
        options.ping_interval = 20ms;
        auto stream = co_await writer.start_sse(options);
        (void)stream->send_event(swarm::net::SseEvent{"1", "token", "hello", std::nullopt});
        co_await stream->close();
    });

    server.bind();
    server.start();
    const auto endpoint = server.local_endpoint();

    HttpClient client{io, ClientConfig{}};
    std::exception_ptr failure;
    bool completed = false;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            Request request;
            request.method = HttpMethod::Get;
            request.path = "/ping";
            const auto response = co_await client.request(endpoint, request);
            EXPECT_EQ(response.status, 200);
            EXPECT_EQ(response.body, "pong");

            request.path = "/events";
            auto stream = co_await client.stream(endpoint, request);
            EXPECT_EQ(stream.head().status, 200);
            std::string body;
            while (auto chunk = co_await stream.read_chunk()) {
                body.append(*chunk);
            }
            EXPECT_NE(body.find("event: token"), std::string::npos);
            EXPECT_NE(body.find("data: hello"), std::string::npos);
            stream.close();

            co_await server.stop();
            EXPECT_EQ(server.stats().active_connections, 0U);
            client.close_all();
            completed = true;
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();

    ASSERT_FALSE(failure) << (failure ? "coroutine failed" : "");
    EXPECT_TRUE(completed);
}

TEST(HttpLoopback, KeepAliveAndErrorStatuses) {
    boost::asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    HttpServer server{io, config};
    server.get("/ping", [](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        co_await writer.send(Response::text("pong"));
    });
    server.get("/chunks", [](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        co_await writer.start_chunked(200, {});
        co_await writer.write_chunk("abc");
        co_await writer.write_chunk("def");
        co_await writer.end_chunked();
    });

    server.bind();
    server.start();
    const auto endpoint = server.local_endpoint();
    HttpClient client{io};

    std::exception_ptr failure;
    std::string failure_message;
    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            try {
                Request request;
                request.method = HttpMethod::Get;
                request.path = "/ping";

                const auto first = co_await client.request(endpoint, request);
                const auto second = co_await client.request(endpoint, request);
                EXPECT_EQ(first.status, 200);
                EXPECT_EQ(second.status, 200);
                EXPECT_EQ(client.stats().active_connections, 1U);  // reused keep-alive connection

                request.path = "/chunks";
                const auto chunks = co_await client.request(endpoint, request);
                EXPECT_EQ(chunks.status, 200);
                EXPECT_EQ(chunks.body, "abcdef");

                Request body_limited;
                body_limited.method = HttpMethod::Post;
                body_limited.path = "/ping";
                body_limited.body.assign(std::size_t{1024} * 1024U + 1U, 'x');
                const auto too_large = co_await client.request(endpoint, body_limited);
                EXPECT_EQ(too_large.status, 413);

                Request header_limited;
                header_limited.method = HttpMethod::Get;
                header_limited.path = "/ping";
                header_limited.headers.set("X-Big", std::string(std::size_t{20} * 1024U, 'a'));
                const auto too_many_headers = co_await client.request(endpoint, header_limited);
                EXPECT_EQ(too_many_headers.status, 431);

                request.path = "/missing";
                const auto missing = co_await client.request(endpoint, request);
                EXPECT_EQ(missing.status, 404);

                request.path = "/ping";
                request.method = HttpMethod::Post;
                const auto method = co_await client.request(endpoint, request);
                EXPECT_EQ(method.status, 405);
                EXPECT_EQ(method.headers.get("Allow").value_or(""), "GET");
            } catch (const std::exception& error) {
                failure = std::current_exception();
                failure_message = error.what();
            } catch (...) {
                failure = std::current_exception();
                failure_message = "unknown exception";
            }
            co_await server.stop();
            client.close_all();
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure) << failure_message;
}

TEST(HttpLoopback, SsePingFramesAreDelivered) {
    boost::asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    HttpServer server{io, config};
    server.get("/events", [&io](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        SseOptions options;
        options.ping_interval = 5ms;
        auto stream = co_await writer.start_sse(options);
        (void)stream->send_event(swarm::net::SseEvent{"1", "token", "hello", std::nullopt});
        boost::asio::steady_timer timer{io, 25ms};
        co_await timer.async_wait(boost::asio::use_awaitable);
        co_await stream->close();
    });

    server.bind();
    server.start();
    const auto endpoint = server.local_endpoint();
    HttpClient client{io};
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            Request request;
            request.method = HttpMethod::Get;
            request.path = "/events";
            auto stream = co_await client.stream(endpoint, request);
            std::string body;
            while (auto chunk = co_await stream.read_chunk()) {
                body.append(*chunk);
            }
            EXPECT_NE(body.find(": ping"), std::string::npos);
            EXPECT_NE(body.find("data: hello"), std::string::npos);
            stream.close();
            co_await server.stop();
            client.close_all();
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
}

TEST(HttpLoopback, ClientTimeoutMapsToNetErrc) {
    boost::asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    HttpServer server{io, config};
    server.get("/slow", [&io](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        boost::asio::steady_timer timer{io, 50ms};
        co_await timer.async_wait(boost::asio::use_awaitable);
        try {
            co_await writer.send(Response::text("late"));
        } catch (...) {
            (void)0;
        }
    });

    server.bind();
    server.start();
    const auto endpoint = server.local_endpoint();
    HttpClient client{io};
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            Request request;
            request.method = HttpMethod::Get;
            request.path = "/slow";
            swarm::net::RequestOptions options;
            options.response_timeout = 10ms;
            try {
                (void)co_await client.request(endpoint, request, options);
                ADD_FAILURE() << "expected timeout";
            } catch (const std::system_error& error) {
                EXPECT_EQ(error.code(), swarm::net::make_error_code(swarm::net::NetErrc::timeout));
            }
            co_await server.stop();
            client.close_all();
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
}

TEST(HttpLoopback, ProbeDetectsBusyPort) {
    boost::asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    HttpServer server{io, config};
    server.bind();
    const auto endpoint = server.local_endpoint();

    EXPECT_EQ(swarm::net::probe_listen_port(endpoint),
              swarm::net::make_error_code(swarm::net::NetErrc::address_in_use));
    EXPECT_FALSE(swarm::net::probe_listen_port({"127.0.0.1", 0}));

    server.start();
    const auto stop_server = [&]() -> boost::asio::awaitable<void> { co_await server.stop(); };
    boost::asio::co_spawn(io, stop_server, boost::asio::detached);
    io.run();
}

TEST(HttpLoopback, RequestSkipsContinue) {
    boost::asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    HttpServer server{io, config};
    server.post("/expect", [](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        co_await writer.send(Response::text("ok"));
    });
    server.bind();
    server.start();
    const auto endpoint = server.local_endpoint();
    HttpClient client{io};
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            try {
                Request request;
                request.method = HttpMethod::Post;
                request.path = "/expect";
                request.headers.set("Expect", "100-continue");
                request.headers.set("Content-Type", "text/plain");
                request.body = "payload";

                const auto response = co_await client.request(endpoint, request);
                EXPECT_EQ(response.status, 200);
                EXPECT_EQ(response.body, "ok");
            } catch (...) {
                failure = std::current_exception();
            }
            co_await server.stop();
            client.close_all();
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
}

TEST(HttpLoopback, StreamSkipsContinue) {
    boost::asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    HttpServer server{io, config};
    server.post("/expect", [](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        co_await writer.send(Response::text("ok"));
    });
    server.bind();
    server.start();
    const auto endpoint = server.local_endpoint();
    HttpClient client{io};
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            try {
                Request request;
                request.method = HttpMethod::Post;
                request.path = "/expect";
                request.headers.set("Expect", "100-continue");
                request.headers.set("Content-Type", "text/plain");
                request.body = "payload";

                auto stream = co_await client.stream(endpoint, request);
                EXPECT_EQ(stream.head().status, 200);
                std::string body;
                while (auto chunk = co_await stream.read_chunk()) {
                    body.append(*chunk);
                }
                EXPECT_EQ(body, "ok");
                stream.close();
            } catch (...) {
                failure = std::current_exception();
            }
            co_await server.stop();
            client.close_all();
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
}

TEST(HttpLoopback, RequestSkipsMultipleInterimResponses) {
    boost::asio::io_context io;
    RawHttpServer server{io,
                         "HTTP/1.1 100 Continue\r\n\r\n"
                         "HTTP/1.1 103 Early Hints\r\nLink: </style.css>; rel=preload\r\n\r\n"
                         "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok"};
    server.start();
    HttpClient client{io};
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            try {
                Request request;
                request.method = HttpMethod::Get;
                request.path = "/";
                const auto response = co_await client.request(server.endpoint(), request);
                EXPECT_EQ(response.status, 200);
                EXPECT_EQ(response.body, "ok");
            } catch (...) {
                failure = std::current_exception();
            }
            client.close_all();
            server.stop();
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
}

TEST(HttpLoopback, StreamReturns101AsError) {
    boost::asio::io_context io;
    RawHttpServer server{io,
                         "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\n"
                         "Upgrade: websocket\r\n\r\n"};
    server.start();
    HttpClient client{io};
    bool unsupported = false;
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            try {
                Request request;
                request.method = HttpMethod::Get;
                request.path = "/";
                auto stream = co_await client.stream(server.endpoint(), request);
                (void)stream;
            } catch (const std::system_error& error) {
                unsupported = error.code() == swarm::net::make_error_code(swarm::net::NetErrc::unsupported_version);
            } catch (...) {
                failure = std::current_exception();
            }
            client.close_all();
            server.stop();
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
    EXPECT_TRUE(unsupported);
}

TEST(HttpLoopback, BodyLimitAppliesToFinalResponse) {
    boost::asio::io_context io;
    RawHttpServer server{io,
                         "HTTP/1.1 100 Continue\r\n\r\n"
                         "HTTP/1.1 200 OK\r\nContent-Length: 32\r\nConnection: close\r\n\r\n"
                         "0123456789abcdef0123456789abcdef"};
    server.start();
    ClientConfig config;
    config.max_body_bytes = 16;
    HttpClient client{io, config};
    bool body_limited = false;
    std::string observed = "no exception";
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            try {
                Request request;
                request.method = HttpMethod::Get;
                request.path = "/";
                const auto response = co_await client.request(server.endpoint(), request);
                observed =
                    "status=" + std::to_string(response.status) + " body_size=" + std::to_string(response.body.size());
            } catch (const std::system_error& error) {
                observed = error.code().category().name() + std::string(":") + std::to_string(error.code().value()) +
                           " " + error.code().message();
                body_limited = error.code() == swarm::net::make_error_code(swarm::net::NetErrc::body_too_large);
            } catch (...) {
                failure = std::current_exception();
            }
            client.close_all();
            server.stop();
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
    EXPECT_TRUE(body_limited) << observed;
}

TEST(HttpLoopback, StreamCancelAbortsPendingRead) {
    boost::asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    HttpServer server{io, config};
    server.get("/slow-chunks", [&io](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        co_await writer.start_chunked(200, {});
        boost::asio::steady_timer timer{io, 50ms};
        boost::system::error_code ec;
        co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        try {
            co_await writer.write_chunk("late");
            co_await writer.end_chunked();
        } catch (...) {
            (void)0;
        }
    });
    server.bind();
    server.start();
    const auto endpoint = server.local_endpoint();
    HttpClient client{io};
    bool cancelled = false;
    bool received_chunk = false;
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            try {
                boost::asio::cancellation_signal signal;
                swarm::net::RequestOptions options;
                options.cancel = signal.slot();

                Request request;
                request.method = HttpMethod::Get;
                request.path = "/slow-chunks";
                auto stream = co_await client.stream(endpoint, request, options);
                EXPECT_EQ(stream.head().status, 200);

                boost::asio::steady_timer fire{io, 10ms};
                boost::asio::co_spawn(
                    io,
                    [&]() -> boost::asio::awaitable<void> {
                        co_await fire.async_wait(boost::asio::use_awaitable);
                        signal.emit(boost::asio::cancellation_type::all);
                    },
                    boost::asio::detached);

                try {
                    while (auto chunk = co_await stream.read_chunk()) {
                        (void)chunk;
                        received_chunk = true;
                    }
                } catch (const std::system_error& error) {
                    cancelled = error.code() == swarm::net::make_error_code(swarm::net::NetErrc::cancelled);
                }
                EXPECT_TRUE(cancelled);
                EXPECT_FALSE(received_chunk);
                EXPECT_EQ(client.stats().active_connections, 0U);
            } catch (...) {
                failure = std::current_exception();
            }
            co_await server.stop();
            client.close_all();
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
}

TEST(HttpLoopback, StreamCancelBeforeRead) {
    boost::asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    HttpServer server{io, config};
    server.get("/slow-chunks", [&io](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        co_await writer.start_chunked(200, {});
        boost::asio::steady_timer timer{io, 50ms};
        boost::system::error_code ec;
        co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        try {
            co_await writer.write_chunk("late");
            co_await writer.end_chunked();
        } catch (...) {
            (void)0;
        }
    });
    server.bind();
    server.start();
    const auto endpoint = server.local_endpoint();
    HttpClient client{io};
    bool cancelled = false;
    bool received_chunk = false;
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            try {
                boost::asio::cancellation_signal signal;
                swarm::net::RequestOptions options;
                options.cancel = signal.slot();

                Request request;
                request.method = HttpMethod::Get;
                request.path = "/slow-chunks";
                auto stream = co_await client.stream(endpoint, request, options);
                signal.emit(boost::asio::cancellation_type::all);

                try {
                    while (auto chunk = co_await stream.read_chunk()) {
                        (void)chunk;
                        received_chunk = true;
                    }
                } catch (const std::system_error& error) {
                    cancelled = error.code() == swarm::net::make_error_code(swarm::net::NetErrc::cancelled);
                }
                EXPECT_TRUE(cancelled);
                EXPECT_FALSE(received_chunk);
                EXPECT_EQ(client.stats().active_connections, 0U);
            } catch (...) {
                failure = std::current_exception();
            }
            co_await server.stop();
            client.close_all();
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
}

TEST(HttpLoopback, HandlerExceptionReleasesSseSlot) {
    boost::asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    HttpServer server{io, config};
    server.get("/boom-events", [](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        (void)co_await writer.start_sse({});
        throw std::runtime_error("boom");
    });
    server.bind();
    server.start();
    const auto endpoint = server.local_endpoint();
    HttpClient client{io};
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            try {
                Request request;
                request.method = HttpMethod::Get;
                request.path = "/boom-events";
                auto stream = co_await client.stream(endpoint, request);
                while (auto chunk = co_await stream.read_chunk()) {
                    (void)chunk;
                }
            } catch (...) {
                (void)0;
            }
            co_await server.stop();
            client.close_all();
            EXPECT_EQ(server.stats().active_streams, 0U);
            EXPECT_EQ(server.stats().active_connections, 0U);
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
}

TEST(HttpLoopback, SseSlotIsReusableAfterClose) {
    boost::asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    config.max_event_streams = 1;
    HttpServer server{io, config};
    server.get("/events", [](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        auto stream = co_await writer.start_sse({});
        co_await stream->close();
    });
    server.bind();
    server.start();
    const auto endpoint = server.local_endpoint();
    HttpClient client{io};
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            try {
                Request request;
                request.method = HttpMethod::Get;
                request.path = "/events";
                for (int attempt = 0; attempt < 2; ++attempt) {
                    auto stream = co_await client.stream(endpoint, request);
                    EXPECT_EQ(stream.head().status, 200);
                    while (auto chunk = co_await stream.read_chunk()) {
                        (void)chunk;
                    }
                    stream.close();
                    boost::asio::steady_timer pause{io, 10ms};
                    co_await pause.async_wait(boost::asio::use_awaitable);
                }
            } catch (...) {
                failure = std::current_exception();
            }
            co_await server.stop();
            client.close_all();
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
}

TEST(HttpLoopback, SseSlotReleasedOnServerStop) {
    boost::asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    config.shutdown_drain = 100ms;
    HttpServer server{io, config};
    server.get("/events", [](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        (void)co_await writer.start_sse({});
    });
    server.bind();
    server.start();
    const auto endpoint = server.local_endpoint();
    HttpClient client{io};
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            try {
                Request request;
                request.method = HttpMethod::Get;
                request.path = "/events";
                auto stream = co_await client.stream(endpoint, request);
                EXPECT_EQ(stream.head().status, 200);
                co_await server.stop();
                EXPECT_EQ(server.stats().active_streams, 0U);
                stream.close();
            } catch (...) {
                failure = std::current_exception();
            }
            client.close_all();
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
}

TEST(HttpLoopback, ClosedSseThenHandlerThrowsReleasesSlot) {
    boost::asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    HttpServer server{io, config};
    server.get("/close-then-boom", [](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        auto stream = co_await writer.start_sse({});
        co_await stream->close();
        throw std::runtime_error("boom");
    });
    server.bind();
    server.start();
    const auto endpoint = server.local_endpoint();
    HttpClient client{io};
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            try {
                Request request;
                request.method = HttpMethod::Get;
                request.path = "/close-then-boom";
                auto stream = co_await client.stream(endpoint, request);
                while (auto chunk = co_await stream.read_chunk()) {
                    (void)chunk;
                }
            } catch (...) {
                (void)0;
            }
            co_await server.stop();
            client.close_all();
            EXPECT_EQ(server.stats().active_streams, 0U);
            EXPECT_EQ(server.stats().active_connections, 0U);
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
}

TEST(HttpLoopback, ConfigResponseTimeoutIsUsed) {
    boost::asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    HttpServer server{io, config};
    server.get("/delayed", [&io](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        boost::asio::steady_timer timer{io, 150ms};
        boost::system::error_code ec;
        co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        try {
            co_await writer.send(Response::text("ok"));
        } catch (...) {
            (void)0;
        }
    });
    server.bind();
    server.start();
    const auto endpoint = server.local_endpoint();
    ClientConfig client_config;
    client_config.response_timeout = 20ms;
    HttpClient client{io, client_config};
    bool timed_out = false;
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            try {
                Request request;
                request.method = HttpMethod::Get;
                request.path = "/delayed";
                try {
                    (void)co_await client.request(endpoint, request);
                } catch (const std::system_error& error) {
                    timed_out = error.code() == swarm::net::make_error_code(swarm::net::NetErrc::timeout);
                }
                EXPECT_TRUE(timed_out);
            } catch (...) {
                failure = std::current_exception();
            }
            co_await server.stop();
            client.close_all();
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
}

TEST(HttpLoopback, RequestOptionsOverrideConfigTimeout) {
    boost::asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    HttpServer server{io, config};
    server.get("/delayed", [&io](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        boost::asio::steady_timer timer{io, 100ms};
        boost::system::error_code ec;
        co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        try {
            co_await writer.send(Response::text("ok"));
        } catch (...) {
            (void)0;
        }
    });
    server.bind();
    server.start();
    const auto endpoint = server.local_endpoint();
    ClientConfig client_config;
    client_config.response_timeout = 20ms;
    HttpClient client{io, client_config};
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            try {
                Request request;
                request.method = HttpMethod::Get;
                request.path = "/delayed";
                swarm::net::RequestOptions options;
                options.response_timeout = 500ms;
                const auto response = co_await client.request(endpoint, request, options);
                EXPECT_EQ(response.status, 200);
                EXPECT_EQ(response.body, "ok");
            } catch (...) {
                failure = std::current_exception();
            }
            co_await server.stop();
            client.close_all();
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
}

TEST(HttpLoopback, StreamUsesConfigResponseTimeout) {
    boost::asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 0};
    HttpServer server{io, config};
    server.get("/delayed", [&io](const Request&, ResponseWriter& writer) -> boost::asio::awaitable<void> {
        boost::asio::steady_timer timer{io, 150ms};
        boost::system::error_code ec;
        co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        try {
            co_await writer.send(Response::text("ok"));
        } catch (...) {
            (void)0;
        }
    });
    server.bind();
    server.start();
    const auto endpoint = server.local_endpoint();
    ClientConfig client_config;
    client_config.response_timeout = 20ms;
    HttpClient client{io, client_config};
    bool timed_out = false;
    std::exception_ptr failure;

    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
            try {
                Request request;
                request.method = HttpMethod::Get;
                request.path = "/delayed";
                try {
                    auto stream = co_await client.stream(endpoint, request);
                    (void)stream;
                } catch (const std::system_error& error) {
                    timed_out = error.code() == swarm::net::make_error_code(swarm::net::NetErrc::timeout);
                }
                EXPECT_TRUE(timed_out);
            } catch (...) {
                failure = std::current_exception();
            }
            co_await server.stop();
            client.close_all();
        },
        [&failure](const std::exception_ptr& error) { failure = error; });

    io.run();
    ASSERT_FALSE(failure);
}

}  // namespace
