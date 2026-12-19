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

// Verification contract (§5): the recorded placement is bound to the
// deployment id, and any divergence from the planned range cancels deployment.
constexpr types::DeploymentId kDeployment = 7;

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

TEST_F(AutopilotVerifyTest, DivergenceIsRejected) {
    const auto& node_id = neighbours_.front();
    ASSERT_TRUE(registry_.mark_verified(node_id, kDeployment, LayerRange{0U, 12U}));
    EXPECT_TRUE(registry_.placement_mismatch(node_id));
}

TEST_F(AutopilotVerifyTest, DivergenceOfOneLayerIsRejected) {
    const auto& node_id = neighbours_.front();
    ASSERT_TRUE(registry_.mark_verified(node_id, kDeployment, LayerRange{0U, 14U}));
    EXPECT_TRUE(registry_.placement_mismatch(node_id));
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

TEST_F(AutopilotVerifyTest, StaleHeartbeatAfterGenerationIsRejected) {
    NodeRecord node;
    node.node_id = neighbours_.front();
    node.observed.seq = 5;
    node.observed.memory_deployment_id = kDeployment;
    node.observed.memory_current_bytes = 700U;
    node.observed.memory_limit_bytes = 1000U;
    node.observed.memory_peak_bytes = 900U;

    const std::vector<std::string> expected{node.node_id};
    const auto failure =
        detail::verify_memory_telemetry(expected, {node}, kDeployment, {{node.node_id, std::uint64_t{5}}});
    ASSERT_TRUE(failure.has_value());
    EXPECT_EQ(failure->code, types::ErrorCode::CgroupUnavailable);
    EXPECT_EQ(failure->reason, "stale_heartbeat_after_generation");

    node.observed.seq = 6;
    EXPECT_FALSE(
        detail::verify_memory_telemetry(expected, {node}, kDeployment, {{node.node_id, std::uint64_t{5}}}).has_value());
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

std::vector<detail::PlannedRange> planned() {
    return {{"n1", LayerRange{0U, 10U}}, {"n2", LayerRange{10U, 25U}}, {"n3", LayerRange{25U, 40U}}};
}

TEST(PlacementVerificationTest, MatchingProbeIsAccepted) {
    const PlacementProbeResult result{
        .deployment_id = kDeployment,
        .nodes = {{"n1", LayerRange{0U, 10U}}, {"n2", LayerRange{10U, 25U}}, {"n3", LayerRange{25U, 40U}}},
    };
    EXPECT_FALSE(detail::verify_placement_probe(result, kDeployment, planned(), 40).has_value());
}

TEST(PlacementVerificationTest, RejectsDeploymentIdMismatch) {
    const PlacementProbeResult result{
        .deployment_id = kDeployment - 1,
        .nodes = {{"n1", LayerRange{0U, 10U}}, {"n2", LayerRange{10U, 25U}}, {"n3", LayerRange{25U, 40U}}},
    };
    const auto failure = detail::verify_placement_probe(result, kDeployment, planned(), 40);
    ASSERT_TRUE(failure.has_value());
    EXPECT_EQ(failure->reason, "deployment_mismatch");
}

TEST(PlacementVerificationTest, RejectsEmptyNodes) {
    const PlacementProbeResult result{.deployment_id = kDeployment, .nodes = {}};
    EXPECT_TRUE(detail::verify_placement_probe(result, kDeployment, planned(), 40).has_value());
}

TEST(PlacementVerificationTest, RejectsMissingExtraAndDuplicateNodes) {
    const auto base = planned();
    {
        PlacementProbeResult result{.deployment_id = kDeployment,
                                    .nodes = {{"n1", LayerRange{0U, 10U}}, {"n2", LayerRange{10U, 25U}}}};
        const auto failure = detail::verify_placement_probe(result, kDeployment, base, 40);
        ASSERT_TRUE(failure.has_value());
        EXPECT_EQ(failure->reason, "missing_node");
    }
    {
        PlacementProbeResult result{.deployment_id = kDeployment,
                                    .nodes = {{"n1", LayerRange{0U, 10U}},
                                              {"n2", LayerRange{10U, 25U}},
                                              {"n3", LayerRange{25U, 40U}},
                                              {"n4", LayerRange{40U, 41U}}}};
        const auto failure = detail::verify_placement_probe(result, kDeployment, base, 41);
        ASSERT_TRUE(failure.has_value());
        EXPECT_EQ(failure->reason, "unexpected_node");
    }
    {
        PlacementProbeResult result{
            .deployment_id = kDeployment,
            .nodes = {{"n1", LayerRange{0U, 10U}}, {"n1", LayerRange{10U, 25U}}, {"n3", LayerRange{25U, 40U}}}};
        const auto failure = detail::verify_placement_probe(result, kDeployment, base, 40);
        ASSERT_TRUE(failure.has_value());
        EXPECT_EQ(failure->reason, "duplicate_node");
    }
}

TEST(PlacementVerificationTest, RejectsEmptyOrOutOfBoundsRange) {
    const auto base = planned();
    {
        PlacementProbeResult result{
            .deployment_id = kDeployment,
            .nodes = {{"n1", LayerRange{0U, 0U}}, {"n2", LayerRange{10U, 25U}}, {"n3", LayerRange{25U, 40U}}}};
        const auto failure = detail::verify_placement_probe(result, kDeployment, base, 40);
        ASSERT_TRUE(failure.has_value());
        EXPECT_EQ(failure->reason, "empty_range");
    }
    {
        PlacementProbeResult result{
            .deployment_id = kDeployment,
            .nodes = {{"n1", LayerRange{0U, 10U}}, {"n2", LayerRange{10U, 25U}}, {"n3", LayerRange{25U, 41U}}}};
        const auto failure = detail::verify_placement_probe(result, kDeployment, base, 40);
        ASSERT_TRUE(failure.has_value());
        EXPECT_EQ(failure->reason, "range_out_of_bounds");
    }
}

TEST(PlacementVerificationTest, RejectsOverlappingNonContiguousAndIncompleteCoverage) {
    const auto base = planned();
    {
        PlacementProbeResult result{
            .deployment_id = kDeployment,
            .nodes = {{"n1", LayerRange{0U, 12U}}, {"n2", LayerRange{10U, 25U}}, {"n3", LayerRange{25U, 40U}}}};
        const auto failure = detail::verify_placement_probe(result, kDeployment, base, 40);
        ASSERT_TRUE(failure.has_value());
        EXPECT_EQ(failure->reason, "overlapping_ranges");
    }
    {
        PlacementProbeResult result{
            .deployment_id = kDeployment,
            .nodes = {{"n1", LayerRange{0U, 9U}}, {"n2", LayerRange{10U, 25U}}, {"n3", LayerRange{25U, 40U}}}};
        const auto failure = detail::verify_placement_probe(result, kDeployment, base, 40);
        ASSERT_TRUE(failure.has_value());
        EXPECT_EQ(failure->reason, "non_contiguous_coverage");
    }
    {
        PlacementProbeResult result{
            .deployment_id = kDeployment,
            .nodes = {{"n1", LayerRange{0U, 10U}}, {"n2", LayerRange{10U, 25U}}, {"n3", LayerRange{25U, 39U}}}};
        const auto failure = detail::verify_placement_probe(result, kDeployment, base, 40);
        ASSERT_TRUE(failure.has_value());
        EXPECT_EQ(failure->reason, "incomplete_coverage");
    }
}

TEST(PlacementVerificationTest, RejectsOneLayerPlanMismatch) {
    auto ranges = planned();
    ranges[1].range = LayerRange{11U, 25U};
    const PlacementProbeResult result{
        .deployment_id = kDeployment,
        .nodes = {{"n1", LayerRange{0U, 10U}}, {"n2", LayerRange{10U, 25U}}, {"n3", LayerRange{25U, 40U}}},
    };
    const auto failure = detail::verify_placement_probe(result, kDeployment, ranges, 40);
    ASSERT_TRUE(failure.has_value());
    EXPECT_EQ(failure->reason, "range_mismatch");
    EXPECT_EQ(failure->node_id, "n2");
}

TEST(PlacementVerificationTest, RejectsOutputLayerNodeMismatch) {
    const PlacementProbeResult result{
        .deployment_id = kDeployment,
        .nodes = {{"n1", LayerRange{0U, 10U}}, {"n2", LayerRange{10U, 25U}}, {"n3", LayerRange{25U, 40U}}},
        .output_node_id = "n2",
    };
    const auto failure = detail::verify_placement_probe(result, kDeployment, planned(), 40, std::string{"n3"});
    ASSERT_TRUE(failure.has_value());
    EXPECT_EQ(failure->reason, "output_node_mismatch");
    EXPECT_EQ(failure->expected_output_node, "n3");
    EXPECT_EQ(failure->observed_output_node, "n2");

    const PlacementProbeResult missing_output{
        .deployment_id = kDeployment,
        .nodes = {{"n1", LayerRange{0U, 10U}}, {"n2", LayerRange{10U, 25U}}, {"n3", LayerRange{25U, 40U}}},
    };
    const auto missing = detail::verify_placement_probe(missing_output, kDeployment, planned(), 40, std::string{"n3"});
    ASSERT_TRUE(missing.has_value());
    EXPECT_EQ(missing->reason, "output_node_mismatch");
}

TEST(PlacementVerificationTest, OutputLayerCheckIsOptionalForLegacyCallers) {
    const PlacementProbeResult result{
        .deployment_id = kDeployment,
        .nodes = {{"n1", LayerRange{0U, 10U}}, {"n2", LayerRange{10U, 25U}}, {"n3", LayerRange{25U, 40U}}},
    };
    EXPECT_FALSE(detail::verify_placement_probe(result, kDeployment, planned(), 40).has_value());
}

}  // namespace
}  // namespace swarm::initiator::autopilot