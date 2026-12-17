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

    std::string last_message;
    Autopilot::Dependencies deps;
    deps.on_console_message = [&last_message](std::string_view msg) { last_message = std::string(msg); };

    Autopilot autopilot(config, deps);

    EXPECT_EQ(autopilot.state(), types::SwarmState::Idle);
    EXPECT_EQ(autopilot.phase(), types::DeployPhase::Baseline);
    EXPECT_EQ(autopilot.deployment_id(), 0u);

    // Verify callback is wired (logic will be fleshed out in commit 2)
    autopilot.on_start();
    EXPECT_FALSE(last_message.empty());
}

}  // namespace
}  // namespace swarm::initiator::autopilot