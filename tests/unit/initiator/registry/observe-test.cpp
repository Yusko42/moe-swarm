#include <gtest/gtest.h>

#include <cstdint>
#include <optional>

#include "registry/node_registry.hpp"

namespace swarm::initiator {
namespace {

constexpr std::uint64_t kGib = 1024ULL * 1024ULL * 1024ULL;

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): each argument has a distinct type.
ObservedState make_observed(RpcState rpc, std::optional<LayerRange> layers = std::nullopt,
                            std::uint64_t deployment_id = kNoDeployment) {
    ObservedState state;
    state.deployment_id = deployment_id;
    state.rpc_state = rpc;
    state.layers = layers;
    return state;
}

DesiredState make_desired(std::uint64_t deployment_id, std::optional<LayerRange> layers = std::nullopt) {
    DesiredState state;
    state.deployment_id = deployment_id;
    state.layers = layers;
    return state;
}

TEST(NodeRegistryObserve, Observe_UnknownNode_DoesNotStore) {
    NodeRegistry registry;
    EXPECT_EQ(registry.observe("n999", make_observed(RpcState::Running)), ObserveResult::UnknownNode);
    EXPECT_FALSE(registry.find("n999").has_value());
    EXPECT_TRUE(registry.snapshot().empty());
}

TEST(NodeRegistryObserve, Observe_ReportsVersionMismatch) {
    struct Case {
        const char* name;
        std::uint64_t desired;
        std::uint64_t observed;
        ObserveResult expected;
    };
    constexpr auto cases = std::to_array<Case>({
        {"no deployment desired", kNoDeployment, 5, ObserveResult::Ok},
        {"no deployment desired, empty observed", kNoDeployment, kNoDeployment, ObserveResult::Ok},
        {"matching deployment", 2, 2, ObserveResult::Ok},
        {"observed older than desired", 2, 1, ObserveResult::VersionMismatch},
        {"observed empty while desired is set", 2, kNoDeployment, ObserveResult::VersionMismatch},
    });

    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.name);
        NodeRegistry registry;
        const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
        ASSERT_TRUE(registry.set_desired(rec.node_id, make_desired(tc.desired)));

        EXPECT_EQ(registry.observe(rec.node_id, make_observed(RpcState::Running, std::nullopt, tc.observed)),
                  tc.expected);

        // Contract: a version mismatch is reported but still stored.
        const auto found = registry.find(rec.node_id);
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(found->observed.deployment_id, tc.observed);
    }
}

TEST(NodeRegistryObserve, Observe_DerivesNodeState) {
    struct Case {
        const char* name;
        RpcState rpc;
        std::optional<LayerRange> layers;
        NodeState expected;
    };
    const auto cases = std::to_array<Case>({
        {"running with layers is in composition", RpcState::Running, LayerRange{0, 24}, NodeState::InComposition},
        {"running without layers is connected", RpcState::Running, std::nullopt, NodeState::Connected},
        {"running with empty layers is connected", RpcState::Running, LayerRange{5, 5}, NodeState::Connected},
        {"stopped is connected", RpcState::Stopped, std::nullopt, NodeState::Connected},
    });

    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.name);
        NodeRegistry registry;
        const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

        registry.observe(rec.node_id, make_observed(tc.rpc, tc.layers));

        const auto found = registry.find(rec.node_id);
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(found->state, tc.expected);
    }
}

TEST(NodeRegistryObserve, Observe_ExitIsTerminal) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    ASSERT_TRUE(registry.mark_exit(rec.node_id));

    registry.observe(rec.node_id, make_observed(RpcState::Running, LayerRange{0, 24}));

    const auto found = registry.find(rec.node_id);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->state, NodeState::Exit);
}

TEST(NodeRegistryObserve, SetDesiredAndMarkExit_ReturnValues) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    EXPECT_TRUE(registry.set_desired(rec.node_id, make_desired(1)));
    EXPECT_FALSE(registry.set_desired("n999", make_desired(1)));

    EXPECT_TRUE(registry.mark_exit(rec.node_id));
    EXPECT_FALSE(registry.mark_exit("n999"));
}

TEST(NodeRegistryObserve, ModelState_DefaultAndRoundTrip) {
    NodeRegistry registry;
    EXPECT_EQ(registry.model_state(), ModelState::NotStarted);

    constexpr auto states = std::to_array<ModelState>({
        ModelState::Placing,
        ModelState::Ready,
        ModelState::Responding,
        ModelState::WaitingRebuild,
        ModelState::NotStarted,
    });
    for (const auto state : states) {
        registry.set_model_state(state);
        EXPECT_EQ(registry.model_state(), state);
    }
}

TEST(NodeRegistryObserve, BaseMeasurement_FirstWins) {
    NodeRegistry registry;
    EXPECT_FALSE(registry.base_measurement().has_value());

    BaseMeasurement first;
    first.mode = BaseMeasurementMode::RamAndSsd;
    first.prompt_tps = 100.0;
    first.gen_tps = 10.0;
    EXPECT_TRUE(registry.set_base_measurement(first));

    BaseMeasurement second;
    second.mode = BaseMeasurementMode::RamOnly;
    second.prompt_tps = 999.0;
    second.gen_tps = 999.0;
    EXPECT_FALSE(registry.set_base_measurement(second));

    const auto cached = registry.base_measurement();
    ASSERT_TRUE(cached.has_value());
    EXPECT_EQ(cached->mode, BaseMeasurementMode::RamAndSsd);
    EXPECT_DOUBLE_EQ(cached->prompt_tps, 100.0);
    EXPECT_DOUBLE_EQ(cached->gen_tps, 10.0);
}

TEST(NodeRegistryObserve, MarkUnavailable_DoesNotOverrideExit) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    ASSERT_TRUE(registry.mark_exit(rec.node_id));

    // A delayed loss timer should not resurrect the failed node.
    EXPECT_FALSE(registry.mark_unavailable(rec.node_id));
    EXPECT_EQ(registry.find(rec.node_id)->state, NodeState::Exit);

    // And the subsequent observe with running+layers should not resurrect either.
    registry.observe(rec.node_id, make_observed(RpcState::Running, LayerRange{0, 24}));
    EXPECT_EQ(registry.find(rec.node_id)->state, NodeState::Exit);
}

TEST(NodeRegistryObserve, MarkUnavailable_TransitionsConnectedToUnavailable) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    ASSERT_EQ(registry.find(rec.node_id)->state, NodeState::Connected);

    EXPECT_TRUE(registry.mark_unavailable(rec.node_id));
    EXPECT_EQ(registry.find(rec.node_id)->state, NodeState::Unavailable);

    // Unavailable is not terminal: the next observe with running+layers
    // returns the node to the composition.
    registry.observe(rec.node_id, make_observed(RpcState::Running, LayerRange{0, 24}));
    EXPECT_EQ(registry.find(rec.node_id)->state, NodeState::InComposition);
}

}  // namespace
}  // namespace swarm::initiator