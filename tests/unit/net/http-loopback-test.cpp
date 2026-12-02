#include <gtest/gtest.h>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <exception>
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
        [&failure](std::exception_ptr error) { failure = std::move(error); });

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
    boost::asio::co_spawn(
        io,
        [&]() -> boost::asio::awaitable<void> {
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

            co_await server.stop();
            client.close_all();
        },
        [&failure](std::exception_ptr error) { failure = std::move(error); });

    io.run();
    ASSERT_FALSE(failure);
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
        [&failure](std::exception_ptr error) { failure = std::move(error); });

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
        [&failure](std::exception_ptr error) { failure = std::move(error); });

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

}  // namespace
