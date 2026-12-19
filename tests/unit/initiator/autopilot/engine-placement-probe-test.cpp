#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <optional>
#include <string>

#include "autopilot/engine_placement_probe.hpp"
#include "engine/engine.hpp"
#include "registry/node_registry.hpp"
#include "types/types.hpp"

namespace swarm::initiator::autopilot {
namespace {

constexpr types::DeploymentId kDeployment = 7;

void populate_registry(NodeRegistry& registry) {
    registry.register_initiator("agent-init", "initiator", MemoryBudget{8ULL * types::kGib, 8ULL * types::kGib},
                                NodeCaps{8U, 20'000'000'000ULL});
    registry.join("agent-2", "n2", NodeRole::Neighbor, MemoryBudget{8ULL * types::kGib, 8ULL * types::kGib},
                  NodeCaps{8U, 20'000'000'000ULL}, "10.0.0.2");
    registry.join("agent-3", "n3", NodeRole::Neighbor, MemoryBudget{8ULL * types::kGib, 8ULL * types::kGib},
                  NodeCaps{8U, 20'000'000'000ULL}, "10.0.0.3");
}

engine::EnginePlacementObservation cpu_observation(std::uint16_t layers = 2) {
    engine::EnginePlacementObservation observation;
    observation.deployment_id = kDeployment;
    observation.expected_layers = layers;
    observation.complete = true;
    for (std::uint16_t layer = 0; layer < layers; ++layer) {
        observation.layer_to_device.emplace(layer, "CPU");
        observation.layers.push_back(layer);
        observation.layer_devices.emplace_back("CPU");
    }
    observation.output_layer_device = "CPU";
    return observation;
}

TEST(EnginePlacementProbeTest, MapsCpuLayersToInitiator) {
    NodeRegistry registry;
    populate_registry(registry);
    const auto result = EnginePlacementProbe::from_observation(cpu_observation(), registry, kDeployment);

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->deployment_id, kDeployment);
    ASSERT_EQ(result->nodes.size(), 1U);
    EXPECT_EQ(result->nodes.front().node_id, "n1");
    EXPECT_EQ(result->nodes.front().range, (LayerRange{0U, 2U}));
    ASSERT_TRUE(result->output_node_id.has_value());
    EXPECT_EQ(*result->output_node_id, "n1");
}

TEST(EnginePlacementProbeTest, MapsRpcDevicesByEndpointNotByDeviceIndex) {
    NodeRegistry registry;
    populate_registry(registry);
    engine::EnginePlacementObservation observation;
    observation.deployment_id = kDeployment;
    observation.expected_layers = 4;
    observation.complete = true;
    observation.device_endpoints = {
        {"RPC0", "10.0.0.3:50052"},
        {"RPC1", "10.0.0.2:50052"},
    };
    observation.layer_to_device = {
        {0, "CPU"},
        {1, "RPC0"},
        {2, "RPC0"},
        {3, "RPC1"},
    };
    observation.output_layer_device = "RPC1";
    for (const auto& [layer, device] : observation.layer_to_device) {
        observation.layers.push_back(layer);
        observation.layer_devices.push_back(device);
    }

    const auto result = EnginePlacementProbe::from_observation(observation, registry, kDeployment);

    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(result->nodes.size(), 3U);
    EXPECT_EQ(result->nodes[0].node_id, "n1");
    EXPECT_EQ(result->nodes[0].range, (LayerRange{0U, 1U}));
    EXPECT_EQ(result->nodes[1].node_id, "n3");
    EXPECT_EQ(result->nodes[1].range, (LayerRange{1U, 3U}));
    EXPECT_EQ(result->nodes[2].node_id, "n2");
    EXPECT_EQ(result->nodes[2].range, (LayerRange{3U, 4U}));
    ASSERT_TRUE(result->output_node_id.has_value());
    EXPECT_EQ(*result->output_node_id, "n2");
}

TEST(EnginePlacementProbeTest, InitiatorWithoutLayersIsOmitted) {
    NodeRegistry registry;
    populate_registry(registry);
    engine::EnginePlacementObservation observation;
    observation.deployment_id = kDeployment;
    observation.expected_layers = 1;
    observation.complete = true;
    observation.device_endpoints = {{"RPC0", "10.0.0.2:50052"}};
    observation.layers = {0};
    observation.layer_devices = {"RPC0"};
    observation.output_layer_device = "RPC0";

    const auto result = EnginePlacementProbe::from_observation(observation, registry, kDeployment);

    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(result->nodes.size(), 1U);
    EXPECT_EQ(result->nodes.front().node_id, "n2");
    EXPECT_EQ(result->nodes.front().range, (LayerRange{0U, 1U}));
    ASSERT_TRUE(result->output_node_id.has_value());
    EXPECT_EQ(*result->output_node_id, "n2");
}

TEST(EnginePlacementProbeTest, RejectsUnknownOutputLayerDevice) {
    NodeRegistry registry;
    populate_registry(registry);
    auto observation = cpu_observation();
    observation.output_layer_device = "RPC9";
    EXPECT_FALSE(EnginePlacementProbe::from_observation(observation, registry, kDeployment).has_value());
}

TEST(EnginePlacementProbeTest, RejectsMissingOutputLayerPlacement) {
    NodeRegistry registry;
    populate_registry(registry);
    auto observation = cpu_observation();
    observation.output_layer_device.reset();
    EXPECT_FALSE(EnginePlacementProbe::from_observation(observation, registry, kDeployment).has_value());
}

TEST(EnginePlacementProbeTest, RejectsUnknownEndpoint) {
    NodeRegistry registry;
    populate_registry(registry);
    auto observation = cpu_observation();
    observation.device_endpoints = {{"RPC0", "10.0.0.99:50052"}};
    observation.layer_to_device[0] = "RPC0";
    observation.layer_devices[0] = "RPC0";

    EXPECT_FALSE(EnginePlacementProbe::from_observation(observation, registry, kDeployment).has_value());
}

TEST(EnginePlacementProbeTest, RejectsMissingInitiator) {
    NodeRegistry registry;
    registry.join("agent-2", "n2", NodeRole::Neighbor, MemoryBudget{8ULL * types::kGib, 8ULL * types::kGib},
                  NodeCaps{8U, 20'000'000'000ULL}, "10.0.0.2");

    EXPECT_FALSE(EnginePlacementProbe::from_observation(cpu_observation(), registry, kDeployment).has_value());
}

TEST(EnginePlacementProbeTest, RejectsAmbiguousEndpoint) {
    NodeRegistry registry;
    populate_registry(registry);
    registry.join("agent-4", "duplicate", NodeRole::Neighbor, MemoryBudget{8ULL * types::kGib, 8ULL * types::kGib},
                  NodeCaps{8U, 20'000'000'000ULL}, "10.0.0.2");
    engine::EnginePlacementObservation observation;
    observation.deployment_id = kDeployment;
    observation.expected_layers = 1;
    observation.complete = true;
    observation.device_endpoints = {{"RPC0", "10.0.0.2:50052"}};
    observation.layer_to_device = {{0, "RPC0"}};
    observation.output_layer_device = "RPC0";

    EXPECT_FALSE(EnginePlacementProbe::from_observation(observation, registry, kDeployment).has_value());
}

TEST(EnginePlacementProbeTest, RejectsStaleIncompleteOrErroredObservation) {
    NodeRegistry registry;
    populate_registry(registry);

    auto stale = cpu_observation();
    stale.deployment_id = kDeployment - 1;
    EXPECT_FALSE(EnginePlacementProbe::from_observation(stale, registry, kDeployment).has_value());

    auto zero = cpu_observation();
    zero.deployment_id = 0;
    EXPECT_FALSE(EnginePlacementProbe::from_observation(zero, registry, kDeployment).has_value());

    auto incomplete = cpu_observation();
    incomplete.complete = false;
    EXPECT_FALSE(EnginePlacementProbe::from_observation(incomplete, registry, kDeployment).has_value());

    auto errored = cpu_observation();
    errored.parse_error = true;
    EXPECT_FALSE(EnginePlacementProbe::from_observation(errored, registry, kDeployment).has_value());
}

TEST(EnginePlacementProbeTest, RejectsNonContiguousLayers) {
    NodeRegistry registry;
    populate_registry(registry);
    engine::EnginePlacementObservation observation;
    observation.deployment_id = kDeployment;
    observation.expected_layers = 3;
    observation.complete = true;
    observation.device_endpoints = {{"RPC0", "10.0.0.2:50052"}};
    observation.layer_to_device = {
        {0, "CPU"},
        {1, "RPC0"},
        {2, "CPU"},
    };
    observation.output_layer_device = "CPU";

    EXPECT_FALSE(EnginePlacementProbe::from_observation(observation, registry, kDeployment).has_value());
}

TEST(EnginePlacementProbeTest, RejectsMissingOrDuplicateLayerEntries) {
    NodeRegistry registry;
    populate_registry(registry);

    auto missing = cpu_observation();
    missing.layer_to_device.erase(1);
    EXPECT_FALSE(EnginePlacementProbe::from_observation(missing, registry, kDeployment).has_value());

    engine::EnginePlacementObservation duplicate;
    duplicate.deployment_id = kDeployment;
    duplicate.expected_layers = 2;
    duplicate.complete = true;
    duplicate.layers = {0, 0};
    duplicate.layer_devices = {"CPU", "CPU"};
    duplicate.output_layer_device = "CPU";
    EXPECT_FALSE(EnginePlacementProbe::from_observation(duplicate, registry, kDeployment).has_value());
}

TEST(EnginePlacementProbeTest, RejectsZeroExpectedLayers) {
    NodeRegistry registry;
    populate_registry(registry);
    auto observation = cpu_observation();
    observation.expected_layers = 0;
    EXPECT_FALSE(EnginePlacementProbe::from_observation(observation, registry, kDeployment).has_value());
}

}  // namespace
}  // namespace swarm::initiator::autopilot
