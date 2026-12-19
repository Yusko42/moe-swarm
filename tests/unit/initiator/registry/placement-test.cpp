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
    ASSERT_TRUE(registry.mark_left(rec.node_id));

    EXPECT_FALSE(registry.mark_verified(rec.node_id, 1, LayerRange{0, 24}));
    EXPECT_FALSE(registry.find(rec.node_id)->verified_layers.has_value());
}

TEST(NodeRegistryPlacement, PlacementMismatchRequiresExactRangeMatch) {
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
        {"verified off by one", LayerRange{0, 24}, LayerRange{0, 25}, true},
        {"verified empty, desired one", LayerRange{0, 1}, LayerRange{5, 5}, true},
        {"same count, different boundaries", LayerRange{0, 24}, LayerRange{1, 25}, true},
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

    // Deployment 1 was verified before the rebuild starts.
    ASSERT_TRUE(registry.set_desired(rec.node_id, make_desired(1, LayerRange{0, 24})));
    ASSERT_TRUE(registry.mark_verified(rec.node_id, 1, LayerRange{0, 24}));

    // Autopilot switches to deployment 2. The old verification is not erased
    // by set_desired: a Lost node during a rebuild must still be shown with
    // its last known placement.
    ASSERT_TRUE(registry.set_desired(rec.node_id, make_desired(2, LayerRange{0, 12})));

    const auto found = registry.find(rec.node_id);
    ASSERT_TRUE(found.has_value());
    ASSERT_TRUE(found->verified_layers.has_value());
    EXPECT_EQ(found->verified_layers->deployment_id, 1U);  // preserved for display

    // Mismatch check: verification belongs to deployment 1, desired is 2 —
    // not comparable, no mismatch.
    EXPECT_FALSE(registry.placement_mismatch(rec.node_id));

    // A late verification from deployment 1 after the switch is stale and
    // must not touch the record.
    EXPECT_FALSE(registry.mark_verified(rec.node_id, 1, LayerRange{0, 24}));
    EXPECT_EQ(registry.find(rec.node_id)->verified_layers->deployment_id, 1U);

    // After the new deployment is verified, the comparison becomes valid.
    ASSERT_TRUE(registry.mark_verified(rec.node_id, 2, LayerRange{0, 12}));
    EXPECT_FALSE(registry.placement_mismatch(rec.node_id));
}

TEST(NodeRegistryPlacement, WorkShare_DerivedFromVerifiedLayers) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    // No verification yet: no share.
    EXPECT_FALSE(registry.work_share(rec.node_id, 48).has_value());

    // Verified 24 of 48 layers: 0.5.
    ASSERT_TRUE(registry.set_desired(rec.node_id, make_desired(1, LayerRange{0, 24})));
    ASSERT_TRUE(registry.mark_verified(rec.node_id, 1, LayerRange{0, 24}));
    const auto share = registry.work_share(rec.node_id, 48);
    ASSERT_TRUE(share.has_value());
    EXPECT_DOUBLE_EQ(*share, 0.5);

    // Zero total layers is invalid input.
    EXPECT_FALSE(registry.work_share(rec.node_id, 0).has_value());

    // Unknown node: nullopt.
    EXPECT_FALSE(registry.work_share("n999", 48).has_value());

    // The share is based on verified_layers only; a deployment change does not
    // invalidate it here (display decides whether it is still relevant).
    ASSERT_TRUE(registry.set_desired(rec.node_id, make_desired(2, LayerRange{0, 12})));
    const auto stale_share = registry.work_share(rec.node_id, 48);
    ASSERT_TRUE(stale_share.has_value());
    EXPECT_DOUBLE_EQ(*stale_share, 0.5);

    // After re-verification for the new deployment: 12/48 = 0.25.
    ASSERT_TRUE(registry.mark_verified(rec.node_id, 2, LayerRange{0, 12}));
    const auto new_share = registry.work_share(rec.node_id, 48);
    ASSERT_TRUE(new_share.has_value());
    EXPECT_DOUBLE_EQ(*new_share, 0.25);
}

TEST(NodeRegistryPlacement, MarkVerified_RejectsLateVerificationFromOlderDeployment) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    // Deployment 7 verified.
    ASSERT_TRUE(registry.set_desired(rec.node_id, make_desired(7, LayerRange{0, 24})));
    ASSERT_TRUE(registry.mark_verified(rec.node_id, 7, LayerRange{0, 24}));

    // Deployment 8 desired and verified.
    ASSERT_TRUE(registry.set_desired(rec.node_id, make_desired(8, LayerRange{0, 12})));
    ASSERT_TRUE(registry.mark_verified(rec.node_id, 8, LayerRange{0, 12}));

    // Late verification from deployment 7 arrives: must be rejected.
    EXPECT_FALSE(registry.mark_verified(rec.node_id, 7, LayerRange{0, 24}));

    const auto found = registry.find(rec.node_id);
    ASSERT_TRUE(found.has_value());
    ASSERT_TRUE(found->verified_layers.has_value());
    EXPECT_EQ(found->verified_layers->deployment_id, 8U);
    EXPECT_EQ(found->verified_layers->range.end, 12U);
}

TEST(NodeRegistryPlacement, MarkVerified_RejectsVerificationOlderThanDesired) {
    NodeRegistry registry;
    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");

    ASSERT_TRUE(registry.set_desired(rec.node_id, make_desired(8, LayerRange{0, 12})));
    // Verification from deployment 7 arrives while desired is 8: irrelevant.
    EXPECT_FALSE(registry.mark_verified(rec.node_id, 7, LayerRange{0, 24}));
    EXPECT_FALSE(registry.find(rec.node_id)->verified_layers.has_value());
}

}  // namespace
}  // namespace swarm::initiator