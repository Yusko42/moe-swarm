#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <nlohmann/json.hpp>
#include <string>

#include "http/agent_protocol.hpp"

namespace swarm::initiator::http {
namespace {

using nlohmann::json;

[[nodiscard]] std::string valid_join_body() {
    return json{
        {"protocol_version", 1},
        {"node_hw_id", std::string(64, 'a')},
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

[[nodiscard]] json valid_heartbeat_object() {
    return json{
        {"swarm_id", std::string{kStubSwarmId}},
        {"node_id", "00000000-0000-4000-8000-000000000002"},
        {"seq", 1},
        {"ts_mono_ns", 123456789ULL},
        {"rpc",
         {{"state", "running"},
          {"deployment_id", 7},
          {"port", 50052},
          {"progress_pct", 100},
          {"memory_current_bytes", 4831838208ULL}}},
        {"memory", {{"used_bytes", 5010112512ULL}, {"limit_bytes", 8589934592ULL}, {"peak_bytes", 5203034112ULL}}},
        {"measurements", {{"rtt_us", 420}, {"bandwidth_Bps", 112000000ULL}, {"cpu_score", 1.0}}},
        {"last_error", nullptr},
        {"command_results", json::array({{{"command_id", 9}, {"status", "succeeded"}},
                                         {{"command_id", 10}, {"status", "failed"}, {"error", "rpc_failed"}}})},
    };
}

TEST(AgentProtocol, ParsesValidJoin) {
    const auto parsed = parse_join_request(valid_join_body(), "1", "application/json; charset=utf-8");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->node_hw_id, std::string(64, 'a'));
    EXPECT_EQ(parsed->hostname, "neighbor-1");
    EXPECT_EQ(parsed->engine.ggml_rpc_version, 3U);
    EXPECT_EQ(parsed->ram_bytes, 8589934592ULL);
    EXPECT_EQ(parsed->cores, 8U);
    EXPECT_EQ(parsed->listen_iface, "192.168.1.51");
    EXPECT_EQ(parsed->rpc_port, 50052U);
}

TEST(AgentProtocol, JoinRejectsTransportErrors) {
    const auto media = parse_join_request(valid_join_body(), "1", "text/plain");
    ASSERT_FALSE(media.has_value());
    EXPECT_EQ(media.error().kind, AgentErrorKind::UnsupportedMediaType);

    const auto version = parse_join_request(valid_join_body(), "2", "application/json");
    ASSERT_FALSE(version.has_value());
    EXPECT_EQ(version.error().kind, AgentErrorKind::Incompatible);

    const auto body_version = parse_join_request(valid_join_body(), "1", "application/json");
    ASSERT_TRUE(body_version.has_value());

    json bad = json::parse(valid_join_body());
    bad["protocol_version"] = 2;
    const auto incompatible = parse_join_request(bad.dump(), "1", "application/json");
    ASSERT_FALSE(incompatible.has_value());
    EXPECT_EQ(incompatible.error().kind, AgentErrorKind::Incompatible);
}

TEST(AgentProtocol, JoinRejectsInvalidFields) {
    const auto bad_json = parse_join_request("{", "1", "application/json");
    ASSERT_FALSE(bad_json.has_value());
    EXPECT_EQ(bad_json.error().kind, AgentErrorKind::Protocol);

    json bad = json::parse(valid_join_body());
    bad["node_hw_id"] = "short";
    EXPECT_FALSE(parse_join_request(bad.dump(), "1", "application/json").has_value());

    bad = json::parse(valid_join_body());
    bad["caps"]["cores"] = 0;
    EXPECT_FALSE(parse_join_request(bad.dump(), "1", "application/json").has_value());

    bad = json::parse(valid_join_body());
    bad["listen"]["iface"] = "not-an-ip";
    EXPECT_FALSE(parse_join_request(bad.dump(), "1", "application/json").has_value());

    bad = json::parse(valid_join_body());
    bad["listen"]["rpc_port"] = 0;
    EXPECT_FALSE(parse_join_request(bad.dump(), "1", "application/json").has_value());

    bad = json::parse(valid_join_body());
    bad["caps"]["flags"] = "avx2";
    EXPECT_FALSE(parse_join_request(bad.dump(), "1", "application/json").has_value());
}

TEST(AgentProtocol, ParsesValidHeartbeat) {
    const auto parsed = parse_heartbeat_request(valid_heartbeat_object().dump(), "1", "application/json");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->swarm_id, std::string{kStubSwarmId});
    EXPECT_EQ(parsed->node_id, "00000000-0000-4000-8000-000000000002");
    EXPECT_EQ(parsed->seq, 1U);
    EXPECT_EQ(parsed->ts_mono_ns, 123456789ULL);
    ASSERT_TRUE(parsed->rpc_state.has_value());
    EXPECT_EQ(*parsed->rpc_state, RpcState::Running);
    EXPECT_EQ(*parsed->deployment_id, 7U);
    EXPECT_EQ(*parsed->rpc_port, 50052U);
    EXPECT_EQ(*parsed->progress_pct, 100);
    EXPECT_EQ(*parsed->memory_used_bytes, 5010112512ULL);
    EXPECT_EQ(*parsed->memory_limit_bytes, 8589934592ULL);
    EXPECT_EQ(*parsed->memory_peak_bytes, 5203034112ULL);
    EXPECT_EQ(*parsed->rtt_us, 420U);
    EXPECT_DOUBLE_EQ(*parsed->cpu_score, 1.0);
    ASSERT_EQ(parsed->command_results.size(), 2U);
    EXPECT_EQ(parsed->command_results[0].command_id, 9U);
    EXPECT_EQ(parsed->command_results[0].status, CommandResultStatus::Succeeded);
    EXPECT_EQ(parsed->command_results[1].status, CommandResultStatus::Failed);
    EXPECT_EQ(parsed->command_results[1].error, "rpc_failed");
}

TEST(AgentProtocol, HeartbeatAcceptsOptionalFieldsAndStringDeployment) {
    json body = valid_heartbeat_object();
    body.erase("memory");
    body.erase("measurements");
    body.erase("last_error");
    body["rpc"].erase("progress_pct");
    body["rpc"]["deployment_id"] = "7";
    const auto parsed = parse_heartbeat_request(body.dump(), "1", "application/json");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_FALSE(parsed->memory_used_bytes.has_value());
    EXPECT_FALSE(parsed->rtt_us.has_value());
    EXPECT_EQ(*parsed->deployment_id, 7U);
}

TEST(AgentProtocol, HeartbeatRejectsInvalidFields) {
    auto bad = valid_heartbeat_object();
    bad.erase("seq");
    EXPECT_FALSE(parse_heartbeat_request(bad.dump(), "1", "application/json").has_value());

    bad = valid_heartbeat_object();
    bad["seq"] = -1;
    EXPECT_FALSE(parse_heartbeat_request(bad.dump(), "1", "application/json").has_value());

    bad = valid_heartbeat_object();
    bad["rpc"]["state"] = "flying";
    EXPECT_FALSE(parse_heartbeat_request(bad.dump(), "1", "application/json").has_value());

    bad = valid_heartbeat_object();
    bad["rpc"]["port"] = 70000;
    EXPECT_FALSE(parse_heartbeat_request(bad.dump(), "1", "application/json").has_value());

    bad = valid_heartbeat_object();
    bad["rpc"]["progress_pct"] = 101;
    EXPECT_FALSE(parse_heartbeat_request(bad.dump(), "1", "application/json").has_value());

    bad = valid_heartbeat_object();
    bad["rpc"]["deployment_id"] = static_cast<std::uint64_t>(types::kMaxDeploymentId) + 1;
    EXPECT_FALSE(parse_heartbeat_request(bad.dump(), "1", "application/json").has_value());

    bad = valid_heartbeat_object();
    bad["memory"]["used_bytes"] = -1;
    EXPECT_FALSE(parse_heartbeat_request(bad.dump(), "1", "application/json").has_value());

    bad = valid_heartbeat_object();
    bad["measurements"]["cpu_score"] = -1.0;
    EXPECT_FALSE(parse_heartbeat_request(bad.dump(), "1", "application/json").has_value());

    bad = valid_heartbeat_object();
    bad["command_results"][0]["command_id"] = 0;
    EXPECT_FALSE(parse_heartbeat_request(bad.dump(), "1", "application/json").has_value());

    bad = valid_heartbeat_object();
    bad["command_results"][0]["status"] = "unknown";
    EXPECT_FALSE(parse_heartbeat_request(bad.dump(), "1", "application/json").has_value());

    bad = valid_heartbeat_object();
    bad["command_results"] = "succeeded";
    EXPECT_FALSE(parse_heartbeat_request(bad.dump(), "1", "application/json").has_value());

    bad = valid_heartbeat_object();
    bad["command_results"].push_back(bad["command_results"][0]);
    EXPECT_FALSE(parse_heartbeat_request(bad.dump(), "1", "application/json").has_value());
}

TEST(AgentProtocol, ParsesLeaveAndRejectsNoIdentity) {
    const auto parsed = parse_leave_request(json{{"swarm_id", std::string{kStubSwarmId}}, {"node_id", "node-1"}}.dump(),
                                            "1", "application/json");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->node_id, "node-1");

    EXPECT_FALSE(parse_leave_request(R"({"swarm_id":"s1"})", "1", "application/json").has_value());
    EXPECT_FALSE(parse_leave_request("[]", "1", "application/json").has_value());
}

TEST(AgentProtocol, SerializesDesiredAndReplies) {
    DesiredAction desired{"rpc_running", 7};
    desired.mem_limit_bytes = 8589934592ULL;
    desired.rpc_mem_mib = 4608;
    desired.threads = 8;
    desired.deadline_ms = 180000;
    desired.command_id = 17;

    const auto desired_json = to_json(desired);
    EXPECT_EQ(desired_json.at("action"), "rpc_running");
    EXPECT_EQ(desired_json.at("deployment_id"), 7);
    EXPECT_EQ(desired_json.at("command_id"), 17);
    EXPECT_EQ(desired_json.at("mem_limit_bytes"), 8589934592ULL);
    EXPECT_EQ(desired_json.at("rpc_mem_mib"), 4608);
    EXPECT_EQ(desired_json.at("threads"), 8);
    EXPECT_EQ(desired_json.at("deadline_ms"), 180000);

    const auto minimal = to_json(DesiredAction{"measure", 0});
    EXPECT_EQ(minimal, json({{"action", "measure"}, {"deployment_id", 0}, {"command_id", 0}}));

    JoinReply join_reply;
    join_reply.swarm_id = "swarm";
    join_reply.node_id = "node";
    join_reply.desired = DesiredAction{"measure", 0};
    const auto join_json = to_json(join_reply);
    EXPECT_EQ(join_json.at("token"), std::string{kStubToken});
    EXPECT_EQ(join_json.at("heartbeat_ms"), 1000);
    EXPECT_EQ(join_json.at("loss_timeout_ms"), 3000);
    EXPECT_EQ(join_json.at("desired").at("action"), "measure");
    EXPECT_EQ(join_json.at("desired").at("command_id"), 0);

    HeartbeatReply heartbeat_reply;
    heartbeat_reply.server_ts_mono_ns = 42;
    heartbeat_reply.node_state = "idle";
    heartbeat_reply.desired = DesiredAction{"leave_allowed", 0};
    const auto heartbeat_json = to_json(heartbeat_reply);
    EXPECT_EQ(heartbeat_json.at("server_ts_mono_ns"), 42);
    EXPECT_EQ(heartbeat_json.at("next_heartbeat_ms"), 1000);
    EXPECT_EQ(heartbeat_json.at("desired").at("action"), "leave_allowed");
    EXPECT_EQ(heartbeat_json.at("desired").at("command_id"), 0);
    heartbeat_reply.confirmed_command_ids = {9, 10};
    EXPECT_EQ(to_json(heartbeat_reply).at("confirmed_command_ids"), json::array({9, 10}));

    EXPECT_EQ(to_json(LeaveReply{}), json({{"requested", true}}));
}

TEST(AgentProtocol, MemoryObservationRequiresDeploymentId) {
    auto body = valid_heartbeat_object();
    body["rpc"].erase("deployment_id");

    const auto parsed = parse_heartbeat_request(body.dump(), "1", "application/json");
    EXPECT_FALSE(parsed.has_value());
}

TEST(AgentProtocol, RpcProgressAndMemoryRequireDeploymentId) {
    auto body = valid_heartbeat_object();
    body["rpc"].erase("deployment_id");
    body["rpc"].erase("state");
    body["rpc"].erase("port");
    body.erase("memory");

    EXPECT_FALSE(parse_heartbeat_request(body.dump(), "1", "application/json").has_value());
}

}  // namespace

}  // namespace swarm::initiator::http
