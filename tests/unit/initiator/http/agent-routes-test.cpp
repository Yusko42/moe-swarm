#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>

#include "http/backend.hpp"
#include "http/http_application.hpp"
#include "http/http_server.hpp"
#include "http/stubs.hpp"
#include "http_test_client.hpp"
#include "loop/event_loop.hpp"

namespace swarm::initiator::http {
namespace {

using nlohmann::json;
using test::send_request;
using test::beast_http::verb;

[[nodiscard]] std::map<std::string, std::string> agent_headers() {
    return {
        {"Content-Type", "application/json"},
        {"X-Protocol-Version", "1"},
    };
}

[[nodiscard]] std::string join_body(std::string node_hw_id = std::string(64, 'a')) {
    return json{
        {"protocol_version", 1},
        {"node_hw_id", std::move(node_hw_id)},
        {"hostname", "neighbor-1"},
        {"engine", {{"commit", "abc"}, {"binary_sha256", "def"}, {"ggml_rpc_version", 3}}},
        {"caps",
         {{"ram_bytes", 8589934592ULL},
          {"mem_available_bytes", 12884901888ULL},
          {"cores", 8},
          {"flags", json::array({"avx2"})},
          {"mem_bw_Bps", 21000000000ULL}}},
        {"listen", {{"iface", "192.168.1.51"}, {"rpc_port", 50052}}},
    }
        .dump();
}

[[nodiscard]] std::string heartbeat_body(const std::string& swarm_id, const std::string& node_id,
                                         std::uint64_t seq = 1) {
    return json{
        {"swarm_id", swarm_id},
        {"node_id", node_id},
        {"seq", seq},
        {"ts_mono_ns", 123456789ULL},
        {"rpc", {{"state", "stopped"}, {"deployment_id", 0}, {"port", 0}}},
        {"memory", {{"used_bytes", 0}, {"limit_bytes", 8589934592ULL}, {"peak_bytes", 0}}},
        {"measurements", {{"rtt_us", 0}, {"bandwidth_Bps", 0}, {"cpu_score", 0.0}}},
        {"last_error", nullptr},
    }
        .dump();
}

[[nodiscard]] std::string leave_body(const std::string& swarm_id, const std::string& node_id) {
    return json{{"swarm_id", swarm_id}, {"node_id", node_id}}.dump();
}

class AgentRoutesTest : public ::testing::Test {
   protected:
    void SetUp() override {
        dependencies_ = make_default_dependencies();
        loop_ = std::make_unique<EventLoop>(make_event_dispatcher(dependencies_));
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

    [[nodiscard]] std::uint16_t port() const { return static_cast<std::uint16_t>(server_->port()); }

    [[nodiscard]] test::Received post(const std::string& target, const std::string& body,
                                      const std::map<std::string, std::string>& headers = agent_headers()) {
        return send_request(port(), verb::post, target, body, headers);
    }

    [[nodiscard]] json join_and_get_ids() {
        const auto response = post("/agent/v1/join", join_body());
        EXPECT_EQ(response.status, 200);
        return json::parse(response.body);
    }

    HttpDependencies dependencies_;
    std::unique_ptr<EventLoop> loop_;
    std::unique_ptr<HttpServer> server_;
    std::thread worker_;
};

TEST_F(AgentRoutesTest, JoinReturnsContractAndStubToken) {
    const auto response = post("/agent/v1/join", join_body());
    ASSERT_EQ(response.status, 200);
    EXPECT_EQ(response.content_type(), "application/json");

    const auto body = json::parse(response.body);
    EXPECT_EQ(body.at("swarm_id"), std::string{kStubSwarmId});
    EXPECT_FALSE(body.at("node_id").get<std::string>().empty());
    EXPECT_EQ(body.at("token"), "stub-token");
    EXPECT_EQ(body.at("heartbeat_ms"), 1000);
    EXPECT_EQ(body.at("loss_timeout_ms"), 3000);
    EXPECT_EQ(body.at("desired").at("action"), "measure");
    EXPECT_EQ(body.at("desired").at("deployment_id"), 0);
    EXPECT_FALSE(body.contains("heartbeat_interval_ms"));
}

TEST_F(AgentRoutesTest, JoinIsIdempotentByNodeHwId) {
    const auto first = post("/agent/v1/join", join_body());
    const auto second = post("/agent/v1/join", join_body());
    ASSERT_EQ(first.status, 200);
    ASSERT_EQ(second.status, 200);
    EXPECT_EQ(json::parse(first.body).at("node_id"), json::parse(second.body).at("node_id"));
}

TEST_F(AgentRoutesTest, JoinRejectsTransportVersionAndContentType) {
    const auto bad_media =
        post("/agent/v1/join", join_body(), {{"Content-Type", "text/plain"}, {"X-Protocol-Version", "1"}});
    EXPECT_EQ(bad_media.status, 415);
    EXPECT_EQ(json::parse(bad_media.body).at("error").at("code"), "protocol_error");

    const auto bad_header_version =
        post("/agent/v1/join", join_body(), {{"Content-Type", "application/json"}, {"X-Protocol-Version", "2"}});
    EXPECT_EQ(bad_header_version.status, 409);
    EXPECT_EQ(json::parse(bad_header_version.body).at("error").at("code"), "node_incompatible");

    json body = json::parse(join_body());
    body["protocol_version"] = 2;
    const auto bad_body_version = post("/agent/v1/join", body.dump());
    EXPECT_EQ(bad_body_version.status, 409);
    EXPECT_EQ(json::parse(bad_body_version.body).at("error").at("code"), "node_incompatible");
}

TEST_F(AgentRoutesTest, JoinRejectsMalformedPayloads) {
    const auto bad_json = post("/agent/v1/join", "{");
    EXPECT_EQ(bad_json.status, 400);
    EXPECT_EQ(json::parse(bad_json.body).at("error").at("code"), "protocol_error");

    json body = json::parse(join_body());
    body["node_hw_id"] = "short";
    EXPECT_EQ(post("/agent/v1/join", body.dump()).status, 400);

    body = json::parse(join_body());
    body["caps"]["cores"] = 0;
    EXPECT_EQ(post("/agent/v1/join", body.dump()).status, 400);

    body = json::parse(join_body());
    body["listen"]["rpc_port"] = 0;
    EXPECT_EQ(post("/agent/v1/join", body.dump()).status, 400);

    body = json::parse(join_body());
    body.erase("caps");
    EXPECT_EQ(post("/agent/v1/join", body.dump()).status, 400);
}

TEST_F(AgentRoutesTest, HeartbeatReturnsDesiredAndHandlesUnknownNode) {
    const auto ids = join_and_get_ids();
    const auto swarm_id = ids.at("swarm_id").get<std::string>();
    const auto node_id = ids.at("node_id").get<std::string>();

    const auto response = post("/agent/v1/heartbeat", heartbeat_body(swarm_id, node_id, 1));
    ASSERT_EQ(response.status, 200);
    const auto body = json::parse(response.body);
    EXPECT_GT(body.at("server_ts_mono_ns").get<std::uint64_t>(), 0U);
    EXPECT_EQ(body.at("node_state"), "idle");
    EXPECT_EQ(body.at("desired").at("action"), "measure");
    EXPECT_EQ(body.at("desired").at("deployment_id"), 0);
    EXPECT_EQ(body.at("next_heartbeat_ms"), 1000);
    EXPECT_EQ(body.at("loss_timeout_ms"), 3000);

    // Missing/stub Authorization is accepted.
    auto headers = agent_headers();
    headers["Authorization"] = "Bearer anything";
    EXPECT_EQ(post("/agent/v1/heartbeat", heartbeat_body(swarm_id, node_id, 2), headers).status, 200);

    // Stale sequence is accepted with 200 and does not break the connection.
    EXPECT_EQ(post("/agent/v1/heartbeat", heartbeat_body(swarm_id, node_id, 1)).status, 200);

    const auto unknown = post("/agent/v1/heartbeat", heartbeat_body(swarm_id, "00000000-0000-4000-8000-000000000999"));
    EXPECT_EQ(unknown.status, 404);
    EXPECT_EQ(json::parse(unknown.body).at("error").at("code"), "protocol_error");

    const auto bad_body = post("/agent/v1/heartbeat", "{");
    EXPECT_EQ(bad_body.status, 400);
}

TEST_F(AgentRoutesTest, LeaveMakesNextHeartbeatReturnLeaveAllowed) {
    const auto ids = join_and_get_ids();
    const auto swarm_id = ids.at("swarm_id").get<std::string>();
    const auto node_id = ids.at("node_id").get<std::string>();

    const auto leave = post("/agent/v1/leave", leave_body(swarm_id, node_id));
    ASSERT_EQ(leave.status, 202);
    EXPECT_EQ(json::parse(leave.body), json({{"requested", true}}));

    const auto repeated = post("/agent/v1/leave", leave_body(swarm_id, node_id));
    EXPECT_EQ(repeated.status, 202);

    const auto heartbeat = post("/agent/v1/heartbeat", heartbeat_body(swarm_id, node_id));
    ASSERT_EQ(heartbeat.status, 200);
    EXPECT_EQ(json::parse(heartbeat.body).at("desired").at("action"), "leave_allowed");

    // Re-join resets the leave handshake for the same node.
    ASSERT_EQ(post("/agent/v1/join", join_body()).status, 200);
    const auto rejoined_heartbeat = post("/agent/v1/heartbeat", heartbeat_body(swarm_id, node_id, 2));
    ASSERT_EQ(rejoined_heartbeat.status, 200);
    EXPECT_EQ(json::parse(rejoined_heartbeat.body).at("desired").at("action"), "measure");

    const auto unknown = post("/agent/v1/leave", leave_body(swarm_id, "00000000-0000-4000-8000-000000000999"));
    EXPECT_EQ(unknown.status, 404);
    EXPECT_EQ(json::parse(unknown.body).at("error").at("code"), "protocol_error");
}

TEST_F(AgentRoutesTest, LeaveRejectsTransportErrorsAndBadJson) {
    const auto ids = join_and_get_ids();
    const auto swarm_id = ids.at("swarm_id").get<std::string>();
    const auto node_id = ids.at("node_id").get<std::string>();
    const auto body = leave_body(swarm_id, node_id);

    const auto wrong_media =
        post("/agent/v1/leave", body, {{"Content-Type", "text/plain"}, {"X-Protocol-Version", "1"}});
    EXPECT_EQ(wrong_media.status, 415);
    const auto wrong_version =
        post("/agent/v1/leave", body, {{"Content-Type", "application/json"}, {"X-Protocol-Version", "2"}});
    EXPECT_EQ(wrong_version.status, 409);
    EXPECT_EQ(json::parse(wrong_version.body).at("error").at("code"), "node_incompatible");
    const auto bad_json = post("/agent/v1/leave", "{");
    EXPECT_EQ(bad_json.status, 400);
}

TEST_F(AgentRoutesTest, HeartbeatIsRateLimitedPerRemoteHost) {
    const auto ids = join_and_get_ids();
    const auto swarm_id = ids.at("swarm_id").get<std::string>();
    const auto node_id = ids.at("node_id").get<std::string>();
    for (int i = 1; i <= 20; ++i) {
        ASSERT_EQ(post("/agent/v1/heartbeat", heartbeat_body(swarm_id, node_id, static_cast<std::uint64_t>(i))).status,
                  200)
            << "heartbeat " << i;
    }
    const auto limited = post("/agent/v1/heartbeat", heartbeat_body(swarm_id, node_id, 21));
    EXPECT_EQ(limited.status, 429);
    EXPECT_EQ(limited.header("retry-after"), "1");
    EXPECT_EQ(json::parse(limited.body).at("error").at("code"), "protocol_error");
}

TEST_F(AgentRoutesTest, JoinIsRateLimitedPerRemoteHost) {
    for (int i = 0; i < 5; ++i) {
        const auto response = post("/agent/v1/join", join_body());
        ASSERT_EQ(response.status, 200) << "request " << i;
    }
    const auto limited = post("/agent/v1/join", join_body());
    EXPECT_EQ(limited.status, 429);
    EXPECT_EQ(limited.header("retry-after"), "1");
    EXPECT_EQ(json::parse(limited.body).at("error").at("code"), "protocol_error");
}

TEST_F(AgentRoutesTest, GetOnAgentRoutesReturns405) {
    EXPECT_EQ(send_request(port(), verb::get, "/agent/v1/join").status, 405);
    EXPECT_EQ(send_request(port(), verb::get, "/agent/v1/heartbeat").status, 405);
    EXPECT_EQ(send_request(port(), verb::get, "/agent/v1/leave").status, 405);
}

}  // namespace

}  // namespace swarm::initiator::http
