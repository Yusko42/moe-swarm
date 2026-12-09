#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <optional>

#include "registry/node_registry.hpp"

namespace swarm::initiator {
namespace {

constexpr std::uint64_t kGib = 1024ULL * 1024ULL * 1024ULL;

DesiredState make_desired(std::optional<LayerRange> layers) {
    DesiredState state;
    state.deployment_id = kNoDeployment;
    state.layers = layers;
    return state;
}

TEST(NodeRegistryPlacement, MarkVerified_ReturnsTrueForKnownAndFalseForUnknown) {
    NodeRegistry registry;
    EXPECT_FALSE(registry.mark_verified("n999", LayerRange{0, 24}));

    const auto rec = registry.join("agent-1", "pc-1", 6 * kGib, "192.168.1.10");
    EXPECT_TRUE(registry.mark_verified(rec.node_id, LayerRange{0, 24}));

    const auto found = registry.find(rec.node_id);
    ASSERT_TRUE(found.has_value());
    ASSERT_TRUE(found->verified_layers.has_value());
    EXPECT_EQ(found->verified_layers->first, 0U);
    EXPECT_EQ(found->verified_layers->end, 24U);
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
        ASSERT_TRUE(registry.set_desired(rec.node_id, make_desired(tc.desired)));
        if (tc.verified.has_value()) {
            ASSERT_TRUE(registry.mark_verified(rec.node_id, *tc.verified));
        }

        EXPECT_EQ(registry.placement_mismatch(rec.node_id), tc.expected_mismatch);
    }

    NodeRegistry registry;
    EXPECT_FALSE(registry.placement_mismatch("n999"));
}

}  // namespace
}  // namespace swarm::initiator