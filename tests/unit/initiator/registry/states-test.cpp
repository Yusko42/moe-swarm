#include <gtest/gtest.h>

#include <array>
#include <string_view>

#include "registry/states.hpp"

namespace swarm::initiator {
namespace {

TEST(NodeRole, ToStringCoversAllValues) {
    EXPECT_EQ(to_string(NodeRole::Initiator), "initiator");
    EXPECT_EQ(to_string(NodeRole::Neighbor), "neighbor");
}

TEST(NodeRole, ParseRoundTrips) {
    constexpr std::array roles{NodeRole::Initiator, NodeRole::Neighbor};
    for (const auto role : roles) {
        const auto parsed = parse_node_role(to_string(role));
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(*parsed, role);
    }
}

TEST(NodeRole, ParseRejectsUnknownText) {
    constexpr std::array<std::string_view, 4> texts{"", "INITIATOR", "peer", "initiator "};
    for (const auto text : texts) {
        EXPECT_FALSE(parse_node_role(text).has_value()) << text;
    }
}

TEST(NodeState, ToStringCoversAllValues) {
    EXPECT_EQ(to_string(NodeState::Connected), "connected");
    EXPECT_EQ(to_string(NodeState::InComposition), "in_composition");
    EXPECT_EQ(to_string(NodeState::Exit), "exit");
    EXPECT_EQ(to_string(NodeState::Unavailable), "unavailable");
}

TEST(NodeState, ParseRoundTrips) {
    constexpr std::array states{
        NodeState::Connected,
        NodeState::InComposition,
        NodeState::Exit,
        NodeState::Unavailable,
    };
    for (const auto state : states) {
        const auto parsed = parse_node_state(to_string(state));
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(*parsed, state);
    }
}

TEST(NodeState, ParseRejectsUnknownText) {
    constexpr std::array<std::string_view, 3> texts{"", "Connected", "in-composition"};
    for (const auto text : texts) {
        EXPECT_FALSE(parse_node_state(text).has_value()) << text;
    }
}

TEST(ModelState, ToStringCoversAllValues) {
    EXPECT_EQ(to_string(ModelState::NotStarted), "not_started");
    EXPECT_EQ(to_string(ModelState::Placing), "placing");
    EXPECT_EQ(to_string(ModelState::Ready), "ready");
    EXPECT_EQ(to_string(ModelState::Responding), "responding");
    EXPECT_EQ(to_string(ModelState::WaitingRebuild), "waiting_rebuild");
}

TEST(ModelState, ParseRoundTrips) {
    constexpr std::array states{
        ModelState::NotStarted,
        ModelState::Placing,
        ModelState::Ready,
        ModelState::Responding,
        ModelState::WaitingRebuild,
    };
    for (const auto state : states) {
        const auto parsed = parse_model_state(to_string(state));
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(*parsed, state);
    }
}

TEST(ModelState, ParseRejectsUnknownText) {
    constexpr std::array<std::string_view, 3> texts{"", "READY", "rebuild"};
    for (const auto text : texts) {
        EXPECT_FALSE(parse_model_state(text).has_value()) << text;
    }
}

TEST(Phase, ToStringCoversAllValues) {
    EXPECT_EQ(to_string(Phase::Join), "join");
    EXPECT_EQ(to_string(Phase::Heartbeat), "heartbeat");
    EXPECT_EQ(to_string(Phase::RpcStart), "rpc_start");
    EXPECT_EQ(to_string(Phase::ModelLoad), "model_load");
}

TEST(Phase, ParseRoundTrips) {
    constexpr std::array phases{Phase::Join, Phase::Heartbeat, Phase::RpcStart, Phase::ModelLoad};
    for (const auto phase : phases) {
        const auto parsed = parse_phase(to_string(phase));
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(*parsed, phase);
    }
}

TEST(Phase, ParseRejectsUnknownText) {
    constexpr std::array<std::string_view, 3> texts{"", "JOIN", "load"};
    for (const auto text : texts) {
        EXPECT_FALSE(parse_phase(text).has_value()) << text;
    }
}

TEST(BaseMeasurementMode, ToStringCoversAllValues) {
    EXPECT_EQ(to_string(BaseMeasurementMode::RamOnly), "ram_only");
    EXPECT_EQ(to_string(BaseMeasurementMode::RamAndSsd), "ram_and_ssd");
}

TEST(BaseMeasurementMode, ParseRoundTrips) {
    constexpr std::array modes{BaseMeasurementMode::RamOnly, BaseMeasurementMode::RamAndSsd};
    for (const auto mode : modes) {
        const auto parsed = parse_base_measurement_mode(to_string(mode));
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(*parsed, mode);
    }
}

TEST(BaseMeasurementMode, ParseRejectsUnknownText) {
    constexpr std::array<std::string_view, 3> texts{"", "RAM_ONLY", "ssd"};
    for (const auto text : texts) {
        EXPECT_FALSE(parse_base_measurement_mode(text).has_value()) << text;
    }
}

TEST(LayerRange, EmptyWhenFirstNotLessThanEnd) {
    EXPECT_TRUE((LayerRange{0, 0}).empty());
    EXPECT_TRUE((LayerRange{5, 5}).empty());
    EXPECT_TRUE((LayerRange{5, 4}).empty());
    EXPECT_FALSE((LayerRange{0, 1}).empty());
    EXPECT_FALSE((LayerRange{10, 34}).empty());
}

TEST(LayerRange, CountMatchesEndMinusFirstWhenNonEmpty) {
    EXPECT_EQ((LayerRange{0, 0}).count(), 0U);
    EXPECT_EQ((LayerRange{5, 5}).count(), 0U);
    EXPECT_EQ((LayerRange{5, 4}).count(), 0U);
    EXPECT_EQ((LayerRange{0, 1}).count(), 1U);
    EXPECT_EQ((LayerRange{10, 34}).count(), 24U);
}

TEST(LayerRange, EqualityComparesFirstAndEnd) {
    EXPECT_EQ((LayerRange{0, 24}), (LayerRange{0, 24}));
    EXPECT_NE((LayerRange{0, 24}), (LayerRange{0, 25}));
    EXPECT_NE((LayerRange{0, 24}), (LayerRange{1, 24}));
}

TEST(DesiredState, DefaultIsNoDeploymentAndNoLayers) {
    const DesiredState state;
    EXPECT_EQ(state.deployment_id, kNoDeployment);
    EXPECT_FALSE(state.layers.has_value());
}

TEST(ObservedState, DefaultIsStoppedWithoutMeasurements) {
    const ObservedState state;
    EXPECT_EQ(state.deployment_id, kNoDeployment);
    EXPECT_EQ(state.rpc_state, RpcState::Stopped);
    EXPECT_FALSE(state.layers.has_value());
    EXPECT_EQ(state.measurements.rtt_us, 0U);
    EXPECT_FALSE(state.measurements.work_share.has_value());
}

TEST(BaseMeasurement, DefaultIsRamOnlyAndZeroRates) {
    const BaseMeasurement measurement;
    EXPECT_EQ(measurement.mode, BaseMeasurementMode::RamOnly);
    EXPECT_DOUBLE_EQ(measurement.prompt_tps, 0.0);
    EXPECT_DOUBLE_EQ(measurement.gen_tps, 0.0);
}

}  // namespace
}  // namespace swarm::initiator