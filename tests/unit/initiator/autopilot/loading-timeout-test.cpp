#include <gtest/gtest.h>

#include "autopilot/detail/loading_timeout.hpp"

namespace swarm::initiator::autopilot::detail {
namespace {

NodeRecord make_record(std::string id, std::uint64_t bandwidth) {
    NodeRecord record;
    record.node_id = std::move(id);
    record.observed.measurements.bandwidth_bps = bandwidth;
    return record;
}

TEST(LoadingTimeoutTest, UsesPerNodeLayerShareAndMeasuredBandwidth) {
    const std::vector<PlannedRange> ranges{
        {"n1", LayerRange{0U, 24U}},
        {"n2", LayerRange{24U, 36U}},
        {"n3", LayerRange{36U, 48U}},
    };
    const std::vector<NodeRecord> records{
        make_record("n1", 100'000'000ULL),
        make_record("n2", 200'000'000ULL),
        make_record("n3", 100'000'000ULL),
    };

    const auto timeout = estimate_loading_timeout(4'800'000'000ULL, 48U, ranges, records, "n1");

    ASSERT_TRUE(timeout.has_value());
    EXPECT_EQ(timeout->count(), 57'000LL);
}

TEST(LoadingTimeoutTest, UsesConservativeBandwidthWhenMeasurementIsMissing) {
    const std::vector<PlannedRange> ranges{{"n1", LayerRange{0U, 24U}},
                                           {"n2", LayerRange{24U, 48U}}};
    const std::vector<NodeRecord> records{make_record("n2", 0U)};

    const auto timeout = estimate_loading_timeout(4'800'000'000ULL, 48U, ranges, records, "n1");

    ASSERT_TRUE(timeout.has_value());
    EXPECT_EQ(timeout->count(), 66'000LL);
}

TEST(LoadingTimeoutTest, UsesOnlyFixedOverheadWhenNoRemoteLayersAreAssigned) {
    const std::vector<PlannedRange> ranges{{"n1", LayerRange{0U, 48U}}};
    const std::vector<NodeRecord> records;

    const auto timeout = estimate_loading_timeout(4'800'000'000ULL, 48U, ranges, records, "n1");

    ASSERT_TRUE(timeout.has_value());
    EXPECT_EQ(*timeout, kLoadingTimeoutOverhead);
}

TEST(LoadingTimeoutTest, RejectsIncompleteTopologyAndInvalidModelDimensions) {
    const std::vector<PlannedRange> ranges{{"n2", LayerRange{0U, 48U}}};
    const std::vector<NodeRecord> records;

    EXPECT_FALSE(estimate_loading_timeout(1024U, 48U, ranges, records, "n1").has_value());
    EXPECT_FALSE(estimate_loading_timeout(1024U, 0U, ranges, records, "n1").has_value());
    EXPECT_FALSE(estimate_loading_timeout(0U, 48U, ranges, records, "n1").has_value());
}

}  // namespace
}  // namespace swarm::initiator::autopilot::detail
