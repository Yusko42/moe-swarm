#include "http/http_server.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <memory>
#include <string>
#include <thread>

#include "loop/event_loop.hpp"

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

using swarm::initiator::Event;
using swarm::initiator::EventLoop;
using swarm::initiator::HttpHeartbeatRequest;
using swarm::initiator::HttpJoinRequest;
using swarm::initiator::HttpResponse;
using swarm::initiator::HttpServer;

namespace {

struct Received {
    std::uint16_t status = 0;
    std::string content_type;
    std::string body;
};

}  // namespace

class HttpServerTest : public ::testing::Test {
   protected:
    void SetUp() override {
        // Test dispatcher: replies with a fixed JSON for the two known routes.
        // Records call counts so we can verify the loop received the event.
        dispatcher_ = [this](const Event& event) {
            if (const auto* request = std::get_if<HttpJoinRequest>(&event)) {
                ++join_count_;
                request->reply(HttpResponse{.body = R"({"ok":"join"})"});
            } else if (const auto* request = std::get_if<HttpHeartbeatRequest>(&event)) {
                ++heartbeat_count_;
                request->reply(HttpResponse{.body = R"({"ok":"heartbeat"})"});
            }
        };
        loop_ = std::make_unique<EventLoop>(dispatcher_);
        server_ = std::make_unique<HttpServer>(*loop_, 0);
        ASSERT_TRUE(server_->bind());
        worker_ = std::thread{[this] { loop_->run(); }};
    }

    void TearDown() override {
        loop_->stop();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): target vs body are distinct strings with different meaning.
    Received send(http::verb method, const std::string& target, const std::string& body) {
        asio::io_context io;
        tcp::socket socket{io};
        socket.connect({asio::ip::make_address("127.0.0.1"), static_cast<uint16_t>(server_->port())});

        http::request<http::string_body> request;
        request.method(method);
        request.target(target);
        request.version(11);
        request.set(http::field::host, "127.0.0.1");
        if (!body.empty()) {
            request.set(http::field::content_type, "application/json");
            request.body() = body;
        }
        request.prepare_payload();
        http::write(socket, request);

        beast::flat_buffer buffer;
        http::response<http::string_body> response;
        http::read(socket, buffer, response);

        Received result;
        result.status = response.result_int();
        result.content_type = std::string(response[http::field::content_type]);
        result.body = response.body();
        socket.close();
        return result;
    }

    // gtest fixture members are protected by convention;
    // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes,misc-non-private-member-variables-in-classes)
    std::atomic<std::uint16_t> join_count_{0};
    std::atomic<std::uint16_t> heartbeat_count_{0};
    EventLoop::Dispatcher dispatcher_;
    std::unique_ptr<EventLoop> loop_;
    std::unique_ptr<HttpServer> server_;
    std::thread worker_;
    // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes,misc-non-private-member-variables-in-classes)
};

TEST_F(HttpServerTest, BindsOnEphemeralPort) {
    EXPECT_GE(server_->port(), 1);
    EXPECT_LE(server_->port(), 65535);
    EXPECT_FALSE(server_->address().empty());
    EXPECT_TRUE(server_->address().ends_with(":" + std::to_string(server_->port())));
}

TEST_F(HttpServerTest, PostJoinReachesDispatcher) {
    const auto response = send(http::verb::post, "/agent/v1/join", R"({"agent_instance_id":"a1"})");
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.content_type, "application/json");
    EXPECT_EQ(response.body, R"({"ok":"join"})");
    EXPECT_EQ(join_count_.load(), 1);
    EXPECT_EQ(heartbeat_count_.load(), 0);
}

TEST_F(HttpServerTest, PostHeartbeatReachesDispatcher) {
    const auto response = send(http::verb::post, "/agent/v1/heartbeat", R"({"node_id":"n1"})");
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body, R"({"ok":"heartbeat"})");
    EXPECT_EQ(join_count_.load(), 0);
    EXPECT_EQ(heartbeat_count_.load(), 1);
}

TEST_F(HttpServerTest, RepeatedPostsAreDispatchedEachTime) {
    for (int i = 0; i < 5; ++i) {
        ASSERT_EQ(send(http::verb::post, "/agent/v1/join", "{}").status, 200);
    }
    EXPECT_EQ(join_count_.load(), 5);
}

TEST_F(HttpServerTest, GetOnJoinReturns404) {
    const auto response = send(http::verb::get, "/agent/v1/join", "");
    EXPECT_EQ(response.status, 404);
    EXPECT_EQ(join_count_.load(), 0);  // loop not touched
}

TEST_F(HttpServerTest, UnknownPathReturns404) {
    const auto response = send(http::verb::post, "/unknown", "{}");
    EXPECT_EQ(response.status, 404);
    EXPECT_NE(response.body.find("not_found"), std::string::npos);
}

TEST_F(HttpServerTest, SecondBindOnSamePortFails) {
    HttpServer second{*loop_, server_->port()};
    EXPECT_FALSE(second.bind());
    EXPECT_TRUE(second.address().empty());
}