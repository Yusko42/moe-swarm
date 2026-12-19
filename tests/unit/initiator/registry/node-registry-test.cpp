#include <gtest/gtest.h>

#include <chrono>

#include "registry/node_registry.hpp"

namespace swarm::initiator {
namespace {

constexpr std::uint64_t kGib = 1024ULL * 1024ULL * 1024ULL;

TEST(NodeRegistry, JoinCreatesNeighborByDefault) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    EXPECT_EQ(rec.role, NodeRole::Neighbor);
    EXPECT_EQ(rec.name, "pc-1");
    EXPECT_EQ(rec.memory_limit_bytes, 6 * kGib);
    EXPECT_EQ(rec.rpc_host, "192.168.1.10");
    EXPECT_EQ(rec.state, types::NodeState::Idle);
    EXPECT_FALSE(rec.node_id.empty());
    EXPECT_FALSE(rec.desired.layers.has_value());
    EXPECT_EQ(rec.observed.rpc_state, RpcState::Stopped);
}

TEST(NodeRegistry, JoinIsIdempotentByAgentInstanceId) {
    NodeRegistry registry;
    const auto first = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    const auto second = registry.join("agent-1", "pc-1-renamed", 4 * kGib, "10.0.0.1");
    EXPECT_EQ(first.node_id, second.node_id);
    EXPECT_EQ(second.name, "pc-1");
    EXPECT_EQ(second.memory_limit_bytes, 6 * kGib);
}

TEST(NodeRegistry, JoinRoleAwareOverloadSetsRoleAndAvailableMemory) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", NodeRole::Neighbor, MemoryBudget{6 * kGib, 5 * kGib}, NodeCaps{},
                                   "192.168.1.10");
    EXPECT_EQ(rec.role, NodeRole::Neighbor);
    EXPECT_EQ(rec.memory_limit_bytes, 6 * kGib);
    EXPECT_EQ(rec.memory_available_bytes, 5 * kGib);
}

TEST(NodeRegistry, DifferentAgentsGetDistinctNodeIds) {
    NodeRegistry registry;
    const auto first = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    const auto second = registry.join("agent-2", "pc-2", 6 * kGib, "192.168.1.11");
    EXPECT_NE(first.node_id, second.node_id);
}

TEST(NodeRegistry, RegisterInitiatorSetsRole) {
    NodeRegistry registry;
    const auto rec = registry.register_initiator("init-agent", "pc-0", MemoryBudget{6 * kGib, 5 * kGib}, NodeCaps{});
    EXPECT_EQ(rec.role, NodeRole::Initiator);
    EXPECT_EQ(rec.name, "pc-0");
    EXPECT_EQ(rec.memory_available_bytes, 5 * kGib);
}

TEST(NodeRegistry, RegisterInitiatorIsIdempotent) {
    NodeRegistry registry;
    const auto first = registry.register_initiator("init-agent", "pc-0", MemoryBudget{6 * kGib, 5 * kGib}, NodeCaps{});
    const auto second = registry.register_initiator("init-agent", "pc-0", MemoryBudget{6 * kGib, 5 * kGib}, NodeCaps{});
    EXPECT_EQ(first.node_id, second.node_id);
}

TEST(NodeRegistry, SnapshotReturnsAllNodes) {
    NodeRegistry registry;
    registry.register_initiator("init-agent", "pc-0", MemoryBudget{6 * kGib, 5 * kGib}, NodeCaps{});
    registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    registry.join("agent-2", "pc-2", 6 * kGib, "192.168.1.11");
    const auto all = registry.snapshot();
    EXPECT_EQ(all.size(), 3U);
}

TEST(NodeRegistry, FindReturnsExistingNode) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    const auto found = registry.find(rec.node_id);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->name, "pc-1");
    EXPECT_EQ(found->role, NodeRole::Neighbor);
}

TEST(NodeRegistry, FindReturnsNulloptForUnknownNode) {
    NodeRegistry registry;
    EXPECT_FALSE(registry.find("n999").has_value());
}

TEST(NodeRegistryObserve, UpdatesRpcStateDeploymentAndPort) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    ObservedState observed;
    observed.rpc_state = RpcState::Running;
    observed.deployment_id = 1;
    observed.rpc_port = 50052;

    EXPECT_EQ(registry.observe(rec.node_id, observed), ObserveResult::Ok);

    const auto found = registry.find(rec.node_id);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->observed.rpc_state, RpcState::Running);
    EXPECT_EQ(found->observed.deployment_id, 1U);
    EXPECT_EQ(found->observed.rpc_port, 50052);
}

TEST(NodeRegistryObserve, EmptyDeploymentMapsToNoDeployment) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    ObservedState observed;  // deployment_id = kNoDeployment by default
    EXPECT_EQ(registry.observe(rec.node_id, observed), ObserveResult::Ok);

    const auto found = registry.find(rec.node_id);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->observed.deployment_id, kNoDeployment);
}

TEST(NodeRegistry, StoresInitiatorMemoryTelemetryForDeployment) {
    NodeRegistry registry;
    const auto initiator =
        registry.register_initiator("init-agent", "pc-0", MemoryBudget{8 * kGib, 7 * kGib}, NodeCaps{});

    ASSERT_TRUE(registry.update_memory_telemetry(initiator.node_id, 4,
                                                 MemoryTelemetry{
                                                     .current_bytes = 5 * kGib,
                                                     .limit_bytes = 8 * kGib,
                                                     .peak_bytes = 6 * kGib,
                                                 }));

    const auto updated = registry.find(initiator.node_id);
    ASSERT_TRUE(updated.has_value());
    EXPECT_EQ(updated->observed.memory_deployment_id, 4U);
    EXPECT_EQ(updated->observed.memory_current_bytes, 5 * kGib);
    EXPECT_EQ(updated->observed.memory_limit_bytes, 8 * kGib);
    EXPECT_EQ(updated->observed.memory_peak_bytes, 6 * kGib);
}

TEST(NodeRegistry, RejectsMemoryTelemetryForUnknownOrNeighborNodes) {
    NodeRegistry registry;
    const auto neighbor = registry.join("agent-1", "pc-1", 8 * kGib, "192.168.1.10");

    const MemoryTelemetry telemetry{
        .current_bytes = 1,
        .limit_bytes = 2,
        .peak_bytes = 1,
    };

    EXPECT_FALSE(registry.update_memory_telemetry("missing", 4, telemetry));
    EXPECT_FALSE(registry.update_memory_telemetry(neighbor.node_id, 4, telemetry));
}

TEST(NodeRegistry, RejectsStaleInitiatorMemoryTelemetry) {
    NodeRegistry registry;
    const auto initiator =
        registry.register_initiator("init-agent", "pc-0", MemoryBudget{8 * kGib, 7 * kGib}, NodeCaps{});
    DesiredState desired;
    desired.deployment_id = 5;
    registry.set_desired(initiator.node_id, desired);

    EXPECT_FALSE(registry.update_memory_telemetry(initiator.node_id, 4,
                                                  MemoryTelemetry{
                                                      .current_bytes = 1,
                                                      .limit_bytes = 2,
                                                      .peak_bytes = 1,
                                                  }));
}

}  // namespace

TEST(NodeRegistry, SetDesiredRequiresRpcParametersOnlyForRpcRunning) {
    NodeRegistry registry;
    const auto node = registry.join("agent-1", "pc-1", 8ULL * types::kGib, "192.168.1.10");

    DesiredState running;
    running.deployment_id = 1;
    running.action = types::Action::RpcRunning;
    EXPECT_FALSE(registry.set_desired(node.node_id, running));

    running.rpc = RpcLaunchParameters{
        .mem_limit_bytes = 8ULL * types::kGib,
        .rpc_mem_mib = 4096,
        .threads = 8,
        .deadline = std::chrono::milliseconds{15000},
    };
    EXPECT_TRUE(registry.set_desired(node.node_id, running));

    DesiredState stopped;
    stopped.deployment_id = 1;
    stopped.action = types::Action::RpcStopped;
    stopped.rpc = running.rpc;
    EXPECT_FALSE(registry.set_desired(node.node_id, stopped));
}

}  // namespace swarm::initiator
