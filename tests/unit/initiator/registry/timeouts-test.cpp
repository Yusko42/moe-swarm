#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>

#include "registry/node_registry.hpp"

namespace swarm::initiator {
namespace {

using std::chrono::milliseconds;
using std::chrono::seconds;
using std::chrono::steady_clock;

constexpr std::uint64_t kGib = 1024ULL * 1024ULL * 1024ULL;

ObservedState make_observed(RpcState rpc) {
    ObservedState state;
    state.rpc_state = rpc;
    return state;
}

steady_clock::time_point t0() { return steady_clock::time_point{seconds{100}}; }

TEST(NodeRegistryTimeout, ForOperationPhase_ReturnsReadyAndDeployingValues) {
    struct Case {
        OperationPhase phase;
        milliseconds ready;
        milliseconds deploying;
    };
    const std::array cases{
        Case{.phase = OperationPhase::Join, .ready = milliseconds{1000}, .deploying = milliseconds{1000}},
        Case{.phase = OperationPhase::Heartbeat, .ready = milliseconds{2000}, .deploying = milliseconds{5000}},
        Case{.phase = OperationPhase::RpcStart, .ready = milliseconds{15000}, .deploying = milliseconds{15000}},
        Case{.phase = OperationPhase::ModelLoad, .ready = milliseconds{60000}, .deploying = milliseconds{60000}},
    };
    for (const auto& tc : cases) {
        const auto cfg = timeouts::for_operation_phase(tc.phase);
        EXPECT_EQ(cfg.ready, tc.ready) << to_string(tc.phase) << " ready";
        EXPECT_EQ(cfg.deploying, tc.deploying) << to_string(tc.phase) << " deploying";
    }
}

TEST(NodeRegistryTimeout, ForAvailability_MatchesArchitectureSection8) {
    EXPECT_EQ(timeouts::for_availability(AvailabilityContext::Ready), milliseconds{3000});
    EXPECT_EQ(timeouts::for_availability(AvailabilityContext::Deploying), milliseconds{15000});
}

TEST(NodeRegistryTimeout, IsStale_ReadyContextBoundary) {
    auto now = t0();
    NodeRegistry registry{[&now] { return now; }};
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    // Threshold is 3000 ms. Strictly greater — stale; exactly 3000 — not stale.
    EXPECT_FALSE(registry.is_stale(rec.node_id, now));
    EXPECT_FALSE(registry.is_stale(rec.node_id, now + milliseconds{2999}));
    EXPECT_FALSE(registry.is_stale(rec.node_id, now + milliseconds{3000}));
    EXPECT_TRUE(registry.is_stale(rec.node_id, now + milliseconds{3001}));
    EXPECT_TRUE(registry.is_stale(rec.node_id, now + seconds{10}));
}

TEST(NodeRegistryTimeout, IsStale_DeployingContextBoundary) {
    auto now = t0();
    NodeRegistry registry{[&now] { return now; }};
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    // 3000 ms during deployment is NOT a loss (unlike the ready context).
    EXPECT_FALSE(registry.is_stale(rec.node_id, now + milliseconds{3000}, AvailabilityContext::Deploying));
    EXPECT_FALSE(registry.is_stale(rec.node_id, now + milliseconds{14999}, AvailabilityContext::Deploying));
    EXPECT_FALSE(registry.is_stale(rec.node_id, now + milliseconds{15000}, AvailabilityContext::Deploying));
    EXPECT_TRUE(registry.is_stale(rec.node_id, now + milliseconds{15001}, AvailabilityContext::Deploying));
}

TEST(NodeRegistryTimeout, IsStale_UnknownNodeIsNotStale) {
    NodeRegistry registry;
    const auto now = t0();
    EXPECT_FALSE(registry.is_stale("n999", now + seconds{60}));
    EXPECT_FALSE(registry.is_stale("n999", now + seconds{60}, AvailabilityContext::Deploying));
}

TEST(NodeRegistryTimeout, Observe_RefreshesLastSeen) {
    auto now = t0();
    NodeRegistry registry{[&now] { return now; }};
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    ASSERT_EQ(registry.find(rec.node_id)->observed.last_seen, now);

    now += seconds{5};
    registry.observe(rec.node_id, make_observed(RpcState::Running));

    ASSERT_EQ(registry.find(rec.node_id)->observed.last_seen, now);
    EXPECT_FALSE(registry.is_stale(rec.node_id, now + milliseconds{2000}));
    EXPECT_TRUE(registry.is_stale(rec.node_id, now + milliseconds{4000}));
}

TEST(NodeRegistryTimeout, IsStale_DoesNotDependOnRtt) {
    auto now = t0();
    NodeRegistry registry{[&now] { return now; }};
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    ObservedState observed;
    observed.rpc_state = RpcState::Running;
    observed.measurements.rtt_us = 500'000;  // 500 ms RTT
    registry.observe(rec.node_id, observed);

    // Threshold 3000 ms, not 3000 + k*RTT.
    EXPECT_FALSE(registry.is_stale(rec.node_id, now + milliseconds{2999}));
    EXPECT_TRUE(registry.is_stale(rec.node_id, now + milliseconds{3001}));
}

}  // namespace
}  // namespace swarm::initiator