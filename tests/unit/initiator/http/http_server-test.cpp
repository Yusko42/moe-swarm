#include "http/http_server.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "http_test_client.hpp"
#include "loop/event_loop.hpp"

namespace swarm::initiator::http {
namespace {

using test::send_request;

}  // namespace

class HttpServerTest : public ::testing::Test {
   protected:
    void SetUp() override {
        dispatcher_ = [this](const Event& event) {
            if (const auto* request = std::get_if<HttpAgentJoinRequest>(&event)) {
                ++join_count_;
                HttpResponse response;
                response.status = 200;
                response.headers.emplace_back("X-Test", "yes");
                response.body = R"({"ok":"join"})";
                request->reply(std::move(response));
            } else if (const auto* request = std::get_if<HttpAgentHeartbeatRequest>(&event)) {
                ++heartbeat_count_;
                request->reply(HttpResponse{
                    .status = 200, .content_type = "application/json", .headers = {}, .body = R"({"ok":"heartbeat"})"});
            } else if (const auto* request = std::get_if<HttpAgentLeaveRequest>(&event)) {
                ++leave_count_;
                request->reply(HttpResponse{
                    .status = 202, .content_type = "application/json", .headers = {}, .body = R"({"requested":true})"});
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

    static std::map<std::string, std::string> agent_headers() {
        return {
            {"Content-Type", "application/json"},
            {"X-Protocol-Version", "1"},
        };
    }

    std::atomic<std::uint16_t> join_count_{0};
    std::atomic<std::uint16_t> heartbeat_count_{0};
    std::atomic<std::uint16_t> leave_count_{0};
    EventLoop::Dispatcher dispatcher_;
    std::unique_ptr<EventLoop> loop_;
    std::unique_ptr<HttpServer> server_;
    std::thread worker_;
};

TEST_F(HttpServerTest, BindsOnEphemeralPort) {
    EXPECT_GE(server_->port(), 1);
    EXPECT_LE(server_->port(), 65535);
    EXPECT_FALSE(server_->address().empty());
    EXPECT_TRUE(server_->address().ends_with(":" + std::to_string(server_->port())));
}

TEST_F(HttpServerTest, PostJoinReachesDispatcher) {
    const auto response = send_request(static_cast<std::uint16_t>(server_->port()), test::beast_http::verb::post,
                                       "/agent/v1/join", R"({})", agent_headers());
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.content_type(), "application/json");
    EXPECT_EQ(response.header("x-test"), "yes");
    EXPECT_EQ(response.body, R"({"ok":"join"})");
    EXPECT_EQ(join_count_.load(), 1);
    EXPECT_EQ(heartbeat_count_.load(), 0);
}

TEST_F(HttpServerTest, PostHeartbeatReachesDispatcher) {
    const auto response = send_request(static_cast<std::uint16_t>(server_->port()), test::beast_http::verb::post,
                                       "/agent/v1/heartbeat", R"({})", agent_headers());
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body, R"({"ok":"heartbeat"})");
    EXPECT_EQ(join_count_.load(), 0);
    EXPECT_EQ(heartbeat_count_.load(), 1);
}

TEST_F(HttpServerTest, PostLeaveReachesDispatcher) {
    const auto response = send_request(static_cast<std::uint16_t>(server_->port()), test::beast_http::verb::post,
                                       "/agent/v1/leave", R"({})", agent_headers());
    EXPECT_EQ(response.status, 202);
    EXPECT_EQ(response.body, R"({"requested":true})");
    EXPECT_EQ(leave_count_.load(), 1);
}

TEST_F(HttpServerTest, RepeatedPostsAreDispatchedEachTime) {
    for (int i = 0; i < 5; ++i) {
        ASSERT_EQ(send_request(static_cast<std::uint16_t>(server_->port()), test::beast_http::verb::post,
                               "/agent/v1/join", "{}", agent_headers())
                      .status,
                  200);
    }
    EXPECT_EQ(join_count_.load(), 5);
}

TEST_F(HttpServerTest, GetOnJoinReturns405) {
    const auto response =
        send_request(static_cast<std::uint16_t>(server_->port()), test::beast_http::verb::get, "/agent/v1/join");
    EXPECT_EQ(response.status, 405);
    EXPECT_EQ(join_count_.load(), 0);
}

TEST_F(HttpServerTest, UnknownPathReturns404) {
    const auto response = send_request(static_cast<std::uint16_t>(server_->port()), test::beast_http::verb::post,
                                       "/unknown", "{}", agent_headers());
    EXPECT_EQ(response.status, 404);
    EXPECT_NE(response.body.find("protocol_error"), std::string::npos);
}

TEST_F(HttpServerTest, SecondBindOnSamePortFails) {
    HttpServer second{*loop_, server_->port(), StaticOptions{}, "127.0.0.1"};
    EXPECT_FALSE(second.bind());
    EXPECT_TRUE(second.address().empty());
}

}  // namespace swarm::initiator::http
