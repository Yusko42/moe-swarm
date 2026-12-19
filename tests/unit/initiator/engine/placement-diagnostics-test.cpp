#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <string>
#include <string_view>

#include "engine/placement_diagnostics.hpp"

namespace swarm::initiator::engine {
namespace {

std::map<std::uint16_t, std::string> expected_layers() {
    return {{0, "CPU"}, {1, "CPU"}, {2, "CPU"}, {3, "RPC0"}, {4, "RPC0"}, {5, "RPC1"}};
}

constexpr std::string_view kCpuLines =
    "0.00.012.621 D load_tensors: layer   0 assigned to device CPU, is_swa = 0\n"
    "0.00.012.621 D load_tensors: layer   1 assigned to device CPU, is_swa = 0\n"
    "0.00.012.622 D load_tensors: layer   2 assigned to device CPU, is_swa = 0\n";

constexpr std::string_view kRpcLines =
    "0.00.093.797 I llama_prepare_model_devices: using device RPC0 (127.0.0.1:50063) (unknown id) - 5231 MiB "
    "free\n"
    "0.00.094.522 I llama_prepare_model_devices: using device RPC1 (127.0.0.1:50062) (unknown id) - 5231 MiB "
    "free\n"
    "0.00.096.505 D load_tensors: layer   0 assigned to device CPU, is_swa = 0\n"
    "0.00.096.506 D load_tensors: layer   1 assigned to device CPU, is_swa = 0\n"
    "0.00.096.506 D load_tensors: layer   2 assigned to device CPU, is_swa = 0\n"
    "0.00.096.507 D load_tensors: layer   3 assigned to device RPC0, is_swa = 0\n"
    "0.00.096.507 D load_tensors: layer   4 assigned to device RPC0, is_swa = 0\n"
    "0.00.096.508 D load_tensors: layer   5 assigned to device RPC1, is_swa = 0\n"
    "0.00.096.508 D load_tensors: layer   6 assigned to device RPC1, is_swa = 0\n";

TEST(PlacementLogParserTest, ParsesCpuOnlyAndKeepsOutputLayerSeparate) {
    PlacementLogParser parser{2, 7};
    parser.feed(kCpuLines);

    EXPECT_TRUE(parser.complete());
    EXPECT_FALSE(parser.parse_error());
    EXPECT_EQ(parser.deployment_id(), 7U);
    ASSERT_EQ(parser.layer_to_device().size(), 2U);
    EXPECT_EQ(parser.layer_to_device().at(0), "CPU");
    EXPECT_EQ(parser.layer_to_device().at(1), "CPU");
    EXPECT_FALSE(parser.layer_to_device().contains(2));
    ASSERT_TRUE(parser.output_layer_device().has_value());
    EXPECT_EQ(parser.output_layer_device().value(), "CPU");
}

TEST(PlacementLogParserTest, ParsesRpcDevicesByEndpointNotDeviceOrder) {
    PlacementLogParser parser{6};
    parser.feed(kRpcLines);

    EXPECT_TRUE(parser.complete());
    EXPECT_FALSE(parser.parse_error());
    ASSERT_EQ(parser.layer_to_device().size(), 6U);
    EXPECT_EQ(parser.layer_to_device().at(0), "CPU");
    EXPECT_EQ(parser.layer_to_device().at(3), "RPC0");
    EXPECT_EQ(parser.layer_to_device().at(4), "RPC0");
    EXPECT_EQ(parser.layer_to_device().at(5), "RPC1");
    EXPECT_EQ(parser.endpoint_for_device("RPC0"), "127.0.0.1:50063");
    EXPECT_EQ(parser.endpoint_for_device("RPC1"), "127.0.0.1:50062");
    ASSERT_TRUE(parser.output_layer_device().has_value());
    EXPECT_EQ(parser.output_layer_device().value(), "RPC1");
}

TEST(PlacementLogParserTest, HandlesArbitraryChunkingAndNoise) {
    std::string noisy;
    for (int i = 0; i < 10; ++i) {
        noisy += "0.00.000.001 D some_ggml_debug: unrelated tensor metadata\n";
    }
    noisy += std::string{kRpcLines};
    noisy += "load_tensors: offloaded 4/7 layers to GPU\n";

    PlacementLogParser byte_by_byte{6};
    for (const char value : noisy) {
        byte_by_byte.feed(std::string_view{&value, 1});
    }
    byte_by_byte.finish();

    EXPECT_TRUE(byte_by_byte.complete());
    EXPECT_FALSE(byte_by_byte.parse_error());
    EXPECT_EQ(byte_by_byte.layer_to_device(), expected_layers());
}

TEST(PlacementLogParserTest, DetectsConflictingLayerAssignment) {
    PlacementLogParser parser{2};
    parser.feed("0.00.000.001 D load_tensors: layer   0 assigned to device CPU, is_swa = 0\n");
    parser.feed("0.00.000.001 D load_tensors: layer   0 assigned to device RPC0, is_swa = 0\n");
    parser.feed("0.00.000.001 D load_tensors: layer   1 assigned to device CPU, is_swa = 0\n");

    EXPECT_TRUE(parser.parse_error());
    EXPECT_FALSE(parser.complete());
    EXPECT_EQ(parser.layer_to_device().at(0), "CPU");
}

TEST(PlacementLogParserTest, RepeatedSameAssignmentIsIdempotent) {
    PlacementLogParser parser{1};
    parser.feed("load_tensors: layer   0 assigned to device CPU, is_swa = 0\n");
    parser.feed("load_tensors: layer   0 assigned to device CPU, is_swa = 0\n");
    EXPECT_TRUE(parser.complete());
    EXPECT_FALSE(parser.parse_error());
}

TEST(PlacementLogParserTest, IncompleteOutputIsNotComplete) {
    PlacementLogParser parser{6};
    parser.feed(
        "0.00.096.505 D load_tensors: layer   0 assigned to device CPU, is_swa = 0\n"
        "0.00.096.506 D load_tensors: layer   1 assigned to device CPU, is_swa = 0\n");

    EXPECT_FALSE(parser.complete());
    EXPECT_FALSE(parser.parse_error());
    EXPECT_EQ(parser.layer_to_device().size(), 2U);
}

TEST(PlacementLogParserTest, OutputLayerIsNotRequiredForComplete) {
    PlacementLogParser parser{1};
    parser.feed("load_tensors: layer   0 assigned to device CPU, is_swa = 0\n");

    EXPECT_TRUE(parser.complete());
    EXPECT_FALSE(parser.output_layer_device().has_value());
}

TEST(PlacementLogParserTest, OutOfRangeLayerIsParseError) {
    PlacementLogParser parser{1};
    parser.feed(
        "load_tensors: layer   0 assigned to device CPU, is_swa = 0\n"
        "load_tensors: layer   2 assigned to device CPU, is_swa = 0\n");

    EXPECT_TRUE(parser.parse_error());
    EXPECT_FALSE(parser.complete());
}

TEST(PlacementLogParserTest, OverlongLineIsDiscardedAndParserRecovers) {
    PlacementLogParser parser{1};
    std::string huge(20'000, 'x');
    huge.push_back('\n');
    parser.feed(huge);
    parser.feed("load_tensors: layer   0 assigned to device CPU, is_swa = 0\n");

    EXPECT_TRUE(parser.complete());
    EXPECT_FALSE(parser.parse_error());
}

TEST(PlacementLogParserTest, HandlesCrLfLineEndings) {
    PlacementLogParser parser{1};
    parser.feed("load_tensors: layer   0 assigned to device CPU, is_swa = 0\r\n");

    EXPECT_TRUE(parser.complete());
    EXPECT_FALSE(parser.parse_error());
}

TEST(PlacementLogParserTest, FinishProcessesTrailingLineWithoutNewline) {
    PlacementLogParser parser{1};
    parser.feed("load_tensors: layer   0 assigned to device CPU, is_swa = 0");
    EXPECT_FALSE(parser.complete());
    parser.finish();
    EXPECT_TRUE(parser.complete());
    EXPECT_FALSE(parser.parse_error());
}

}  // namespace
}  // namespace swarm::initiator::engine
