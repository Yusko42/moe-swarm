#include <gtest/gtest.h>

#include "autopilot/detail/planner_bridge.hpp"
#include "registry/node_registry.hpp"
#include "types/types.hpp"

namespace swarm::initiator::autopilot {
namespace {

// Verification contract (§4.6): the recorded placement is bound to the
// deployment id, and a divergence above the threshold cancels the deployment.
class AutopilotVerifyTest : public ::testing::Test {
   protected:
    void SetUp() override {
        registry_.register_initiator("a1", "initiator", MemoryBudget{8ULL * types::kGib, 16ULL * types::kGib},
                                     NodeCaps{8U, 20'000'000'000ULL});
        for (const auto& name : {std::string{"n2"}, std::string{"n3"}}) {
            auto record = registry_.join(name, name, NodeRole::Neighbor,
                                         MemoryBudget{8ULL * types::kGib, 16ULL * types::kGib},
                                         NodeCaps{8U, 20'000'000'000ULL}, "10.0.0.2");
            DesiredState desired;
            desired.deployment_id = kDeployment;
            desired.layers = LayerRange{0U, 15U};
            registry_.set_desired(record.node_id, desired);
            neighbours_.push_back(record.node_id);
        }
    }

    static constexpr types::DeploymentId kDeployment = 7;
    NodeRegistry registry_;
    std::vector<std::string> neighbours_;
};

TEST_F(AutopilotVerifyTest, MatchingPlacementIsAccepted) {
    for (const auto& node_id : neighbours_) {
        EXPECT_TRUE(registry_.mark_verified(node_id, kDeployment, LayerRange{0U, 15U}));
        EXPECT_FALSE(registry_.placement_mismatch(node_id));
    }
}

TEST_F(AutopilotVerifyTest, DivergenceAboveThresholdIsRejected) {
    const auto& node_id = neighbours_.front();
    ASSERT_TRUE(registry_.mark_verified(node_id, kDeployment, LayerRange{0U, 12U}));
    EXPECT_TRUE(registry_.placement_mismatch(node_id));
}

TEST_F(AutopilotVerifyTest, DivergenceOfOneLayerIsTolerated) {
    const auto& node_id = neighbours_.front();
    ASSERT_TRUE(registry_.mark_verified(node_id, kDeployment, LayerRange{0U, 14U}));
    EXPECT_FALSE(registry_.placement_mismatch(node_id));
}

TEST_F(AutopilotVerifyTest, LateVerificationOfOldDeploymentIsIgnored) {
    const auto& node_id = neighbours_.front();
    ASSERT_TRUE(registry_.mark_verified(node_id, kDeployment + 1, LayerRange{0U, 15U}));
    EXPECT_FALSE(registry_.mark_verified(node_id, kDeployment, LayerRange{0U, 3U}));
    EXPECT_FALSE(registry_.placement_mismatch(node_id));
}

}  // namespace
}  // namespace swarm::initiator::autopilot