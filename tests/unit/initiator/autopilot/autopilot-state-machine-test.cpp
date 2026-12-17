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

        loop_ = std::make_unique<EventLoop>([this](const Event& event) {
            if (const auto* timer = std::get_if<TimerExpired>(&event); timer != nullptr && autopilot_ != nullptr) {
                autopilot_->on_timer(timer->timer_id, timer->deployment_id);
            }
        });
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

TEST_F(AutopilotStateMachineTest, DeploymentIdIsPreservedDuringDisband) {
    autopilot_->on_start();
    const auto deployment_id = autopilot_->deployment_id();

    autopilot_->on_disband();

    EXPECT_EQ(autopilot_->state(), types::SwarmState::Disbanding);
    EXPECT_EQ(autopilot_->deployment_id(), deployment_id);
    EXPECT_FALSE(autopilot_->last_error_code().has_value());
}

TEST_F(AutopilotStateMachineTest, DisbandPublishesCommandAndWaitsForNeighborResult) {
    const auto neighbor = registry_->join("agent-neighbor", "neighbor", 8ULL * 1024 * 1024 * 1024, "127.0.0.1");
    bool shutdown_called = false;
    deps.on_shutdown = [&shutdown_called] { shutdown_called = true; };
    autopilot_ = std::make_unique<Autopilot>(config, deps);

    autopilot_->on_disband();

    EXPECT_EQ(autopilot_->state(), types::SwarmState::Disbanding);
    EXPECT_FALSE(shutdown_called);
    const auto updated = registry_->find(neighbor.node_id);
    ASSERT_TRUE(updated.has_value());
    EXPECT_EQ(updated->desired.action, types::AgentCommand::Disband);
    EXPECT_GT(updated->desired.command_id, 0U);
}

TEST_F(AutopilotStateMachineTest, DisbandCompletesAfterSucceededCommandResult) {
    const auto neighbor = registry_->join("agent-neighbor", "neighbor", 8ULL * 1024 * 1024 * 1024, "127.0.0.1");
    bool shutdown_called = false;
    deps.on_shutdown = [this, &shutdown_called] {
        shutdown_called = true;
        loop_->stop();
    };
    autopilot_ = std::make_unique<Autopilot>(config, deps);

    autopilot_->on_disband();
    const auto desired = registry_->find(neighbor.node_id);
    ASSERT_TRUE(desired.has_value());
    ASSERT_EQ(desired->desired.action, types::AgentCommand::Disband);

    ObservedState observed;
    observed.seq = 1;
    observed.command_results.push_back(CommandResult{
        .command_id = desired->desired.command_id,
        .status = CommandResultStatus::Succeeded,
        .error = std::nullopt,
    });
    EXPECT_EQ(registry_->observe(neighbor.node_id, observed), ObserveResult::Ok);

    loop_->run();
    EXPECT_TRUE(shutdown_called);
}

TEST_F(AutopilotStateMachineTest, DisbandWithoutNeighborsShutsDownImmediately) {
    bool shutdown_called = false;
    deps.on_shutdown = [&shutdown_called] { shutdown_called = true; };
    autopilot_ = std::make_unique<Autopilot>(config, deps);

    autopilot_->on_disband();

    EXPECT_EQ(autopilot_->state(), types::SwarmState::Disbanding);
    EXPECT_TRUE(shutdown_called);
}

TEST_F(AutopilotStateMachineTest, DisbandDoesNotWaitForLostNeighbor) {
    const auto neighbor = registry_->join("agent-lost", "lost-neighbor", 8ULL * 1024 * 1024 * 1024, "127.0.0.1");
    ASSERT_TRUE(registry_->mark_lost(neighbor.node_id));
    bool shutdown_called = false;
    deps.on_shutdown = [&shutdown_called] { shutdown_called = true; };
    autopilot_ = std::make_unique<Autopilot>(config, deps);

    autopilot_->on_disband();

    EXPECT_TRUE(shutdown_called);
    EXPECT_EQ(registry_->find(neighbor.node_id)->desired.action, types::AgentCommand::Measure);
}

TEST_F(AutopilotStateMachineTest, OnDisbandTransitionsDeployingToDisbanding) {
    autopilot_->on_start();
    EXPECT_EQ(autopilot_->state(), types::SwarmState::Deploying);

    const auto deployment_id = autopilot_->deployment_id();
    autopilot_->on_disband();

    EXPECT_EQ(autopilot_->state(), types::SwarmState::Disbanding);
    EXPECT_EQ(autopilot_->deployment_id(), deployment_id);
}

}  // namespace
}  // namespace swarm::initiator::autopilot