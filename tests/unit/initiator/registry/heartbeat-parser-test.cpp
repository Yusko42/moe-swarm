#include <gtest/gtest.h>

#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>

#include "heartbeat_parser.hpp"

namespace swarm::initiator {
namespace {

using nlohmann::json;

ObservedState make_previous() {
    ObservedState state;
    state.rpc_state = RpcState::Running;
    state.deployment_id = 1;
    state.rpc_port = 50052;
    state.seq = 10;
    state.measurements.rtt_us = 100;
    state.measurements.bandwidth_bps = 50'000'000;
    state.measurements.cpu_score = 1.0;
    return state;
}

json parse(const char* text) { return json::parse(text, nullptr, false); }

TEST(HeartbeatParser, ResetsMeasurementsOnNewDeploymentAndRejectsInvalidCpu) {
    const auto fresh =
        parse_heartbeat(parse(R"({"rpc":{"deployment_id":2},"memory":{"available_bytes":123}})"), make_previous());
    ASSERT_TRUE(fresh);
    EXPECT_EQ(fresh->measurements.available_bytes, 123U);
    EXPECT_EQ(fresh->measurements.cpu_score, 0);
    EXPECT_EQ(fresh->measurements.bandwidth_bps, 0U);
    EXPECT_FALSE(parse_heartbeat(parse(R"({"measurements":{"cpu_score":-1}})"), make_previous()));
}

TEST(HeartbeatParser, PreservesPreviousWhenBodyOmitsFields) {
    const auto previous = make_previous();
    const auto result = parse_heartbeat(parse(R"({})"), previous);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->rpc_state, previous.rpc_state);
    EXPECT_EQ(result->deployment_id, previous.deployment_id);
    EXPECT_EQ(result->rpc_port, previous.rpc_port);
    EXPECT_EQ(result->measurements.rtt_us, previous.measurements.rtt_us);
    EXPECT_EQ(result->measurements.bandwidth_bps, previous.measurements.bandwidth_bps);
    EXPECT_DOUBLE_EQ(result->measurements.cpu_score, previous.measurements.cpu_score);
}

TEST(HeartbeatParser, RejectsNonStringState) {
    const auto result = parse_heartbeat(parse(R"({"rpc":{"state":42}})"), make_previous());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, "invalid_rpc_state");
}

TEST(HeartbeatParser, RejectsUnknownStateName) {
    const auto result = parse_heartbeat(parse(R"({"rpc":{"state":"flying"}})"), make_previous());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, "invalid_rpc_state");
}

TEST(HeartbeatParser, RejectsNegativePort) {
    const auto result = parse_heartbeat(parse(R"({"rpc":{"port":-1}})"), make_previous());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, "invalid_port");
}

TEST(HeartbeatParser, RejectsPortAboveU16) {
    const auto result = parse_heartbeat(parse(R"({"rpc":{"port":65536}})"), make_previous());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, "invalid_port");
}

TEST(HeartbeatParser, AcceptsPortAtUpperBound) {
    const auto result = parse_heartbeat(parse(R"({"rpc":{"port":65535}})"), make_previous());
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->rpc_port, 65535U);
}

TEST(HeartbeatParser, AcceptsDeploymentIdAsNumber) {
    const auto result = parse_heartbeat(parse(R"({"rpc":{"deployment_id":7}})"), make_previous());
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->deployment_id, 7U);
}

TEST(HeartbeatParser, AcceptsDeploymentIdAsString) {
    const auto result = parse_heartbeat(parse(R"({"rpc":{"deployment_id":"7"}})"), make_previous());
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->deployment_id, 7U);
}

TEST(HeartbeatParser, RejectsDeploymentIdAboveMax) {
    // Above 2^53, kMaxDeploymentId. 2^53 = 9007199254740992.
    const auto result = parse_heartbeat(parse(R"({"rpc":{"deployment_id":9007199254740993}})"), make_previous());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, "invalid_deployment_id");
}

TEST(HeartbeatParser, RejectsNegativeDeploymentIdAsString) {
    const auto result = parse_heartbeat(parse(R"({"rpc":{"deployment_id":"-1"}})"), make_previous());
    ASSERT_FALSE(result.has_value());
}

TEST(HeartbeatParser, ParsesAllMeasurements) {
    const auto result = parse_heartbeat(
        parse(R"({"measurements":{"rtt_us":420,"bandwidth_Bps":112000000,"cpu_score":1.25}})"), make_previous());
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->measurements.rtt_us, 420U);
    EXPECT_EQ(result->measurements.bandwidth_bps, 112'000'000U);
    EXPECT_DOUBLE_EQ(result->measurements.cpu_score, 1.25);
}

TEST(HeartbeatParser, RejectsNonNumericRtt) {
    const auto result = parse_heartbeat(parse(R"({"measurements":{"rtt_us":"420"}})"), make_previous());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, "invalid_rtt_us");
}

TEST(HeartbeatParser, RejectsRttAboveU32) {
    const auto result = parse_heartbeat(parse(R"({"measurements":{"rtt_us":4294967296}})"), make_previous());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, "invalid_rtt_us");
}

TEST(HeartbeatParser, RejectsNonNumericBandwidth) {
    const auto result = parse_heartbeat(parse(R"({"measurements":{"bandwidth_Bps":-1}})"), make_previous());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, "invalid_bandwidth_Bps");
}

TEST(HeartbeatParser, RejectsNonNumericCpuScore) {
    const auto result = parse_heartbeat(parse(R"({"measurements":{"cpu_score":"1.0"}})"), make_previous());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, "invalid_cpu_score");
}

TEST(HeartbeatParser, RejectsNonObjectMeasurements) {
    const auto result = parse_heartbeat(parse(R"({"measurements":[]})"), make_previous());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, "invalid_measurements");
}

TEST(HeartbeatParser, ParsesSeq) {
    const auto result = parse_heartbeat(parse(R"({"seq":42})"), make_previous());
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->seq, 42U);
}

TEST(HeartbeatParser, SeqAbsentKeepsPrevious) {
    ObservedState previous;
    previous.seq = 5;
    const auto result = parse_heartbeat(parse(R"({})"), previous);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->seq, 5U);
}

TEST(HeartbeatParser, RejectsNegativeSeq) {
    const auto result = parse_heartbeat(parse(R"({"seq":-1})"), make_previous());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, "invalid_seq");
}

TEST(HeartbeatParser, RejectsNonObjectRpc) {
    const auto result = parse_heartbeat(parse(R"({"rpc":[]})"), make_previous());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, "invalid_rpc");
}

TEST(HeartbeatParser, RejectsNonObjectBody) {
    const auto result = parse_heartbeat(parse(R"([])"), make_previous());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, "bad_json");
}

TEST(HeartbeatParser, ParsesMemoryMetricsForReportedDeployment) {
    const auto result = parse_heartbeat(
        parse(R"({"seq":1,"rpc":{"deployment_id":7},"memory":{"used_bytes":100,"limit_bytes":200,"peak_bytes":150}})"),
        ObservedState{});
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->memory_current_bytes, 100U);
    EXPECT_EQ(result->memory_limit_bytes, 200U);
    EXPECT_EQ(result->memory_peak_bytes, 150U);
    EXPECT_EQ(result->memory_deployment_id, 7U);
}

TEST(HeartbeatParser, RejectsMemoryMetricsWithoutDeploymentId) {
    const auto result = parse_heartbeat(parse(R"({"seq":1,"memory":{"peak_bytes":150}})"), ObservedState{});
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, "missing_memory_deployment_id");
}

TEST(HeartbeatParser, ClearsPreviousMemoryMetricsWhenDeploymentChanges) {
    auto previous = make_previous();
    previous.memory_deployment_id = 1;
    previous.memory_current_bytes = 100U;
    previous.memory_limit_bytes = 200U;
    previous.memory_peak_bytes = 150U;

    const auto result = parse_heartbeat(parse(R"({"rpc":{"deployment_id":2},"memory":{"used_bytes":120}})"), previous);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->memory_deployment_id, 2U);
    EXPECT_EQ(result->memory_current_bytes, 120U);
    EXPECT_FALSE(result->memory_limit_bytes.has_value());
    EXPECT_FALSE(result->memory_peak_bytes.has_value());
}

}  // namespace
}  // namespace swarm::initiator
