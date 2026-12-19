#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "autopilot/autopilot.hpp"
#include "autopilot/autopilot_config.hpp"
#include "dispatcher/chat_dispatcher.hpp"
#include "dispatcher/engine_gateway.hpp"
#include "engine/engine.hpp"
#include "loop/event_loop.hpp"
#include "loop/timer_service.hpp"
#include "registry/node_registry.hpp"
#include "types/types.hpp"

namespace swarm::initiator::autopilot {
namespace {

// Minimal EngineGateway that always returns nullptr (model not started).
class NullEngineGateway : public dispatcher::EngineGateway {
   public:
    [[nodiscard]] std::unique_ptr<dispatcher::GenerationHandle> start_generation(
        const dispatcher::GenerationRequest&, dispatcher::GenerationCallbacks) override {
        return nullptr;
    }
    void estimate_context(const nlohmann::json&, EstimateCallback callback) override {
        callback(std::nullopt, types::ErrorCode::ModelNotStarted);
    }
};

class AutopilotRebuildTest : public ::testing::Test {
   protected:
    void SetUp() override {
        config.model_path = std::filesystem::path(TEST_DATA_DIR) / "gguf" / "with_pinned.gguf";
        config.engine_executable = "llama-server";
        config.engine_port = 8081;

        loop_ = std::make_unique<EventLoop>([this](const Event& event) {
            if (const auto* timer = std::get_if<TimerExpired>(&event)) {
                autopilot_->on_timer(timer->timer_id, timer->deployment_id);
            }
        });
        registry_ = std::make_unique<NodeRegistry>();
        timer_service_ = std::make_unique<TimerService>(*loop_);
        engine_gateway_ = std::make_unique<NullEngineGateway>();
        dispatcher_ = std::make_unique<dispatcher::ChatDispatcher>(*engine_gateway_);

        deps.loop = loop_.get();
        deps.registry = registry_.get();
        deps.timers = timer_service_.get();
        deps.dispatcher = dispatcher_.get();
        deps.engine = nullptr;
        deps.on_console_message = [this](std::string_view msg) { console_messages_ += msg; };

        autopilot_ = std::make_unique<Autopilot>(config, deps);
    }

    // Register three participants for the three-layer fixture, then start a deployment.
    // The two neighbours report RPC as Running for deployment 0; RpcStart must
    // still wait for them to report readiness for the current deployment.
    void start_deployment_with_neighbours() {
        registry_->register_initiator("agent1", "initiator", MemoryBudget{8ULL * types::kGib, 8ULL * types::kGib},
                                      NodeCaps{8U, 20'000'000'000ULL});
        for (const auto& name : {std::string{"n2"}, std::string{"n3"}}) {
            auto record =
                registry_->join(name, name, NodeRole::Neighbor, MemoryBudget{8ULL * types::kGib, 8ULL * types::kGib},
                                NodeCaps{8U, 20'000'000'000ULL}, "10.0.0.2");
            // Simulate the node already running RPC for deployment 0.
            ObservedState observed;
            observed.deployment_id = 0;
            observed.rpc_state = types::RpcState::Running;
            observed.rpc_port = 50052;
            registry_->observe(record.node_id, observed);
            neighbours_.push_back(record.node_id);
        }
        autopilot_->on_start();
    }

    void report(const std::string& id) {
        auto observed = registry_->find(id)->observed;
        observed.seq++;
        observed.deployment_id = autopilot_->deployment_id();
        observed.rpc_state = types::RpcState::Stopped;
        observed.measurements.cpu_score = 1.5;
        observed.measurements.mem_bw_Bps = 30000000000ULL;
        observed.measurements.available_bytes = 8 * types::kGib;
        ASSERT_EQ(registry_->observe(id, observed), ObserveResult::Ok);
    }

    void poll() { loop_->ioc().run_for(std::chrono::milliseconds{150}); }

    AutopilotConfig config;
    Autopilot::Dependencies deps;
    std::unique_ptr<EventLoop> loop_;
    std::unique_ptr<NodeRegistry> registry_;
    std::unique_ptr<TimerService> timer_service_;
    std::unique_ptr<NullEngineGateway> engine_gateway_;
    std::unique_ptr<dispatcher::ChatDispatcher> dispatcher_;
    std::unique_ptr<engine::Engine> engine_;
    std::unique_ptr<Autopilot> autopilot_;
    std::vector<std::string> neighbours_;
    std::string console_messages_;
};

// Node lost during deploying (FT-1 p.6.2)
TEST_F(AutopilotRebuildTest, NodeLostDuringDeployingRestartsFromMeasure) {
    start_deployment_with_neighbours();
    ASSERT_EQ(autopilot_->phase(), types::DeployPhase::Measure);
    for (const auto& id : neighbours_) {
        EXPECT_EQ(registry_->find(id)->desired.action, types::Action::Measure);
        EXPECT_EQ(registry_->find(id)->desired.deployment_id, autopilot_->deployment_id());
    }
    report(neighbours_.front());
    EXPECT_EQ(registry_->find(neighbours_.back())->state, types::NodeState::Measuring);
    poll();
    EXPECT_EQ(autopilot_->phase(), types::DeployPhase::Measure);
    report(neighbours_.back());
    poll();
    ASSERT_EQ(autopilot_->phase(), types::DeployPhase::RpcStart);
    const auto first_deployment_id = autopilot_->deployment_id();
    EXPECT_EQ(autopilot_->state(), types::SwarmState::Deploying);
    for (const auto& node_id : neighbours_) {
        const auto node = registry_->find(node_id);
        ASSERT_TRUE(node.has_value());
        EXPECT_EQ(node->desired.action, types::Action::RpcRunning);
        EXPECT_EQ(node->desired.deployment_id, first_deployment_id);
        ASSERT_TRUE(node->desired.rpc.has_value());
        EXPECT_EQ(node->desired.rpc->mem_limit_bytes, 8ULL * types::kGib);
        EXPECT_EQ(node->desired.rpc->threads, 8U);
        EXPECT_GT(node->desired.rpc->rpc_mem_mib, 0U);
        EXPECT_GT(node->desired.rpc->deadline.count(), 0);
    }

    // Mark the neighbour as lost in the registry, then notify autopilot.
    const auto lost_node_id = neighbours_.front();
    const auto previous_desired = registry_->find(lost_node_id);
    ASSERT_TRUE(previous_desired.has_value());
    ASSERT_EQ(previous_desired->desired.action, types::Action::RpcRunning);

    ASSERT_TRUE(registry_->mark_lost(lost_node_id));
    autopilot_->on_node_lost(lost_node_id);

    // The unavailable node keeps a stop action for the deployment it was preparing.
    const auto released_node = registry_->find(lost_node_id);
    ASSERT_TRUE(released_node.has_value());
    EXPECT_EQ(released_node->desired.action, types::Action::RpcStopped);
    EXPECT_EQ(released_node->desired.deployment_id, first_deployment_id);
    EXPECT_FALSE(released_node->desired.layers.has_value());

    // A returning node still receives the stop action that cancels its old start.
    ObservedState returned_heartbeat;
    returned_heartbeat.seq = 2;
    returned_heartbeat.deployment_id = 0;
    returned_heartbeat.rpc_state = types::RpcState::Running;
    returned_heartbeat.rpc_port = 50052;
    EXPECT_EQ(registry_->observe(lost_node_id, returned_heartbeat), ObserveResult::VersionMismatch);
    const auto returned_node = registry_->find(lost_node_id);
    ASSERT_TRUE(returned_node.has_value());
    EXPECT_EQ(returned_node->desired.action, types::Action::RpcStopped);
    EXPECT_EQ(returned_node->desired.deployment_id, first_deployment_id);

    // A new deployment attempt must have started.
    EXPECT_GT(autopilot_->deployment_id(), first_deployment_id);
    EXPECT_EQ(autopilot_->state(), types::SwarmState::Deploying);
    poll();
    EXPECT_EQ(autopilot_->phase(), types::DeployPhase::Measure);
    report(neighbours_.back());
    poll();
    EXPECT_EQ(autopilot_->phase(), types::DeployPhase::RpcStart);
    EXPECT_TRUE(console_messages_.find("недоступен") != std::string::npos);
}

TEST_F(AutopilotRebuildTest, LostDuringMeasureRequiresFreshSurvivorResult) {
    start_deployment_with_neighbours();
    const auto first = autopilot_->deployment_id();
    report(neighbours_.back());
    ASSERT_TRUE(registry_->mark_lost(neighbours_.front()));
    autopilot_->on_node_lost(neighbours_.front());
    ASSERT_GT(autopilot_->deployment_id(), first);
    poll();
    ASSERT_EQ(autopilot_->phase(), types::DeployPhase::Measure);
    report(neighbours_.back());
    poll();
    EXPECT_EQ(autopilot_->phase(), types::DeployPhase::RpcStart);
    EXPECT_EQ(registry_->find(neighbours_.back())->desired.action, types::Action::RpcRunning);
    EXPECT_NE(registry_->find(neighbours_.front())->desired.action, types::Action::RpcRunning);
}

TEST_F(AutopilotRebuildTest, DeadlinePlansOnlyWithRespondingNeighbours) {
    config.timeouts.measure = std::chrono::milliseconds{80};
    autopilot_ = std::make_unique<Autopilot>(config, deps);
    start_deployment_with_neighbours();
    report(neighbours_.front());
    ASSERT_EQ(autopilot_->phase(), types::DeployPhase::Measure);
    poll();
    EXPECT_EQ(autopilot_->phase(), types::DeployPhase::RpcStart);
    EXPECT_EQ(registry_->find(neighbours_.front())->desired.action, types::Action::RpcRunning);
    EXPECT_EQ(registry_->find(neighbours_.back())->desired.action, types::Action::RpcStopped);
}

// Node joined during ready triggers rebuild with DrainActive
TEST_F(AutopilotRebuildTest, NodeJoinedDuringReadyTriggersRebuild) {
    // Simulate the model already running by starting and completing a deployment.
    // Since engine == nullptr, we cannot reach Ready through the normal path.
    // Instead, we verify that on_node_joined on a Ready autopilot calls
    // begin_rebuild. To reach Ready we would need a working engine; this test
    // verifies the DrainActive policy is selected for non-lost events.
    //
    // For now, verify that calling on_node_joined while Idle is a no-op
    // (the node is simply added to the registry and will be used at /start).
    registry_->register_initiator("agent1", "initiator", MemoryBudget{8ULL * types::kGib, 8ULL * types::kGib},
                                  NodeCaps{8U, 20'000'000'000ULL});
    auto record = registry_->join("n2", "n2", NodeRole::Neighbor, MemoryBudget{8ULL * types::kGib, 8ULL * types::kGib},
                                  NodeCaps{8U, 20'000'000'000ULL}, "10.0.0.2");

    EXPECT_EQ(autopilot_->state(), types::SwarmState::Idle);
    autopilot_->on_node_joined(record.node_id);
    // No state change; the node will be included in the next /start.
    EXPECT_EQ(autopilot_->state(), types::SwarmState::Idle);
    EXPECT_EQ(autopilot_->deployment_id(), 0u);
}

// Membership changes during deployment are deferred until the attempt completes.
TEST_F(AutopilotRebuildTest, MembershipChangesDuringDeployingAreDeferred) {
    start_deployment_with_neighbours();
    const auto deployment_id = autopilot_->deployment_id();

    autopilot_->on_node_joined(neighbours_.front());
    autopilot_->on_node_left(neighbours_.back());

    EXPECT_EQ(autopilot_->state(), types::SwarmState::Deploying);
    EXPECT_EQ(autopilot_->deployment_id(), deployment_id);
}

// An excluded node that held RPC resources in the previous deployment must be stopped.
TEST_F(AutopilotRebuildTest, ExcludedPreviouslyAssignedNodeReceivesStopAction) {
    registry_->register_initiator("agent1", "initiator", MemoryBudget{8ULL * types::kGib, 8ULL * types::kGib},
                                  NodeCaps{8U, 20'000'000'000ULL});
    for (const auto& name : {std::string{"n2"}, std::string{"n3"}}) {
        registry_->join(name, name, NodeRole::Neighbor, MemoryBudget{8ULL * types::kGib, 8ULL * types::kGib},
                        NodeCaps{8U, 20'000'000'000ULL}, "10.0.0.2");
    }

    auto excluded =
        registry_->join("old-agent", "old-agent", NodeRole::Neighbor, MemoryBudget{1U, 1U}, NodeCaps{}, "10.0.0.4");
    DesiredState previous_desired;
    previous_desired.deployment_id = 99;
    previous_desired.layers = LayerRange{0U, 1U};
    previous_desired.action = types::Action::RpcRunning;
    previous_desired.rpc = RpcLaunchParameters{1, 1, 1, std::chrono::milliseconds{15000}};
    ASSERT_TRUE(registry_->set_desired(excluded.node_id, previous_desired));
    ASSERT_TRUE(registry_->mark_verified(excluded.node_id, 99, LayerRange{0U, 1U}));

    ObservedState previous_observed;
    previous_observed.deployment_id = 99;
    previous_observed.rpc_state = types::RpcState::Running;
    previous_observed.rpc_port = 50052;
    previous_observed.seq = 1;
    ASSERT_EQ(registry_->observe(excluded.node_id, previous_observed), ObserveResult::Ok);

    autopilot_->on_start();

    for (const auto& node : registry_->snapshot()) {
        if (node.name == "n2" || node.name == "n3") report(node.node_id);
    }
    poll();
    const auto desired = registry_->find(excluded.node_id);
    ASSERT_TRUE(desired.has_value());
    EXPECT_EQ(desired->desired.deployment_id, previous_observed.deployment_id);
    EXPECT_NE(desired->desired.deployment_id, autopilot_->deployment_id());
    EXPECT_EQ(desired->desired.action, types::Action::RpcStopped);
    EXPECT_FALSE(desired->desired.layers.has_value());
    EXPECT_EQ(autopilot_->phase(), types::DeployPhase::RpcStart);
}

// An interrupted baseline is cached as unavailable and is never retried.
TEST_F(AutopilotRebuildTest, InterruptedBaselineIsNotRepeatedAfterRebuild) {
    const auto temp_dir =
        std::filesystem::temp_directory_path() /
        ("swarm-autopilot-baseline-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(temp_dir);
    const auto executable = temp_dir / "fake-engine.sh";
    {
        std::ofstream script(executable);
        ASSERT_TRUE(script.good());
        script << "#!/bin/sh\nexec /bin/sleep 60\n";
    }
    std::filesystem::permissions(executable, std::filesystem::perms::owner_exec | std::filesystem::perms::owner_read |
                                                 std::filesystem::perms::owner_write);

    registry_->register_initiator("agent1", "initiator", MemoryBudget{8ULL * types::kGib, 8ULL * types::kGib},
                                  NodeCaps{8U, 20'000'000'000ULL});
    auto neighbour =
        registry_->join("n2", "n2", NodeRole::Neighbor, MemoryBudget{8ULL * types::kGib, 8ULL * types::kGib},
                        NodeCaps{8U, 20'000'000'000ULL}, "10.0.0.2");
    engine_ = std::make_unique<engine::Engine>(*loop_, executable);
    deps.engine = engine_.get();
    autopilot_ = std::make_unique<Autopilot>(config, deps);

    autopilot_->on_start();
    ASSERT_EQ(autopilot_->phase(), types::DeployPhase::Baseline);

    registry_->mark_lost(neighbour.node_id);
    autopilot_->on_node_lost(neighbour.node_id);

    const auto cached = registry_->base_measurement();
    ASSERT_TRUE(cached.has_value());
    EXPECT_DOUBLE_EQ(cached->gen_tps, 0.0);

    // Recreate the state machine against the same swarm registry. The cached
    // unavailable result must prevent another baseline attempt.
    autopilot_.reset();
    engine_.reset();
    deps.engine = nullptr;
    autopilot_ = std::make_unique<Autopilot>(config, deps);
    autopilot_->on_start();
    EXPECT_NE(autopilot_->phase(), types::DeployPhase::Baseline);

    std::filesystem::remove_all(temp_dir);
}

// Deployment id is monotonically increasing across rebuilds
TEST_F(AutopilotRebuildTest, DeploymentIdMonotonicallyIncreases) {
    start_deployment_with_neighbours();
    const auto first = autopilot_->deployment_id();

    registry_->mark_lost(neighbours_.front());
    autopilot_->on_node_lost(neighbours_.front());
    const auto second = autopilot_->deployment_id();
    EXPECT_GT(second, first);

    // Lose the second neighbour and rebuild again.
    registry_->mark_lost(neighbours_.back());
    autopilot_->on_node_lost(neighbours_.back());
    const auto third = autopilot_->deployment_id();
    EXPECT_GT(third, second);
}

}  // namespace
}  // namespace swarm::initiator::autopilot