#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <optional>

#include "autopilot/detail/baseline_mode.hpp"
#include "autopilot/detail/memory_verification.hpp"
#include "autopilot/detail/placement_verification.hpp"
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
            auto record =
                registry_.join(name, name, NodeRole::Neighbor, MemoryBudget{8ULL * types::kGib, 16ULL * types::kGib},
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

TEST(BaselineModeTest, UsesRamOnlyWhenModelFitsMemoryBudget) {
    EXPECT_EQ(detail::baseline_load_mode(std::uint64_t{1024U}, 2048U), engine::LoadMode::None);
    EXPECT_EQ(detail::baseline_measurement_mode(engine::LoadMode::None), BaseMeasurementMode::RamOnly);
}

TEST(BaselineModeTest, UsesMmapWhenModelExceedsMemoryBudget) {
    EXPECT_EQ(detail::baseline_load_mode(std::uint64_t{2048U}, 1024U), engine::LoadMode::Mmap);
    EXPECT_EQ(detail::baseline_measurement_mode(engine::LoadMode::Mmap), BaseMeasurementMode::RamAndSsd);
}

TEST(BaselineModeTest, UsesMmapWhenMemoryBudgetOrModelSizeIsUnknown) {
    EXPECT_EQ(detail::baseline_load_mode(std::uint64_t{1024U}, 0U), engine::LoadMode::Mmap);
    EXPECT_EQ(detail::baseline_load_mode(std::nullopt, 2048U), engine::LoadMode::Mmap);
}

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

TEST(PlacementProbeResultTest, RejectsResultFromAnotherDeployment) {
    const PlacementProbeResult result{.deployment_id = 6, .nodes = {ObservedLayers{"n1", LayerRange{0U, 4U}}}};

    EXPECT_FALSE(detail::belongs_to_deployment(result, 7));
    EXPECT_TRUE(detail::belongs_to_deployment(result, 6));
}

TEST_F(AutopilotVerifyTest, InitiatorMemoryTelemetryIsRequiredWhenItOwnsLayers) {
    const auto nodes = registry_.snapshot();
    const auto initiator = std::find_if(nodes.begin(), nodes.end(),
                                        [](const NodeRecord& node) { return node.role == NodeRole::Initiator; });
    ASSERT_NE(initiator, nodes.end());

    const std::vector<std::string> expected{initiator->node_id};
    const auto failure = detail::verify_memory_telemetry(expected, nodes, kDeployment);

    ASSERT_TRUE(failure.has_value());
    EXPECT_EQ(failure->node_id, initiator->node_id);
    EXPECT_EQ(failure->reason, "stale_memory_telemetry");
}

TEST_F(AutopilotVerifyTest, InitiatorMemoryTelemetryForCurrentDeploymentIsAccepted) {
    const auto nodes = registry_.snapshot();
    const auto initiator = std::find_if(nodes.begin(), nodes.end(),
                                        [](const NodeRecord& node) { return node.role == NodeRole::Initiator; });
    ASSERT_NE(initiator, nodes.end());
    ASSERT_TRUE(registry_.update_memory_telemetry(initiator->node_id, kDeployment,
                                                  MemoryTelemetry{
                                                      .current_bytes = 700U,
                                                      .limit_bytes = 1000U,
                                                      .peak_bytes = 900U,
                                                  }));

    const std::vector<std::string> expected{initiator->node_id};
    EXPECT_FALSE(detail::verify_memory_telemetry(expected, registry_.snapshot(), kDeployment).has_value());
}

TEST_F(AutopilotVerifyTest, MemoryTelemetryForCurrentDeploymentIsAccepted) {
    NodeRecord node;
    node.node_id = neighbours_.front();
    node.observed.memory_deployment_id = kDeployment;
    node.observed.memory_current_bytes = 700U;
    node.observed.memory_limit_bytes = 1000U;
    node.observed.memory_peak_bytes = 900U;

    const std::vector<std::string> expected{node.node_id};
    EXPECT_FALSE(detail::verify_memory_telemetry(expected, {node}, kDeployment).has_value());
}

TEST_F(AutopilotVerifyTest, MissingMemoryPeakIsRejected) {
    NodeRecord node;
    node.node_id = neighbours_.front();
    node.observed.memory_deployment_id = kDeployment;
    node.observed.memory_limit_bytes = 1000U;

    const std::vector<std::string> expected{node.node_id};
    const auto failure = detail::verify_memory_telemetry(expected, {node}, kDeployment);

    ASSERT_TRUE(failure.has_value());
    EXPECT_EQ(failure->code, types::ErrorCode::CgroupUnavailable);
    EXPECT_EQ(failure->reason, "memory_telemetry_incomplete");
}

TEST_F(AutopilotVerifyTest, MemoryTelemetryFromPreviousDeploymentIsRejected) {
    NodeRecord node;
    node.node_id = neighbours_.front();
    node.observed.memory_deployment_id = kDeployment - 1;
    node.observed.memory_limit_bytes = 1000U;
    node.observed.memory_peak_bytes = 900U;

    const std::vector<std::string> expected{node.node_id};
    const auto failure = detail::verify_memory_telemetry(expected, {node}, kDeployment);

    ASSERT_TRUE(failure.has_value());
    EXPECT_EQ(failure->code, types::ErrorCode::CgroupUnavailable);
    EXPECT_EQ(failure->reason, "stale_memory_telemetry");
}

TEST_F(AutopilotVerifyTest, MemoryPeakAboveReportedLimitIsRejected) {
    NodeRecord node;
    node.node_id = neighbours_.front();
    node.observed.memory_deployment_id = kDeployment;
    node.observed.memory_limit_bytes = 1000U;
    node.observed.memory_peak_bytes = 1001U;

    const std::vector<std::string> expected{node.node_id};
    const auto failure = detail::verify_memory_telemetry(expected, {node}, kDeployment);

    ASSERT_TRUE(failure.has_value());
    EXPECT_EQ(failure->code, types::ErrorCode::InsufficientMemory);
    EXPECT_EQ(failure->reason, "memory_limit_exceeded");
}

TEST_F(AutopilotVerifyTest, LateVerificationOfOldDeploymentIsIgnored) {
    const auto& node_id = neighbours_.front();
    ASSERT_TRUE(registry_.mark_verified(node_id, kDeployment + 1, LayerRange{0U, 15U}));
    EXPECT_FALSE(registry_.mark_verified(node_id, kDeployment, LayerRange{0U, 3U}));
    EXPECT_FALSE(registry_.placement_mismatch(node_id));
}

}  // namespace
}  // namespace swarm::initiator::autopilot