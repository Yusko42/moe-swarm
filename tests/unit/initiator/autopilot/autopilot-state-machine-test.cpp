#include <gtest/gtest.h>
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
        config.model_path = "/tmp/model.gguf";
        config.engine_executable = "llama-server";
        config.engine_port = 8081;

        // Minimal EventLoop setup
        loop_ = std::make_unique<EventLoop>([](const Event&) {
            // No-op dispatcher for these tests
        });
        
        registry_ = std::make_unique<NodeRegistry>();
        timer_service_ = std::make_unique<TimerService>(*loop_);

        deps.loop = loop_.get();
        deps.registry = registry_.get();
        deps.timers = timer_service_.get();
        deps.dispatcher = nullptr;
        deps.engine = nullptr;
        deps.on_console_message = [this](std::string_view msg) {
            console_messages_ += msg;
        };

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

TEST_F(AutopilotStateMachineTest, OnStartTransitionsToDeployingAndBaseline) {
    EXPECT_EQ(autopilot_->state(), types::SwarmState::Idle);
    EXPECT_EQ(autopilot_->deployment_id(), 0u);

    autopilot_->on_start();

    EXPECT_EQ(autopilot_->state(), types::SwarmState::Deploying);
    EXPECT_EQ(autopilot_->phase(), types::DeployPhase::Baseline);
    EXPECT_EQ(autopilot_->deployment_id(), 1u);
    EXPECT_EQ(registry_->model_state(), types::ModelState::Placing);
    EXPECT_TRUE(console_messages_.find("Starting deployment sequence") != std::string::npos);
}

TEST_F(AutopilotStateMachineTest, OnStartIgnoredIfAlreadyDeploying) {
    autopilot_->on_start();
    EXPECT_EQ(autopilot_->deployment_id(), 1u);

    // Second call should be ignored.
    autopilot_->on_start();
    
    EXPECT_EQ(autopilot_->deployment_id(), 1u); // Did not increment
    EXPECT_TRUE(console_messages_.find("Model is already running") != std::string::npos);
}

TEST_F(AutopilotStateMachineTest, OnTimerWithMatchingDeploymentIdAbortsDeployment) {
    autopilot_->on_start();
    EXPECT_EQ(autopilot_->state(), types::SwarmState::Deploying);
    const auto current_deployment_id = autopilot_->deployment_id();

    // Simulate timer firing for the current deployment.
    // timer_id is ignored by the autopilot logic; deployment_id is the fencing token.
    autopilot_->on_timer(0, current_deployment_id);

    EXPECT_EQ(autopilot_->state(), types::SwarmState::Idle);
    EXPECT_EQ(autopilot_->deployment_id(), 0u); // Reset after abort
    EXPECT_EQ(registry_->model_state(), types::ModelState::NotStarted);
    EXPECT_TRUE(console_messages_.find("Deployment aborted") != std::string::npos);
}

TEST_F(AutopilotStateMachineTest, OnTimerWithStaleDeploymentIdIsIgnored) {
    autopilot_->on_start();
    const auto current_deployment_id = autopilot_->deployment_id();

    // Simulate a late timer from a previous (hypothetical) deployment.
    autopilot_->on_timer(99, current_deployment_id - 1);

    // State should remain unchanged.
    EXPECT_EQ(autopilot_->state(), types::SwarmState::Deploying);
    EXPECT_EQ(autopilot_->deployment_id(), current_deployment_id);
}

TEST_F(AutopilotStateMachineTest, OnDisbandAbortsOngoingDeployment) {
    autopilot_->on_start();
    EXPECT_EQ(autopilot_->state(), types::SwarmState::Deploying);

    autopilot_->on_disband();

    // Full disband logic is Commit 6, but it must safely abort deployment first.
    EXPECT_EQ(autopilot_->state(), types::SwarmState::Idle);
    EXPECT_EQ(autopilot_->deployment_id(), 0u);
}

}  // namespace
}  // namespace swarm::initiator::autopilot