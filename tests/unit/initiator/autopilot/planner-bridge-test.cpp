#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "autopilot/detail/planner_bridge.hpp"
#include "registry/node_registry.hpp"
#include "types/types.hpp"

namespace swarm::initiator::autopilot::detail {
namespace {

NodeRecord make_record(std::string id, NodeRole role, types::NodeState state, std::uint64_t limit,
                       std::string host = "10.0.0.1") {
    NodeRecord record;
    record.node_id = std::move(id);
    record.role = role;
    record.state = state;
    record.memory_limit_bytes = limit;
    record.rpc_host = std::move(host);
    record.caps.cores = 8;
    record.caps.memory_bandwidth_bps = 20'000'000'000ULL;
    record.observed.rpc_port = 50052;
    record.observed.measurements.rtt_us = 400;
    record.observed.measurements.bandwidth_bps = 110'000'000ULL;
    return record;
}

planner::Placement make_placement() {
    planner::Placement placement;
    placement.n_layers_total = 48;
    placement.cpu_layers = 18;
    placement.n_gpu_layers = 30;
    placement.tensor_split = {15U, 15U};
    placement.main_gpu = 0;
    return placement;
}

TEST(NodeIdMapTest, AssignIsIdempotentAndResolvable) {
    NodeIdMap ids;
    const auto first = ids.assign("n1");
    const auto second = ids.assign("n2");

    EXPECT_EQ(first, ids.assign("n1"));
    EXPECT_NE(first, second);
    EXPECT_EQ(ids.size(), 2U);
    EXPECT_EQ(ids.resolve(first), "n1");
    EXPECT_EQ(ids.resolve(second), "n2");
    EXPECT_FALSE(ids.resolve(types::NodeId{}).has_value());
}

TEST(PlannerBridgeTest, InitiatorAndEligibleNeighboursArePassed) {
    const std::vector<NodeRecord> records{
        make_record("n1", NodeRole::Initiator, types::NodeState::Idle, 8ULL * types::kGib),
        make_record("n2", NodeRole::Neighbor, types::NodeState::Idle, 8ULL * types::kGib),
        make_record("n3", NodeRole::Neighbor, types::NodeState::Lost, 8ULL * types::kGib),
        make_record("n4", NodeRole::Neighbor, types::NodeState::Left, 8ULL * types::kGib),
    };

    const auto input = build_planner_input(records);

    EXPECT_EQ(input.initiator_node_id, "n1");
    EXPECT_EQ(input.nodes.initiator_memory_limit_bytes, 8ULL * types::kGib);
    EXPECT_EQ(input.nodes.initiator_mem_bw_Bps, 20'000'000'000ULL);
    ASSERT_EQ(input.nodes.rpc.size(), 1U);
    EXPECT_EQ(input.ids.resolve(input.nodes.rpc.front().node_id), "n2");
    EXPECT_EQ(input.nodes.rpc.front().rtt_us, 400U);
}

TEST(PlannerBridgeTest, UsesMeasuredCpuAndCapsMemoryByAvailableBytes) {
    auto node = make_record("n2", NodeRole::Neighbor, types::NodeState::Idle, 8ULL * types::kGib);
    node.observed.measurements.available_bytes = 3 * types::kGib;
    node.observed.measurements.cpu_score = 1.75;
    node.observed.measurements.mem_bw_Bps = 31000000000ULL;
    const auto input = build_planner_input({node});
    ASSERT_EQ(input.nodes.rpc.size(), 1U);
    EXPECT_EQ(input.nodes.rpc.front().memory_limit_bytes, 3 * types::kGib);
    EXPECT_DOUBLE_EQ(input.nodes.rpc.front().cpu_score, 1.75);
    EXPECT_EQ(input.nodes.rpc.front().mem_bw_Bps, 31000000000ULL);
    EXPECT_EQ(input.nodes.rpc.front().bandwidth_Bps, 110000000ULL);
}

TEST(PlannerBridgeTest, FreshMemoryBandwidthChangesPredictionWithSameRegistration) {
    const auto local = make_record("local", NodeRole::Initiator, types::NodeState::Idle, 8 * types::kGib);
    auto remote = make_record("remote", NodeRole::Neighbor, types::NodeState::Idle, 8 * types::kGib);
    ModelProfile model;
    model.layers.resize(4, LayerMemory{100000000, 0});
    planner::Settings settings;
    settings.prediction = planner::PredictionProfile{{100000000, 100000000, 100000000, 100000000}, 4096};
    const auto before = planner::plan(model, build_planner_input({local, remote}).nodes, settings);
    ASSERT_TRUE(before);
    ASSERT_GT(before->predicted_tok_s, 0);
    ASSERT_FALSE(before->rpc.empty());
    remote.observed.measurements.mem_bw_Bps = 40000000000ULL;
    const auto after = planner::plan(model, build_planner_input({local, remote}).nodes, settings);
    ASSERT_TRUE(after);
    EXPECT_GT(after->predicted_tok_s, before->predicted_tok_s);
}

TEST(PlannerBridgeTest, PlannedRangesCoverPrefixAndSuffix) {
    NodeIdMap ids;
    const auto a = ids.assign("n2");
    const auto b = ids.assign("n3");

    auto placement = make_placement();
    placement.rpc.push_back(planner::RpcShare{a, 15U, 0U, 0U, 0U});
    placement.rpc.push_back(planner::RpcShare{b, 15U, 0U, 0U, 0U});

    const auto ranges = planned_ranges(placement, ids, "n1");

    ASSERT_EQ(ranges.size(), 3U);
    EXPECT_EQ(ranges[0].node_id, "n1");
    EXPECT_EQ(ranges[0].range.count(), 18U);
    EXPECT_EQ(ranges[1].node_id, "n2");
    EXPECT_EQ(ranges[1].range.first, 18U);
    EXPECT_EQ(ranges[1].range.end, 33U);
    EXPECT_EQ(ranges[2].node_id, "n3");
    EXPECT_EQ(ranges[2].range.first, 33U);
    EXPECT_EQ(ranges[2].range.end, 48U);
}

TEST(PlannerBridgeTest, FormatsPlacementRangesAndPredictedSpeed) {
    auto initiator = make_record("n1", NodeRole::Initiator, types::NodeState::Idle, 8ULL * types::kGib);
    initiator.name = "initiator";
    auto neighbor = make_record("n2", NodeRole::Neighbor, types::NodeState::Idle, 8ULL * types::kGib);
    neighbor.name = "neighbor-1";
    const std::vector<NodeRecord> records{initiator, neighbor};
    NodeIdMap ids;
    const auto neighbor_id = ids.assign("n2");
    auto placement = make_placement();
    placement.cpu_layers = 18;
    placement.rpc.push_back(planner::RpcShare{neighbor_id, 30U, 0U, 0U, 0U});
    placement.predicted_tok_s = 12.345;

    const auto summary = format_placement_summary(placement, ids, "n1", records);

    EXPECT_NE(summary.find("initiator | 0–17"), std::string::npos);
    EXPECT_NE(summary.find("neighbor-1 | 18–47"), std::string::npos);
    EXPECT_NE(summary.find("12.35 т/с"), std::string::npos);
}

TEST(PlannerBridgeTest, FormatsUnavailablePrediction) {
    const std::vector<NodeRecord> records{
        make_record("n1", NodeRole::Initiator, types::NodeState::Idle, 8ULL * types::kGib),
    };
    planner::Placement placement;

    const auto summary = format_placement_summary(placement, NodeIdMap{}, "n1", records);

    EXPECT_NE(summary.find("Прогноз скорости: недоступен"), std::string::npos);
}

TEST(PlannerBridgeTest, LaunchConfigKeepsDeviceOrder) {
    const std::vector<NodeRecord> records{
        make_record("n1", NodeRole::Initiator, types::NodeState::Idle, 8ULL * types::kGib),
        make_record("n2", NodeRole::Neighbor, types::NodeState::Assigned, 8ULL * types::kGib, "192.168.1.51"),
        make_record("n3", NodeRole::Neighbor, types::NodeState::Assigned, 8ULL * types::kGib, "192.168.1.52"),
    };

    NodeIdMap ids;
    const auto a = ids.assign("n2");
    const auto b = ids.assign("n3");

    auto placement = make_placement();
    placement.rpc.push_back(planner::RpcShare{a, 15U, 0U, 0U, 0U});
    placement.rpc.push_back(planner::RpcShare{b, 15U, 0U, 0U, 0U});

    const auto config = build_launch_config("/models/m.gguf", 8081, placement, ids, records, 7U);

    EXPECT_EQ(config.deployment_id, 7U);
    EXPECT_EQ(config.n_gpu_layers, 30U);
    EXPECT_TRUE(config.placement_diagnostics);
    EXPECT_EQ(config.expected_layers, 48U);
    ASSERT_EQ(config.rpc_endpoints.size(), 2U);
    EXPECT_EQ(config.rpc_endpoints[0], "192.168.1.51:50052");
    EXPECT_EQ(config.rpc_endpoints[1], "192.168.1.52:50052");
    ASSERT_EQ(config.tensor_split.size(), 2U);
    EXPECT_EQ(config.tensor_split[0], 15U);
}

TEST(PlannerBridgeTest, IncompleteRpcTopologyIsRejected) {
    NodeIdMap ids;
    auto placement = make_placement();
    placement.rpc.push_back(swarm::planner::RpcShare{ids.assign("n2"), 15U, 0U, 0U, 0U});

    const std::vector<NodeRecord> records{
        make_record("n1", NodeRole::Initiator, types::NodeState::Idle, 8ULL * types::kGib),
    };
    const auto config = build_launch_config("/models/m.gguf", 8081, placement, ids, records, 1U);

    EXPECT_FALSE(has_complete_rpc_topology(placement, config));
}

TEST(PlannerBridgeTest, MissingRpcPortFallsBackToComputePlanePort) {
    auto record = make_record("n2", NodeRole::Neighbor, types::NodeState::Assigned, 8ULL * types::kGib, "10.0.0.9");
    record.observed.rpc_port = 0;
    const std::vector<NodeRecord> records{record};

    NodeIdMap ids;
    auto placement = make_placement();
    placement.cpu_layers = 33;
    placement.n_gpu_layers = 15;
    placement.tensor_split = {15U};
    placement.rpc.push_back(planner::RpcShare{ids.assign("n2"), 15U, 0U, 0U, 0U});

    const auto config = build_launch_config("/models/m.gguf", 8081, placement, ids, records, 1U);

    ASSERT_EQ(config.rpc_endpoints.size(), 1U);
    EXPECT_EQ(config.rpc_endpoints[0], "10.0.0.9:50052");
}

TEST(PlannerBridgeTest, BuildsLaunchArgsWithOutputLayerUnit) {
    NodeIdMap ids;
    const auto n2 = ids.assign("n2");
    const auto n3 = ids.assign("n3");
    auto placement = make_placement();
    placement.cpu_layers = 2;
    placement.n_gpu_layers = 3;
    placement.n_layers_total = 5;
    placement.tensor_split = {2U, 1U};
    placement.rpc.push_back(planner::RpcShare{n2, 2U, 0U, 0U, 0U});
    placement.rpc.push_back(planner::RpcShare{n3, 1U, 0U, 0U, 0U});
    placement.output_node_id = n3;
    const std::vector<NodeRecord> records{
        make_record("n1", NodeRole::Initiator, types::NodeState::Idle, 8ULL * types::kGib),
        make_record("n2", NodeRole::Neighbor, types::NodeState::Idle, 8ULL * types::kGib, "192.168.1.51"),
        make_record("n3", NodeRole::Neighbor, types::NodeState::Idle, 8ULL * types::kGib, "192.168.1.52"),
    };
    const auto config = build_launch_config("/models/m.gguf", 8081, placement, ids, records, 9U);
    const auto args = engine::build_args(config, "/usr/local/bin/llama-server");
    ASSERT_NE(args.size(), 0U);
    const auto ngl =
        std::ranges::find_if(args.begin() + 1, args.end(), [](const std::string& value) { return value == "-ngl"; });
    ASSERT_NE(ngl, args.end());
    EXPECT_EQ(*(ngl + 1), "4");
    const auto split = std::ranges::find_if(args.begin() + 1, args.end(),
                                            [](const std::string& value) { return value == "--tensor-split"; });
    ASSERT_NE(split, args.end());
    EXPECT_EQ(*(split + 1), "2,2");
    const auto output = planned_output_node_id(placement, ids, "n1");
    ASSERT_TRUE(output.has_value());
    EXPECT_EQ(*output, "n3");
}

TEST(PlannerBridgeTest, PlannedOutputNodeIsCpuOrLastRpc) {
    NodeIdMap ids;
    const auto n2 = ids.assign("n2");
    const auto n3 = ids.assign("n3");
    auto placement = make_placement();
    placement.rpc.push_back(planner::RpcShare{n2, 15U, 0U, 0U, 0U});
    placement.rpc.push_back(planner::RpcShare{n3, 15U, 0U, 0U, 0U});

    const auto with_rpc = planned_output_node_id(placement, ids, "n1");
    ASSERT_TRUE(with_rpc.has_value());
    EXPECT_EQ(*with_rpc, "n3");

    placement.rpc.clear();
    placement.cpu_layers = placement.n_layers_total;
    placement.n_gpu_layers = 0;
    const auto cpu_only = planned_output_node_id(placement, ids, "n1");
    ASSERT_TRUE(cpu_only.has_value());
    EXPECT_EQ(*cpu_only, "n1");
}

}  // namespace
}  // namespace swarm::initiator::autopilot::detail