#include <gtest/gtest.h>

#include <filesystem>
#include <iostream>
#include <string>

#include "autopilot/autopilot.hpp"
#include "autopilot/autopilot_config.hpp"
#include "loop/event_loop.hpp"
#include "loop/timer_service.hpp"
#include "registry/node_registry.hpp"
#include "types/types.hpp"

namespace swarm::initiator::autopilot {
namespace {

class AutopilotStateMachineTest : public ::testing::Test {
   protected:
    void SetUp() override {
        config.model_path = std::filesystem::path(TEST_DATA_DIR) / "gguf" / "two_layers.gguf";
        config.engine_executable = "llama-server";
        config.engine_port = 8081;

        loop_ = std::make_unique<EventLoop>([](const Event&) {});
        registry_ = std::make_unique<NodeRegistry>();
        timer_service_ = std::make_unique<TimerService>(*loop_);

        deps.loop = loop_.get();
        deps.registry = registry_.get();
        deps.timers = timer_service_.get();
        deps.dispatcher = nullptr;
        deps.engine = nullptr;
        deps.on_console_message = [this](std::string_view msg) { console_messages_ += msg; };

        autopilot_ = std::make_unique<Autopilot>(config, deps);
    }

    AutopilotConfig config;
    Autopilot::Dependencies deps;
    std::unique_ptr<EventLoop> loop_;
    std::unique_ptr<NodeRegistry> registry_;
    std::unique_ptr<TimerService> timer_service_;
    std::unique_ptr<Autopilot> autopilot_;
    std::string console_messages_;
};

TEST_F(AutopilotStateMachineTest, OnStartTransitionsThroughAllPhases) {
    // Register initiator node
    registry_->register_initiator("agent1", "initiator",
                                  MemoryBudget{8ULL * 1024 * 1024 * 1024, 8ULL * 1024 * 1024 * 1024},
                                  NodeCaps{8, 20000000000ULL});

    EXPECT_EQ(autopilot_->state(), types::SwarmState::Idle);

    autopilot_->on_start();
    std::cerr << "Messages: " << console_messages_ << '\n';

    // With stubs, all phases transition immediately except LoadingWeights
    // which waits for engine (not provided), so it stays in LoadingWeights
    EXPECT_EQ(autopilot_->state(), types::SwarmState::Deploying);
    EXPECT_EQ(autopilot_->phase(), types::DeployPhase::LoadingWeights);
    EXPECT_EQ(autopilot_->deployment_id(), 1u);
    const auto baseline = registry_->base_measurement();
    ASSERT_TRUE(baseline.has_value());
    EXPECT_EQ(baseline->mode, BaseMeasurementMode::RamAndSsd);
    EXPECT_DOUBLE_EQ(baseline->gen_tps, 0.0);
}

TEST_F(AutopilotStateMachineTest, OnStartIgnoredIfAlreadyDeploying) {
    autopilot_->on_start();
    EXPECT_EQ(autopilot_->deployment_id(), 1u);

    autopilot_->on_start();

    EXPECT_EQ(autopilot_->deployment_id(), 1u);
    EXPECT_TRUE(console_messages_.find("Model is already running") != std::string::npos);
}

TEST_F(AutopilotStateMachineTest, OnTimerWithStaleTimerIdForCurrentDeploymentIsIgnored) {
    autopilot_->on_start();
    EXPECT_EQ(autopilot_->state(), types::SwarmState::Deploying);
    const auto current_deployment_id = autopilot_->deployment_id();

    autopilot_->on_timer(999, current_deployment_id);

    EXPECT_EQ(autopilot_->state(), types::SwarmState::Deploying);
    EXPECT_EQ(autopilot_->deployment_id(), current_deployment_id);
}

TEST_F(AutopilotStateMachineTest, OnTimerWithStaleDeploymentIdIsIgnored) {
    autopilot_->on_start();
    const auto current_deployment_id = autopilot_->deployment_id();

    autopilot_->on_timer(99, current_deployment_id - 1);

    EXPECT_EQ(autopilot_->state(), types::SwarmState::Deploying);
    EXPECT_EQ(autopilot_->deployment_id(), current_deployment_id);
}

TEST_F(AutopilotStateMachineTest, DeploymentIdRemainsMonotonicAcrossFailedStarts) {
    autopilot_->on_start();
    const auto first_deployment_id = autopilot_->deployment_id();
    autopilot_->on_disband();

    ASSERT_EQ(autopilot_->state(), types::SwarmState::Idle);
    EXPECT_EQ(autopilot_->deployment_id(), first_deployment_id);
    ASSERT_TRUE(autopilot_->last_error_code().has_value());

    autopilot_->on_start();

    EXPECT_GT(autopilot_->deployment_id(), first_deployment_id);
    EXPECT_FALSE(autopilot_->last_error_code().has_value());
}

TEST_F(AutopilotStateMachineTest, OnDisbandAbortsOngoingDeployment) {
    autopilot_->on_start();
    EXPECT_EQ(autopilot_->state(), types::SwarmState::Deploying);

    const auto deployment_id = autopilot_->deployment_id();
    autopilot_->on_disband();

    EXPECT_EQ(autopilot_->state(), types::SwarmState::Idle);
    EXPECT_EQ(autopilot_->deployment_id(), deployment_id);
}

}  // namespace
}  // namespace swarm::initiator::autopilot