#include "registry/states.hpp"

#include <gtest/gtest.h>

#include <array>\n#include <chrono>
#include <string_view>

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

TEST(OperationPhase, ToStringCoversAllValues) {
    EXPECT_EQ(to_string(OperationPhase::Join), "join");
    EXPECT_EQ(to_string(OperationPhase::Heartbeat), "heartbeat");
    EXPECT_EQ(to_string(OperationPhase::RpcStart), "rpc_start");
    EXPECT_EQ(to_string(OperationPhase::ModelLoad), "model_load");
}

TEST(OperationPhase, ParseRoundTrips) {
    constexpr std::array phases{OperationPhase::Join, OperationPhase::Heartbeat, OperationPhase::RpcStart,
                                OperationPhase::ModelLoad};
    for (const auto phase : phases) {
        const auto parsed = parse_operation_phase(to_string(phase));
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(*parsed, phase);
    }
}

TEST(OperationPhase, ParseRejectsUnknownText) {
    constexpr std::array<std::string_view, 3> texts{"", "JOIN", "load"};
    for (const auto text : texts) {
        EXPECT_FALSE(parse_operation_phase(text).has_value()) << text;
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

TEST(AgentCommand, StringConversionRoundTripsAllCommands) {
    constexpr std::array commands{types::AgentCommand::Measure,   types::AgentCommand::Prepare,
                                  types::AgentCommand::Release,   types::AgentCommand::Message,
                                  types::AgentCommand::LeaveDone, types::AgentCommand::Disband};
    for (const auto command : commands) {
        const auto parsed = types::parse_agent_command(types::to_string(command));
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(*parsed, command);
    }
    EXPECT_FALSE(types::parse_agent_command("unknown").has_value());
}

TEST(DesiredState, DefaultIsMeasureWithNoDeploymentAndNoLayers) {
    const DesiredState state;
    EXPECT_EQ(state.deployment_id, kNoDeployment);
    EXPECT_FALSE(state.layers.has_value());
    EXPECT_EQ(state.action, types::Action::Measure);
    EXPECT_FALSE(state.rpc.has_value());
}

TEST(RpcLaunchParameters, StoresTheWireLaunchValues) {
    const RpcLaunchParameters parameters{
        .mem_limit_bytes = 8ULL * 1024ULL * 1024ULL * 1024ULL,
        .rpc_mem_mib = 4659,
        .threads = 8,
        .deadline = std::chrono::milliseconds{180000},
    };

    EXPECT_EQ(parameters.mem_limit_bytes, 8ULL * 1024ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(parameters.rpc_mem_mib, 4659U);
    EXPECT_EQ(parameters.threads, 8U);
    EXPECT_EQ(parameters.deadline, std::chrono::milliseconds{180000});
}

TEST(CommandResultStatus, ParsesAndSerializesAllStates) {
    constexpr std::array statuses{CommandResultStatus::Accepted, CommandResultStatus::Running,
                                  CommandResultStatus::Succeeded, CommandResultStatus::Failed};
    for (const auto status : statuses) {
        const auto parsed = parse_command_result_status(to_string(status));
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(*parsed, status);
    }
    EXPECT_FALSE(parse_command_result_status("unknown").has_value());
}

TEST(ObservedState, DefaultIsStoppedWithoutPort) {
    const ObservedState state;
    EXPECT_EQ(state.deployment_id, kNoDeployment);
    EXPECT_EQ(state.rpc_state, RpcState::Stopped);
    EXPECT_EQ(state.rpc_port, 0);
    EXPECT_EQ(state.seq, 0U);
}

TEST(BaseMeasurement, DefaultIsRamOnlyAndZeroRates) {
    const BaseMeasurement measurement;
    EXPECT_EQ(measurement.mode, BaseMeasurementMode::RamOnly);
    EXPECT_DOUBLE_EQ(measurement.prompt_tps, 0.0);
    EXPECT_DOUBLE_EQ(measurement.gen_tps, 0.0);
}

}  // namespace
}  // namespace swarm::initiator