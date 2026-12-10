#include <gtest/gtest.h>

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
    EXPECT_EQ(rec.state, NodeState::Connected);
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

TEST(NodeRegistry, UpdateRpcStateReturnsFalseForUnknownNode) {
    NodeRegistry registry;
    EXPECT_FALSE(registry.update_rpc_state("n999", RpcState::Running, "1", 50052));
}

TEST(NodeRegistry, UpdateRpcStateTransitionsFromStopped) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    EXPECT_TRUE(registry.update_rpc_state(rec.node_id, RpcState::Running, "1", 50052));
    const auto found = registry.find(rec.node_id);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->observed.rpc_state, RpcState::Running);
    EXPECT_EQ(found->observed.deployment_id, 1U);
    EXPECT_EQ(found->rpc_port, 50052);
}

TEST(NodeRegistry, UpdateRpcStateRepeatedRunningIsNotMeaningful) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    EXPECT_TRUE(registry.update_rpc_state(rec.node_id, RpcState::Running, "1", 50052));
    EXPECT_FALSE(registry.update_rpc_state(rec.node_id, RpcState::Running, "1", 50052));
}

TEST(NodeRegistry, UpdateRpcStateNewDeploymentIsMeaningful) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    EXPECT_TRUE(registry.update_rpc_state(rec.node_id, RpcState::Running, "1", 50052));
    EXPECT_TRUE(registry.update_rpc_state(rec.node_id, RpcState::Running, "2", 50052));
}

TEST(NodeRegistry, UpdateRpcStateEmptyDeploymentMeansNoDeployment) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    EXPECT_TRUE(registry.update_rpc_state(rec.node_id, RpcState::Running, "", 50052));
    const auto found = registry.find(rec.node_id);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->observed.deployment_id, kNoDeployment);
}

TEST(NodeRegistry, UpdateRpcStateRejectsMalformedDeploymentId) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    EXPECT_FALSE(registry.update_rpc_state(rec.node_id, RpcState::Running, "not-a-number", 50052));
    const auto found = registry.find(rec.node_id);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->observed.rpc_state, RpcState::Stopped);  // unchanged
}

}  // namespace
}  // namespace swarm::initiator