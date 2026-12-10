#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <optional>

#include "registry/node_registry.hpp"

namespace swarm::initiator {
namespace {

constexpr std::uint64_t kGib = 1024ULL * 1024ULL * 1024ULL;

DesiredState make_desired(std::uint64_t deployment_id, std::optional<LayerRange> layers) {
    DesiredState state;
    state.deployment_id = deployment_id;
    state.layers = layers;
    return state;
}

TEST(NodeRegistryPlacement, MarkVerified_StoresDeploymentAndRange) {
    NodeRegistry registry;
    EXPECT_FALSE(registry.mark_verified("n999", 1, LayerRange{0, 24}));

    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    EXPECT_TRUE(registry.mark_verified(rec.node_id, 7, LayerRange{0, 24}));

    const auto found = registry.find(rec.node_id);
    ASSERT_TRUE(found.has_value());
    ASSERT_TRUE(found->verified_layers.has_value());
    EXPECT_EQ(found->verified_layers->deployment_id, 7U);
    EXPECT_EQ(found->verified_layers->range.first, 0U);
    EXPECT_EQ(found->verified_layers->range.end, 24U);
}

TEST(NodeRegistryPlacement, MarkVerified_RejectsExitedNode) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    ASSERT_TRUE(registry.mark_exit(rec.node_id));

    EXPECT_FALSE(registry.mark_verified(rec.node_id, 1, LayerRange{0, 24}));
    EXPECT_FALSE(registry.find(rec.node_id)->verified_layers.has_value());
}

TEST(NodeRegistryPlacement, PlacementMismatch_ComparesLayerCountsWithinThreshold) {
    struct Case {
        const char* name;
        std::optional<LayerRange> desired;
        std::optional<LayerRange> verified;
        bool expected_mismatch;
    };
    const auto cases = std::to_array<Case>({
        {"no desired deployment", std::nullopt, LayerRange{0, 24}, false},
        {"desired but not verified yet", LayerRange{0, 24}, std::nullopt, false},
        {"both absent", std::nullopt, std::nullopt, false},
        {"exact match", LayerRange{0, 24}, LayerRange{0, 24}, false},
        {"verified off by one, threshold is >1", LayerRange{0, 24}, LayerRange{0, 25}, false},
        {"verified empty, desired one", LayerRange{0, 1}, LayerRange{5, 5}, false},
        {"diverges by two", LayerRange{0, 24}, LayerRange{0, 26}, true},
        {"verified shorter by ten", LayerRange{0, 24}, LayerRange{0, 14}, true},
        {"desired empty, verified one", LayerRange{5, 5}, LayerRange{0, 2}, true},
    });

    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.name);
        NodeRegistry registry;
        const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
        ASSERT_TRUE(registry.set_desired(rec.node_id, make_desired(1, tc.desired)));
        if (tc.verified.has_value()) {
            ASSERT_TRUE(registry.mark_verified(rec.node_id, 1, *tc.verified));
        }

        EXPECT_EQ(registry.placement_mismatch(rec.node_id), tc.expected_mismatch);
    }

    NodeRegistry registry;
    EXPECT_FALSE(registry.placement_mismatch("n999"));
}

TEST(NodeRegistryPlacement, PlacementMismatch_OldVerificationDoesNotApplyToNewDeployment) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    // Deployment 1: 24 layers, successfully verified.
    ASSERT_TRUE(registry.set_desired(rec.node_id, make_desired(1, LayerRange{0, 24})));
    ASSERT_TRUE(registry.mark_verified(rec.node_id, 1, LayerRange{0, 24}));
    EXPECT_FALSE(registry.placement_mismatch(rec.node_id));

    // Rebuild: deployment 2 wants 12 layers, not yet verified.
    ASSERT_TRUE(registry.set_desired(rec.node_id, make_desired(2, LayerRange{0, 12})));
    // The old verification (24) must not be treated as a mismatch with the new (12).
    EXPECT_FALSE(registry.placement_mismatch(rec.node_id));

    // Autopilot verifies the new deployment — now the comparison is valid.
    ASSERT_TRUE(registry.mark_verified(rec.node_id, 2, LayerRange{0, 12}));
    EXPECT_FALSE(registry.placement_mismatch(rec.node_id));

    // If the new verification reported 14 (diverges by 2) — mismatch.
    ASSERT_TRUE(registry.mark_verified(rec.node_id, 2, LayerRange{0, 14}));
    EXPECT_TRUE(registry.placement_mismatch(rec.node_id));
}

TEST(NodeRegistryPlacement, PlacementMismatch_IgnoresVerificationForOtherDeployment) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    // Desired is deployment 2, verification is from deployment 1.
    ASSERT_TRUE(registry.set_desired(rec.node_id, make_desired(2, LayerRange{0, 12})));
    ASSERT_TRUE(registry.mark_verified(rec.node_id, 1, LayerRange{0, 24}));

    // Different deployment_id: the verification is not applicable, no mismatch.
    EXPECT_FALSE(registry.placement_mismatch(rec.node_id));

    const auto found = registry.find(rec.node_id);
    ASSERT_TRUE(found.has_value());
    ASSERT_TRUE(found->verified_layers.has_value());
    EXPECT_EQ(found->verified_layers->deployment_id, 1U);  // not overwritten
}

}  // namespace
}  // namespace swarm::initiator