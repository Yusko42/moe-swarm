#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <optional>

#include "registry/node_registry.hpp"

namespace swarm::initiator {
namespace {

using std::chrono::seconds;
using std::chrono::steady_clock;

constexpr std::uint64_t kGib = 1024ULL * 1024ULL * 1024ULL;

ObservedState make_observed(RpcState rpc, std::uint64_t deployment_id = kNoDeployment) {
    ObservedState state;
    state.deployment_id = deployment_id;
    state.rpc_state = rpc;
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

        EXPECT_EQ(registry.observe(rec.node_id, make_observed(RpcState::Running, tc.observed)), tc.expected);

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
        bool verified;
        std::uint64_t verified_deployment;
        std::uint64_t observed_deployment;
        types::NodeState expected;
    };
    const auto cases = std::to_array<Case>({
        {"running + verified → assigned", RpcState::Running, true, 1, 1, types::NodeState::Assigned},
        {"running, not verified → idle", RpcState::Running, false, 0, 1, types::NodeState::Idle},
        {"running + verified for another deployment → idle", RpcState::Running, true, 1, 2, types::NodeState::Idle},
        {"stopped + verified → idle", RpcState::Stopped, true, 1, 1, types::NodeState::Idle},
    });
    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.name);
        NodeRegistry registry;
        const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
        if (tc.verified) {
            ASSERT_TRUE(registry.mark_verified(rec.node_id, tc.verified_deployment, LayerRange{0, 24}));
        }
        registry.observe(rec.node_id, make_observed(tc.rpc, tc.observed_deployment));
        EXPECT_EQ(registry.find(rec.node_id)->state, tc.expected);
    }
}

TEST(NodeRegistryObserve, Observe_LeftIsTerminal) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    ASSERT_TRUE(registry.mark_left(rec.node_id));

    registry.observe(rec.node_id, make_observed(RpcState::Running, 1));

    const auto found = registry.find(rec.node_id);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->state, NodeState::Left);
}

TEST(NodeRegistryObserve, SetDesiredAndMarkLeft_ReturnValues) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    EXPECT_TRUE(registry.set_desired(rec.node_id, make_desired(1)));
    EXPECT_FALSE(registry.set_desired("n999", make_desired(1)));

    EXPECT_TRUE(registry.mark_left(rec.node_id));
    EXPECT_FALSE(registry.mark_left("n999"));
}

TEST(NodeRegistryObserve, ModelState_DefaultAndRoundTrip) {
    NodeRegistry registry;
    EXPECT_EQ(registry.model_state(), ModelState::NotStarted);

    constexpr auto states = std::to_array<ModelState>({
        ModelState::Placing,
        ModelState::Ready,
        ModelState::Answering,
        ModelState::RebuildPending,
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

TEST(NodeRegistryObserve, MarkLost_DoesNotOverrideLeft) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    ASSERT_TRUE(registry.mark_left(rec.node_id));

    // A delayed loss timer must not revive the exited node.
    EXPECT_FALSE(registry.mark_lost(rec.node_id));
    EXPECT_EQ(registry.find(rec.node_id)->state, NodeState::Left);

    // A subsequent observe() must not revive it either.
    registry.observe(rec.node_id, make_observed(RpcState::Running, 1));
    EXPECT_EQ(registry.find(rec.node_id)->state, NodeState::Left);
}

TEST(NodeRegistryObserve, MarkLost_TransitionsIdleToLostAndBack) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    ASSERT_EQ(registry.find(rec.node_id)->state, NodeState::Idle);

    EXPECT_TRUE(registry.mark_lost(rec.node_id));
    EXPECT_EQ(registry.find(rec.node_id)->state, NodeState::Lost);

    // Lost is not terminal: verified placement + running RPC brings it back.
    ASSERT_TRUE(registry.mark_verified(rec.node_id, 1, LayerRange{0, 24}));
    registry.observe(rec.node_id, make_observed(RpcState::Running, 1));
    EXPECT_EQ(registry.find(rec.node_id)->state, NodeState::Assigned);
}

TEST(NodeRegistryObserve, Observe_Stale_DoesNotUpdateState) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    ObservedState first;
    first.seq = 5;
    first.rpc_state = RpcState::Running;
    first.deployment_id = 1;
    EXPECT_EQ(registry.observe(rec.node_id, first), ObserveResult::Ok);
    EXPECT_EQ(registry.find(rec.node_id)->observed.seq, 5U);
    EXPECT_EQ(registry.find(rec.node_id)->observed.rpc_state, RpcState::Running);

    // Replay with the same seq: rejected, registry untouched.
    ObservedState replay;
    replay.seq = 5;
    replay.rpc_state = RpcState::Stopped;  // would clobber if not stale
    EXPECT_EQ(registry.observe(rec.node_id, replay), ObserveResult::Stale);
    EXPECT_EQ(registry.find(rec.node_id)->observed.seq, 5U);
    EXPECT_EQ(registry.find(rec.node_id)->observed.rpc_state, RpcState::Running);

    // Older seq: also rejected.
    ObservedState older;
    older.seq = 4;
    older.rpc_state = RpcState::Stopped;
    EXPECT_EQ(registry.observe(rec.node_id, older), ObserveResult::Stale);

    // Newer seq: accepted.
    ObservedState newer;
    newer.seq = 6;
    newer.rpc_state = RpcState::Stopped;
    EXPECT_EQ(registry.observe(rec.node_id, newer), ObserveResult::Ok);
    EXPECT_EQ(registry.find(rec.node_id)->observed.seq, 6U);
    EXPECT_EQ(registry.find(rec.node_id)->observed.rpc_state, RpcState::Stopped);
}

TEST(NodeRegistryObserve, Observe_Stale_DoesNotRefreshLastSeen) {
    auto now = steady_clock::time_point{seconds{100}};
    NodeRegistry registry{[&now] { return now; }};
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    ObservedState fresh;
    fresh.seq = 10;
    ASSERT_EQ(registry.observe(rec.node_id, fresh), ObserveResult::Ok);
    const auto first_seen = registry.find(rec.node_id)->observed.last_seen;
    EXPECT_EQ(first_seen, now);

    now += seconds{5};
    ObservedState replay;
    replay.seq = 10;  // same as last
    EXPECT_EQ(registry.observe(rec.node_id, replay), ObserveResult::Stale);
    EXPECT_EQ(registry.find(rec.node_id)->observed.last_seen, first_seen);

    // A node that only replays eventually goes stale.
    EXPECT_TRUE(registry.is_stale(rec.node_id, now + seconds{10}));
}

TEST(NodeRegistryObserve, Observe_SeqZeroSkipsReplayCheck) {
    // seq == 0 = "not supplied" (tests, legacy callers). Such observations
    // are accepted only while the stored counter is still 0 — i.e. before
    // the first positive seq has been seen (correct stream has started).
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    ObservedState a;  // seq = 0
    a.rpc_state = RpcState::Running;
    EXPECT_EQ(registry.observe(rec.node_id, a), ObserveResult::Ok);

    ObservedState b;  // seq = 0
    b.rpc_state = RpcState::Stopped;
    EXPECT_EQ(registry.observe(rec.node_id, b), ObserveResult::Ok);
    EXPECT_EQ(registry.find(rec.node_id)->observed.rpc_state, RpcState::Stopped);
}

TEST(NodeRegistryObserve, Observe_SeqZeroRejectedAfterPositiveSeq) {
    // Regression: 11 -> 0 -> 10 used to accept all three, because seq=0 reset
    // the stored counter to 0 and the older seq=10 then passed the check
    // (10 > 0). Now seq=0 after a positive seq is rejected as Stale.
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    ObservedState fresh;
    fresh.seq = 11;
    fresh.rpc_state = RpcState::Running;
    ASSERT_EQ(registry.observe(rec.node_id, fresh), ObserveResult::Ok);
    EXPECT_EQ(registry.find(rec.node_id)->observed.seq, 11U);

    // seq=0 after seq=11 -> rejected, counter preserved.
    ObservedState zero;
    zero.seq = 0;
    zero.rpc_state = RpcState::Stopped;  // would clobber if not stale
    EXPECT_EQ(registry.observe(rec.node_id, zero), ObserveResult::Stale);
    EXPECT_EQ(registry.find(rec.node_id)->observed.seq, 11U);
    EXPECT_EQ(registry.find(rec.node_id)->observed.rpc_state, RpcState::Running);

    // Older positive seq=10 -> also rejected.
    ObservedState older;
    older.seq = 10;
    older.rpc_state = RpcState::Stopped;
    EXPECT_EQ(registry.observe(rec.node_id, older), ObserveResult::Stale);
    EXPECT_EQ(registry.find(rec.node_id)->observed.seq, 11U);

    // Newer positive seq=12 -> accepted.
    ObservedState newer;
    newer.seq = 12;
    newer.rpc_state = RpcState::Stopped;
    EXPECT_EQ(registry.observe(rec.node_id, newer), ObserveResult::Ok);
    EXPECT_EQ(registry.find(rec.node_id)->observed.seq, 12U);
    EXPECT_EQ(registry.find(rec.node_id)->observed.rpc_state, RpcState::Stopped);
}

}  // namespace
}  // namespace swarm::initiator