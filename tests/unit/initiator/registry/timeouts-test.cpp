#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

#include "registry/node_registry.hpp"

namespace swarm::initiator {
namespace {

using std::chrono::milliseconds;
using std::chrono::seconds;
using std::chrono::steady_clock;

constexpr std::uint64_t kGib = 1024ULL * 1024ULL * 1024ULL;

ObservedState make_observed(RpcState rpc, std::optional<LayerRange> layers, std::uint32_t rtt_us) {
    ObservedState state;
    state.rpc_state = rpc;
    state.layers = layers;
    state.measurements.rtt_us = rtt_us;
    return state;
}

steady_clock::time_point t0() { return steady_clock::time_point{seconds{100}}; }

TEST(NodeRegistryTimeout, EffectiveTimeout_UsesPhaseBaseAndRtt) {
    struct Case {
        const char* name;
        Phase phase;
        std::uint32_t rtt_us;
        milliseconds expected;
    };
    const auto cases = std::to_array<Case>({
        {"join base", Phase::Join, 0, milliseconds{3000}},
        {"join + 10 ms rtt", Phase::Join, 10'000, milliseconds{3000 + 3 * 10}},
        {"heartbeat base", Phase::Heartbeat, 0, milliseconds{1000}},
        {"rpc_start + 50 ms rtt", Phase::RpcStart, 50'000, milliseconds{5000 + 4 * 50}},
        {"model_load + 100 ms rtt", Phase::ModelLoad, 100'000, milliseconds{30000 + 4 * 100}},
    });

    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.name);
        NodeRegistry registry;
        const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
        registry.observe(rec.node_id, make_observed(RpcState::Running, std::nullopt, tc.rtt_us));
        EXPECT_EQ(registry.effective_timeout(tc.phase, rec.node_id), tc.expected);
    }

    NodeRegistry registry;
    EXPECT_EQ(registry.effective_timeout(Phase::Join, "n999"), milliseconds{3000});
}

TEST(NodeRegistryTimeout, EffectiveTimeout_ClampsToCap) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    // 10 s RTT would give 5000 + 4*10000 = 45 s, clamped to 30 s.
    registry.observe(rec.node_id, make_observed(RpcState::Running, std::nullopt, 10'000'000));
    EXPECT_EQ(registry.effective_timeout(Phase::RpcStart, rec.node_id), milliseconds{30000});

    // 100 s RTT would give 3000 + 3*100000 = 303 s, clamped to 15 s.
    registry.observe(rec.node_id, make_observed(RpcState::Running, std::nullopt, 100'000'000));
    EXPECT_EQ(registry.effective_timeout(Phase::Join, rec.node_id), milliseconds{15000});
}

TEST(NodeRegistryTimeout, Observe_SetsLastSeenFromClock) {
    auto now = t0();
    NodeRegistry registry{[&now] { return now; }};
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    {
        const auto found = registry.find(rec.node_id);
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(found->observed.last_seen, now);
    }

    now += seconds{5};
    registry.observe(rec.node_id, make_observed(RpcState::Running, std::nullopt, 0));

    {
        const auto found = registry.find(rec.node_id);
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(found->observed.last_seen, now);
    }
}

TEST(NodeRegistryTimeout, IsStale_ComparesLastSeenWithHeartbeatTimeout) {
    auto now = t0();
    NodeRegistry registry{[&now] { return now; }};
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    EXPECT_FALSE(registry.is_stale(rec.node_id, now));
    EXPECT_FALSE(registry.is_stale(rec.node_id, now + milliseconds{500}));
    EXPECT_FALSE(registry.is_stale(rec.node_id, now + milliseconds{1000}));  // == timeout, not >
    EXPECT_TRUE(registry.is_stale(rec.node_id, now + milliseconds{1001}));
    EXPECT_TRUE(registry.is_stale(rec.node_id, now + seconds{2}));

    EXPECT_FALSE(registry.is_stale("n999", now + seconds{60}));
}

TEST(NodeRegistryTimeout, MarkUnavailable_SetsStateAndObserveRecovers) {
    NodeRegistry registry;
    EXPECT_FALSE(registry.mark_unavailable("n999"));

    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    registry.observe(rec.node_id, make_observed(RpcState::Running, LayerRange{0, 24}, 0));
    ASSERT_EQ(registry.find(rec.node_id)->state, NodeState::InComposition);

    EXPECT_TRUE(registry.mark_unavailable(rec.node_id));
    EXPECT_EQ(registry.find(rec.node_id)->state, NodeState::Unavailable);

    // Unavailable is not terminal: a subsequent observation recovers the node.
    registry.observe(rec.node_id, make_observed(RpcState::Running, LayerRange{0, 24}, 0));
    EXPECT_EQ(registry.find(rec.node_id)->state, NodeState::InComposition);
}

}  // namespace
}  // namespace swarm::initiator