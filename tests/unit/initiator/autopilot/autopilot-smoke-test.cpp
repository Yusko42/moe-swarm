#include <gtest/gtest.h>

#include "autopilot/autopilot.hpp"
#include "autopilot/autopilot_config.hpp"
#include "types/types.hpp"

namespace swarm::initiator::autopilot {
namespace {

TEST(AutopilotSmokeTest, InitialStateIsIdleWithZeroDeploymentId) {
    AutopilotConfig config;
    config.model_path = "/tmp/model.gguf";
    config.engine_executable = "llama-server";
    config.engine_port = 8081;

    // Dependencies intentionally left null for the smoke test:
    // the constructor must not touch them before on_start() is called.
    Autopilot::Dependencies deps;

    Autopilot autopilot(config, deps);

    EXPECT_EQ(autopilot.state(), types::SwarmState::Idle);
    EXPECT_EQ(autopilot.phase(), types::DeployPhase::Baseline);
    EXPECT_EQ(autopilot.deployment_id(), 0u);
}

}  // namespace
}  // namespace swarm::initiator::autopilot