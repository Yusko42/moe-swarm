#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>

#include "autopilot/autopilot.hpp"
#include "autopilot/autopilot_config.hpp"
#include "http/registry_backend.hpp"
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
        registry_->register_initiator("agent1", "initiator",
                                      MemoryBudget{8ULL * 1024 * 1024 * 1024, 8ULL * 1024 * 1024 * 1024},
                                      NodeCaps{8, 20000000000ULL});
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
    EXPECT_EQ(autopilot_->state(), types::SwarmState::Idle);

    autopilot_->on_start();

    // RPC readiness is polled asynchronously; the event loop is not running in this test.
    EXPECT_EQ(autopilot_->state(), types::SwarmState::Deploying);
    EXPECT_EQ(autopilot_->phase(), types::DeployPhase::RpcStart);
    EXPECT_EQ(autopilot_->deployment_id(), 1u);
    const auto baseline = registry_->base_measurement();
    ASSERT_TRUE(baseline.has_value());
    EXPECT_EQ(baseline->mode, BaseMeasurementMode::RamOnly);
    EXPECT_DOUBLE_EQ(baseline->gen_tps, 0.0);
}

TEST_F(AutopilotStateMachineTest, OnStartIgnoredIfAlreadyDeploying) {
    autopilot_->on_start();
    EXPECT_EQ(autopilot_->state(), types::SwarmState::Deploying);
    EXPECT_EQ(autopilot_->deployment_id(), 1u);

    autopilot_->on_start();

    EXPECT_EQ(autopilot_->deployment_id(), 1u);
    EXPECT_TRUE(console_messages_.find("Модель уже запущена") != std::string::npos);
}

TEST_F(AutopilotStateMachineTest, RestartDuringRpcStartReplansOnceWithTheReplacement) {
    using namespace std::chrono_literals;
    std::string original_id;
    const auto on_join = [&](const NodeRecord& node, std::string_view replaced_id) {
        if (original_id.empty()) {
            EXPECT_TRUE(replaced_id.empty());
            original_id = node.node_id;
            autopilot_->on_node_joined(node.node_id);
        } else {
            ASSERT_EQ(replaced_id, original_id);
            autopilot_->on_node_lost(replaced_id);
        }
    };
    http::RegistryAgentBackend backend{*registry_, on_join};
    http::JoinRequest request;
    request.node_hw_id = std::string(64, 'b');
    request.agent_instance_id = "00000000-0000-4000-8000-0000000000aa";
    request.hostname = "worker";
    request.listen_iface = "127.0.0.2";
    request.cores = 2;
    request.ram_bytes = 8 * types::kGib;
    request.mem_available_bytes = request.ram_bytes;
    request.mem_bw_Bps = 20'000'000'000ULL;
    const auto measure = [&](const http::JoinReply& worker) {
        http::HeartbeatRequest pulse;
        pulse.swarm_id = worker.swarm_id;
        pulse.node_id = worker.node_id;
        pulse.seq = 1;
        pulse.deployment_id = autopilot_->deployment_id();
        pulse.cpu_score = 1.5;
        pulse.memory_available_bytes = request.mem_available_bytes;
        pulse.mem_bw_Bps = request.mem_bw_Bps;
        ASSERT_TRUE(backend.heartbeat(pulse));
        loop_->ioc().run_for(150ms);
        ASSERT_EQ(autopilot_->phase(), types::DeployPhase::RpcStart);
        EXPECT_EQ(backend.join(request).desired.action, types::Action::RpcRunning);
    };

    const auto original = backend.join(request);
    autopilot_->on_start();
    measure(original);
    const auto first = autopilot_->deployment_id();

    request.agent_instance_id = "00000000-0000-4000-8000-0000000000bb";
    const auto replacement = backend.join(request);
    ASSERT_NE(replacement.node_id, original.node_id);
    ASSERT_EQ(autopilot_->phase(), types::DeployPhase::Measure);
    ASSERT_EQ(replacement.desired.deployment_id, first + 1);
    EXPECT_EQ(backend.join(request).node_id, replacement.node_id);
    measure(replacement);
    EXPECT_EQ(autopilot_->deployment_id(), first + 1);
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

TEST_F(AutopilotStateMachineTest, DisbandPublishesActionAndWaitsForObservedStop) {
    const auto neighbor = registry_->join("agent-neighbor", "neighbor", 8ULL * 1024 * 1024 * 1024, "127.0.0.1");
    bool shutdown_called = false;
    deps.on_shutdown = [&shutdown_called] { shutdown_called = true; };
    autopilot_ = std::make_unique<Autopilot>(config, deps);

    autopilot_->on_disband();

    EXPECT_EQ(autopilot_->state(), types::SwarmState::Disbanding);
    EXPECT_FALSE(shutdown_called);
    const auto updated = registry_->find(neighbor.node_id);
    ASSERT_TRUE(updated.has_value());
    EXPECT_EQ(updated->desired.action, types::Action::Disband);
}

TEST_F(AutopilotStateMachineTest, DisbandCompletesAfterFreshStoppedObservation) {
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
    ASSERT_EQ(desired->desired.action, types::Action::Disband);

    ObservedState observed;
    observed.seq = 1;
    observed.deployment_id = desired->desired.deployment_id;
    observed.rpc_state = types::RpcState::Stopped;
    EXPECT_EQ(registry_->observe(neighbor.node_id, observed), ObserveResult::Ok);
    ASSERT_TRUE(registry_->confirm_disband(neighbor.node_id, observed.deployment_id, observed.seq));

    loop_->run();
    EXPECT_TRUE(shutdown_called);
    EXPECT_EQ(console_messages_.find("недоступен"), std::string::npos);
}

TEST_F(AutopilotStateMachineTest, DisbandWaitsForHttpAcknowledgementAndWarnsOnlyAboutLostNode) {
    using namespace std::chrono_literals;
    http::RegistryAgentBackend backend{*registry_};
    http::JoinRequest request;
    request.node_hw_id = std::string(64, 'a');
    request.hostname = "online";
    const auto join = backend.join(request);
    const auto lost = registry_->join("other", "offline", types::kGib, "127.0.0.2");
    bool shutdown_called = false;
    deps.on_shutdown = [&] {
        shutdown_called = true;
        loop_->stop();
    };
    autopilot_ = std::make_unique<Autopilot>(config, deps);
    autopilot_->on_disband();
    ASSERT_TRUE(registry_->mark_lost(lost.node_id));
    http::HeartbeatRequest pulse;
    pulse.swarm_id = join.swarm_id;
    pulse.node_id = join.node_id;
    pulse.seq = 1;
    pulse.rpc_state = RpcState::Stopped;
    pulse.deployment_id = autopilot_->deployment_id();
    ASSERT_TRUE(backend.heartbeat(pulse));
    ASSERT_TRUE(backend.heartbeat(pulse));  // replay, not a response to Disband
    loop_->ioc().run_for(150ms);
    EXPECT_FALSE(shutdown_called);

    ++pulse.seq;
    const auto ack = backend.heartbeat(pulse);
    ASSERT_TRUE(ack);
    EXPECT_EQ(ack->node_state, "left");
    loop_->ioc().run_for(500ms);
    EXPECT_TRUE(shutdown_called);
    EXPECT_NE(console_messages_.find("Узел offline недоступен"), std::string::npos);
    EXPECT_EQ(console_messages_.find("Узел online"), std::string::npos);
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
    EXPECT_EQ(registry_->find(neighbor.node_id)->desired.action, types::Action::Measure);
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
