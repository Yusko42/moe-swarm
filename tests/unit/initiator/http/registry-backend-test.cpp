#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include "http/registry_backend.hpp"
#include "registry/node_registry.hpp"
#include "types/types.hpp"

namespace swarm::initiator::http {
namespace {

[[nodiscard]] JoinRequest make_join_request() {
    JoinRequest request;
    request.node_hw_id = std::string(64, 'b');
    request.hostname = "neighbor-1";
    request.engine = EngineInfo{.commit = "abc", .binary_sha256 = "def", .ggml_rpc_version = 3};
    request.ram_bytes = 8589934592ULL;
    request.mem_available_bytes = 12884901888ULL;
    request.cores = 8;
    request.flags = {"avx2"};
    request.mem_bw_Bps = 21000000000ULL;
    request.listen_iface = "192.168.1.51";
    request.rpc_port = 50052;
    return request;
}

[[nodiscard]] HeartbeatRequest make_heartbeat(const JoinReply& join, std::uint64_t seq) {
    HeartbeatRequest request;
    request.swarm_id = join.swarm_id;
    request.node_id = join.node_id;
    request.seq = seq;
    request.ts_mono_ns = 123456789ULL;
    request.rpc_state = RpcState::Running;
    request.deployment_id = 7;
    request.rpc_port = 50052;
    request.rtt_us = 420;
    request.bandwidth_bps = 112000000ULL;
    request.cpu_score = 1.0;
    request.memory_used_bytes = 5010112512ULL;
    request.memory_limit_bytes = 8589934592ULL;
    request.memory_peak_bytes = 5203034112ULL;
    return request;
}

TEST(RegistryAgentBackend, JoinUsesExistingNodeRegistry) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};

    const auto request = make_join_request();
    const auto reply = backend.join(request);
    EXPECT_EQ(reply.swarm_id, std::string{kStubSwarmId});
    EXPECT_EQ(reply.token, std::string{kStubToken});
    EXPECT_FALSE(reply.node_id.empty());
    EXPECT_EQ(reply.heartbeat_ms, kDefaultHeartbeatMs);
    EXPECT_EQ(reply.loss_timeout_ms, kDefaultLossTimeoutMs);
    EXPECT_EQ(reply.desired.action, types::Action::Measure);
    EXPECT_EQ(reply.desired.deployment_id, 0);

    const auto nodes = registry.snapshot();
    ASSERT_EQ(nodes.size(), 1U);
    const auto& node = nodes.front();
    EXPECT_EQ(node.name, "neighbor-1");
    EXPECT_EQ(node.role, NodeRole::Neighbor);
    EXPECT_EQ(node.memory_limit_bytes, request.ram_bytes);
    EXPECT_EQ(node.memory_available_bytes, request.mem_available_bytes);
    EXPECT_EQ(node.caps.cores, 8U);
    EXPECT_EQ(node.caps.memory_bandwidth_bps, request.mem_bw_Bps);
    EXPECT_EQ(node.rpc_host, "192.168.1.51");

    const auto duplicate = backend.join(request);
    EXPECT_EQ(duplicate.node_id, reply.node_id);
    EXPECT_EQ(registry.snapshot().size(), 1U);
}

TEST(RegistryAgentBackend, RestartAfterLossRefreshesResourcesAndRejectsRetiredSession) {
    NodeRegistry registry;
    int joined = 0;
    RegistryAgentBackend backend{registry, [&](const NodeRecord&, std::string_view) { ++joined; }};
    auto request = make_join_request();
    request.agent_instance_id = "00000000-0000-4000-8000-0000000000aa";
    request.ram_bytes = types::kGib;
    const auto old = backend.join(request);
    ASSERT_TRUE(backend.heartbeat(make_heartbeat(old, 50)));
    const auto previous = registry.snapshot().front().node_id;
    ASSERT_TRUE(registry.mark_verified(previous, 7, {1, 3}));
    ASSERT_TRUE(registry.mark_lost(previous));

    auto restart = request;
    restart.agent_instance_id = "00000000-0000-4000-8000-0000000000bb";
    restart.ram_bytes = 2 * types::kGib;
    restart.mem_available_bytes = types::kGib;
    restart.cores = 2;
    restart.listen_iface = "192.168.1.52";
    const auto current = backend.join(restart);
    EXPECT_NE(current.node_id, old.node_id);
    ASSERT_TRUE(backend.heartbeat(make_heartbeat(current, 1)));
    EXPECT_EQ(backend.join(restart).node_id, current.node_id);
    EXPECT_FALSE(backend.heartbeat(make_heartbeat(old, 100)));
    EXPECT_FALSE(backend.leave({old.swarm_id, old.node_id}));
    EXPECT_THROW(static_cast<void>(backend.join(request)), ExpiredAgentInstance);
    const auto nodes = registry.snapshot();
    ASSERT_EQ(nodes.size(), 1U);
    const auto& node = nodes.front();
    EXPECT_EQ(node.state, NodeState::Idle);
    EXPECT_EQ(node.memory_limit_bytes, 2 * types::kGib);
    EXPECT_EQ(node.memory_available_bytes, types::kGib);
    EXPECT_EQ(node.caps.cores, 2U);
    EXPECT_EQ(node.rpc_host, restart.listen_iface);
    EXPECT_EQ(node.observed.seq, 1U);
    EXPECT_FALSE(node.verified_layers);
    EXPECT_EQ(joined, 2);
}

TEST(RegistryAgentBackend, LateLegacyJoinCannotReplaceLiveUuidSession) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};
    const auto legacy = make_join_request();
    const auto first = backend.join(legacy);
    auto current = legacy;
    current.agent_instance_id = "00000000-0000-4000-8000-0000000000bb";
    const auto active = backend.join(current);
    ASSERT_NE(active.node_id, first.node_id);
    ASSERT_TRUE(backend.heartbeat(make_heartbeat(active, 1)));

    EXPECT_THROW(static_cast<void>(backend.join(legacy)), ExpiredAgentInstance);
    EXPECT_TRUE(backend.heartbeat(make_heartbeat(active, 2)));
    EXPECT_EQ(backend.join(current).node_id, active.node_id);
    EXPECT_FALSE(backend.heartbeat(make_heartbeat(first, 3)));

    ASSERT_TRUE(registry.mark_lost(registry.snapshot().front().node_id));
    const auto downgraded = backend.join(legacy);
    EXPECT_NE(downgraded.node_id, active.node_id);
    EXPECT_TRUE(backend.heartbeat(make_heartbeat(downgraded, 1)));
}

TEST(RegistryAgentBackend, RestartBeforeLossRotatesIdentityButRetryKeepsLeave) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};
    auto request = make_join_request();
    request.agent_instance_id = "00000000-0000-4000-8000-0000000000aa";
    const auto old = backend.join(request);
    ASSERT_TRUE(backend.leave({old.swarm_id, old.node_id}));
    EXPECT_EQ(backend.join(request).node_id, old.node_id);
    const auto pulse = backend.heartbeat(make_heartbeat(old, 12));
    ASSERT_TRUE(pulse);
    EXPECT_EQ(pulse->desired.action, types::Action::LeaveAllowed);
    request.agent_instance_id = "00000000-0000-4000-8000-0000000000bb";
    const auto current = backend.join(request);
    EXPECT_NE(current.node_id, old.node_id);
    const auto next = backend.heartbeat(make_heartbeat(current, 1));
    ASSERT_TRUE(next);
    EXPECT_EQ(next->desired.action, types::Action::Measure);
}

TEST(RegistryAgentBackend, LegacyAgentGetsFreshIdentityAfterLoss) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};
    auto request = make_join_request();
    const auto old = backend.join(request);
    ASSERT_TRUE(backend.heartbeat(make_heartbeat(old, 12)));
    ASSERT_TRUE(registry.mark_lost(registry.snapshot().front().node_id));
    request.ram_bytes = 2 * types::kGib;
    const auto current = backend.join(request);
    EXPECT_NE(current.node_id, old.node_id);
    ASSERT_TRUE(backend.heartbeat(make_heartbeat(current, 1)));
    EXPECT_FALSE(backend.heartbeat(make_heartbeat(old, 13)));
    EXPECT_EQ(registry.snapshot().front().memory_limit_bytes, 2 * types::kGib);
}

TEST(RegistryAgentBackend, MeasuringSurvivesHeartbeatsUntilCompleteOrFailed) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};
    const auto join = backend.join(make_join_request());
    const auto id = registry.snapshot().front().node_id;
    DesiredState desired;
    desired.action = types::Action::Measure;
    desired.deployment_id = 7;
    ASSERT_TRUE(registry.set_desired(id, desired));
    auto pulse = make_heartbeat(join, 1);
    pulse.rpc_state = RpcState::Stopped;
    pulse.memory_available_bytes = 1234;
    for (int i = 0; i < 2; ++i) {
        const auto reply = backend.heartbeat(pulse);
        ASSERT_TRUE(reply);
        EXPECT_EQ(reply->node_state, "measuring");
        EXPECT_EQ(registry.find(id)->state, NodeState::Measuring);
        ++pulse.seq;
    }
    pulse.mem_bw_Bps = 31000000000ULL;
    ASSERT_TRUE(backend.heartbeat(pulse));
    EXPECT_EQ(registry.find(id)->state, NodeState::Idle);
    ++pulse.seq;
    pulse.mem_bw_Bps.reset();
    ASSERT_TRUE(backend.heartbeat(pulse));
    EXPECT_EQ(registry.find(id)->observed.measurements.mem_bw_Bps, 31000000000ULL);
    desired.deployment_id = 8;
    ASSERT_TRUE(registry.set_desired(id, desired));
    ++pulse.seq;
    pulse.deployment_id = 8;
    pulse.last_error_present = true;
    pulse.last_error = "protocol_error";
    ASSERT_TRUE(backend.heartbeat(pulse));
    EXPECT_EQ(registry.find(id)->state, NodeState::Idle);
    EXPECT_EQ(registry.find(id)->observed.measurements.mem_bw_Bps, 0U);
}

TEST(RegistryAgentBackend, SamplesAreSparseValidatedAndFencedByDeployment) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};
    const auto join = backend.join(make_join_request());
    auto pulse = make_heartbeat(join, 1);
    pulse.memory_available_bytes = 123456;
    ASSERT_TRUE(backend.heartbeat(pulse));
    pulse.seq++;
    pulse.cpu_score.reset();
    pulse.memory_available_bytes.reset();
    pulse.bandwidth_bps = 0;
    ASSERT_TRUE(backend.heartbeat(pulse));
    auto sample = registry.snapshot().front().observed.measurements;
    EXPECT_EQ(sample.available_bytes, 123456U);
    EXPECT_EQ(sample.bandwidth_bps, 112000000U);
    EXPECT_DOUBLE_EQ(sample.cpu_score, 1.0);
    pulse.seq++;
    pulse.cpu_score = std::numeric_limits<double>::quiet_NaN();
    EXPECT_FALSE(backend.heartbeat(pulse));
    EXPECT_EQ(registry.snapshot().front().observed.seq, 2U);
    pulse.cpu_score.reset();
    pulse.deployment_id = 8;
    ASSERT_TRUE(backend.heartbeat(pulse));
    ASSERT_TRUE(backend.heartbeat(make_heartbeat(join, 4)));
    sample = registry.snapshot().front().observed.measurements;
    EXPECT_EQ(sample.available_bytes, 0U);
    EXPECT_EQ(sample.bandwidth_bps, 0U);
    EXPECT_EQ(sample.cpu_score, 0);
}

TEST(RegistryAgentBackend, HeartbeatObservesAndDropsStaleSequence) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};
    const auto join = backend.join(make_join_request());

    const auto result = backend.heartbeat(make_heartbeat(join, 1));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->node_state, "idle");
    EXPECT_EQ(result->desired.action, types::Action::Measure);
    EXPECT_EQ(result->next_heartbeat_ms, kDefaultHeartbeatMs);
    EXPECT_GT(result->server_ts_mono_ns, 0U);

    auto nodes = registry.snapshot();
    ASSERT_EQ(nodes.size(), 1U);
    EXPECT_EQ(nodes.front().observed.seq, 1U);
    EXPECT_EQ(nodes.front().observed.rpc_state, RpcState::Running);
    EXPECT_EQ(nodes.front().observed.deployment_id, 7U);
    EXPECT_EQ(nodes.front().observed.rpc_port, 50052U);
    EXPECT_EQ(nodes.front().observed.measurements.rtt_us, 420U);
    EXPECT_EQ(nodes.front().observed.measurements.bandwidth_bps, 112000000ULL);
    EXPECT_DOUBLE_EQ(nodes.front().observed.measurements.cpu_score, 1.0);
    EXPECT_EQ(nodes.front().observed.memory_current_bytes, 5010112512ULL);
    EXPECT_EQ(nodes.front().observed.memory_limit_bytes, 8589934592ULL);
    EXPECT_EQ(nodes.front().observed.memory_peak_bytes, 5203034112ULL);
    EXPECT_EQ(nodes.front().observed.memory_deployment_id, 7U);

    auto stale = make_heartbeat(join, 1);
    stale.rpc_state = RpcState::Failed;
    stale.memory_peak_bytes = 1U;
    const auto stale_result = backend.heartbeat(stale);
    ASSERT_TRUE(stale_result.has_value());
    nodes = registry.snapshot();
    EXPECT_EQ(nodes.front().observed.seq, 1U);
    EXPECT_EQ(nodes.front().observed.rpc_state, RpcState::Running);
    EXPECT_EQ(nodes.front().observed.memory_peak_bytes, 5203034112ULL);

    auto unknown = make_heartbeat(join, 2);
    unknown.node_id = "00000000-0000-4000-8000-000000000999";
    EXPECT_FALSE(backend.heartbeat(unknown).has_value());

    auto wrong_swarm = make_heartbeat(join, 2);
    wrong_swarm.swarm_id = "00000000-0000-4000-8000-000000000999";
    EXPECT_FALSE(backend.heartbeat(wrong_swarm).has_value());
}

TEST(RegistryAgentBackend, PublishesRpcLaunchParametersFromDesiredState) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};
    const auto join = backend.join(make_join_request());
    const auto internal_node_id = registry.snapshot().front().node_id;

    DesiredState desired;
    desired.deployment_id = 7;
    desired.action = types::Action::RpcRunning;
    desired.rpc = RpcLaunchParameters{
        .mem_limit_bytes = 8589934592ULL,
        .rpc_mem_mib = 4659,
        .threads = 8,
        .deadline = std::chrono::milliseconds{180000},
    };
    ASSERT_TRUE(registry.set_desired(internal_node_id, desired));

    const auto reply = backend.heartbeat(make_heartbeat(join, 1));
    ASSERT_TRUE(reply.has_value());
    EXPECT_EQ(reply->desired.action, types::Action::RpcRunning);
    EXPECT_EQ(reply->desired.deployment_id, 7U);
    ASSERT_TRUE(reply->desired.rpc.has_value());
    EXPECT_EQ(*reply->desired.rpc, *desired.rpc);
}

TEST(RegistryAgentBackend, StoresDeploymentTelemetryAndRejectsOlderDeployment) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};
    const auto join = backend.join(make_join_request());

    auto initial = make_heartbeat(join, 1);
    initial.progress_pct = 75;
    initial.rpc_memory_current_bytes = 4831838208ULL;
    initial.last_error_present = true;
    initial.last_error = "loading_failed";

    ASSERT_TRUE(backend.heartbeat(initial).has_value());

    auto nodes = registry.snapshot();
    ASSERT_EQ(nodes.size(), 1U);
    const auto internal_node_id = nodes.front().node_id;

    EXPECT_EQ(nodes.front().observed.progress_pct, 75);
    EXPECT_EQ(nodes.front().observed.rpc_memory_current_bytes, 4831838208ULL);
    EXPECT_EQ(nodes.front().observed.last_error, "loading_failed");

    DesiredState next_deployment;
    next_deployment.deployment_id = 8;
    ASSERT_TRUE(registry.set_desired(internal_node_id, next_deployment));

    auto stale = make_heartbeat(join, 2);
    stale.progress_pct = 10;
    stale.rpc_memory_current_bytes = 100ULL;
    stale.last_error_present = true;
    stale.last_error = "stale_error";

    ASSERT_TRUE(backend.heartbeat(stale).has_value());

    nodes = registry.snapshot();
    ASSERT_EQ(nodes.size(), 1U);
    EXPECT_EQ(nodes.front().observed.deployment_id, 7U);
    EXPECT_EQ(nodes.front().observed.progress_pct, 75);
    EXPECT_EQ(nodes.front().observed.rpc_memory_current_bytes, 4831838208ULL);
    EXPECT_EQ(nodes.front().observed.last_error, "loading_failed");

    auto current = make_heartbeat(join, 3);
    current.deployment_id = 8;
    current.progress_pct = 0;
    current.rpc_memory_current_bytes = 200ULL;
    current.last_error_present = true;
    current.last_error.reset();
    current.memory_used_bytes.reset();
    current.memory_limit_bytes.reset();
    current.memory_peak_bytes.reset();

    ASSERT_TRUE(backend.heartbeat(current).has_value());

    nodes = registry.snapshot();
    ASSERT_EQ(nodes.size(), 1U);
    EXPECT_EQ(nodes.front().observed.deployment_id, 8U);
    EXPECT_EQ(nodes.front().observed.progress_pct, 0);
    EXPECT_EQ(nodes.front().observed.rpc_memory_current_bytes, 200ULL);
    EXPECT_FALSE(nodes.front().observed.last_error.has_value());
    EXPECT_FALSE(nodes.front().observed.memory_current_bytes.has_value());
    EXPECT_FALSE(nodes.front().observed.memory_limit_bytes.has_value());
    EXPECT_FALSE(nodes.front().observed.memory_peak_bytes.has_value());
    EXPECT_EQ(nodes.front().observed.memory_deployment_id, 8U);
}

TEST(RegistryStateProvider, BuildsSnapshotFromRegistryAndAddress) {
    NodeRegistry registry;
    RegistryAgentBackend agent{registry};
    const auto join = agent.join(make_join_request());
    EXPECT_FALSE(join.node_id.empty());
    registry.set_model_state(ModelState::Ready);
    const auto nodes = registry.snapshot();
    ASSERT_EQ(nodes.size(), 1U);
    const auto& internal_node_id = nodes.front().node_id;
    ASSERT_TRUE(registry.mark_verified(internal_node_id, 1, LayerRange{.first = 0, .end = 2}));

    RegistryStateProvider provider{registry, [] { return std::string{"192.168.1.10:1042"}; }, nullptr, 2};
    const auto snapshot = provider.snapshot();
    EXPECT_EQ(snapshot.state, "ready");
    EXPECT_EQ(snapshot.model_state, "ready");
    EXPECT_FALSE(snapshot.rebuild_pending);
    EXPECT_EQ(snapshot.address, "192.168.1.10:1042");
    ASSERT_EQ(snapshot.nodes.size(), 1U);
    const auto& node = snapshot.nodes.front();
    EXPECT_EQ(node.name, "neighbor-1");
    EXPECT_EQ(node.role, "neighbor");
    EXPECT_DOUBLE_EQ(node.memory_gb, 8.0);
    EXPECT_EQ(node.layers, std::vector<std::uint16_t>({0, 1}));
    EXPECT_TRUE(node.rtt_ms.has_value() == false);
    ASSERT_TRUE(node.work_share_pct.has_value());
    EXPECT_DOUBLE_EQ(*node.work_share_pct, 100.0);
    RegistryStateProvider unknown{registry};
    EXPECT_FALSE(unknown.snapshot().nodes.front().work_share_pct.has_value());

    registry.set_model_state(ModelState::RebuildPending);
    const auto rebuilding = provider.snapshot();
    EXPECT_EQ(rebuilding.model_state, "rebuild_pending");
    EXPECT_TRUE(rebuilding.rebuild_pending);
}

TEST(RegistryStateProvider, IncludesAutopilotDeploymentState) {
    NodeRegistry registry;
    registry.set_model_state(ModelState::Placing);

    DeploymentSnapshot deployment{
        .state = "deploying",
        .phase = "loading_weights",
        .actual_tok_s = 12.5,
    };
    RegistryStateProvider provider{registry, {}, nullptr, 0, [&deployment] { return deployment; }};

    auto snapshot = provider.snapshot();
    EXPECT_EQ(snapshot.state, "deploying");
    ASSERT_TRUE(snapshot.deploy_phase.has_value());
    EXPECT_EQ(*snapshot.deploy_phase, "loading_weights");
    EXPECT_DOUBLE_EQ(snapshot.speeds.actual_tok_s, 12.5);

    deployment.state = "ready";
    deployment.phase.reset();
    deployment.actual_tok_s = 24.0;
    snapshot = provider.snapshot();
    EXPECT_EQ(snapshot.state, "ready");
    EXPECT_FALSE(snapshot.deploy_phase.has_value());
    EXPECT_DOUBLE_EQ(snapshot.speeds.actual_tok_s, 24.0);
}

TEST(RegistryAgentBackend, NotifiesOncePerMembershipAndFiltersDepartedNodesById) {
    using namespace std::chrono_literals;
    auto now = std::chrono::steady_clock::now();
    NodeRegistry registry{[&now] { return now; }};
    int joined = 0;
    std::string leaving_node;
    RegistryAgentBackend backend{registry, [&](const NodeRecord&, std::string_view) { ++joined; },
                                 [&](const NodeRecord& node) { leaving_node = node.node_id; }};
    RegistryStateProvider state{registry};
    auto request = make_join_request();
    const auto first = backend.join(request);
    EXPECT_EQ(backend.join(request).node_id, first.node_id);
    EXPECT_EQ(joined, 1);
    auto same_name = request;
    same_name.node_hw_id = std::string(64, 'c');
    EXPECT_NE(backend.join(same_name).node_id, first.node_id);
    EXPECT_EQ(joined, 2);

    const LeaveRequest leave{.swarm_id = first.swarm_id, .node_id = first.node_id};
    ASSERT_TRUE(backend.leave(leave));
    EXPECT_TRUE(leaving_node.empty());
    EXPECT_EQ(state.snapshot().nodes.size(), 2U);
    ASSERT_TRUE(backend.heartbeat(make_heartbeat(first, 1)));
    ASSERT_FALSE(leaving_node.empty());
    EXPECT_EQ(state.snapshot().nodes.size(), 2U);
    now += 1s;
    ASSERT_TRUE(backend.leave(leave));
    ASSERT_TRUE(backend.heartbeat(make_heartbeat(first, 2)));
    EXPECT_FALSE(backend.complete_leave(leaving_node, now + 2s));
    EXPECT_EQ(state.snapshot().nodes.size(), 2U);
    EXPECT_EQ(backend.complete_leave(leaving_node, now + 3s), request.hostname);
    EXPECT_FALSE(backend.complete_leave(leaving_node, now + 4s));
    EXPECT_EQ(registry.find(leaving_node)->state, NodeState::Left);
    EXPECT_EQ(state.snapshot().nodes.size(), 1U);

    EXPECT_NE(backend.join(request).node_id, first.node_id);
    EXPECT_FALSE(backend.heartbeat(make_heartbeat(first, 3)));
    EXPECT_EQ(joined, 3);
    EXPECT_EQ(state.snapshot().nodes.size(), 2U);
}

TEST(RegistryAgentBackend, DisbandRequiresFreshStoppedRpcForTheRequestedDeployment) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};
    const auto join = backend.join(make_join_request());
    const auto id = registry.snapshot().front().node_id;
    DesiredState desired;
    desired.deployment_id = 7;
    desired.action = types::Action::Disband;
    ASSERT_TRUE(registry.set_desired(id, desired));
    auto pulse = make_heartbeat(join, 1);
    pulse.rpc_state = RpcState::Stopped;
    const auto first = backend.heartbeat(pulse);
    ASSERT_TRUE(first);
    EXPECT_EQ(first->desired.action, types::Action::Disband);
    ASSERT_TRUE(backend.heartbeat(pulse));
    EXPECT_NE(registry.find(id)->state, NodeState::Left);
    pulse.seq = 2;
    pulse.deployment_id = 6;
    ASSERT_TRUE(backend.heartbeat(pulse));
    EXPECT_NE(registry.find(id)->state, NodeState::Left);
    ASSERT_TRUE(backend.heartbeat(make_heartbeat(join, 3)));
    EXPECT_NE(registry.find(id)->state, NodeState::Left);
    pulse.seq = 4;
    pulse.deployment_id = 7;
    ASSERT_TRUE(backend.heartbeat(pulse));
    EXPECT_EQ(registry.find(id)->state, NodeState::Left);
    EXPECT_TRUE(registry.find(id)->disband_confirmed);
}

TEST(RegistryAgentBackend, DisbandDeliveredOnDelayedHeartbeatAcceptsFirstFreshConfirmation) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};
    const auto join = backend.join(make_join_request());
    const auto id = registry.snapshot().front().node_id;
    ASSERT_TRUE(backend.heartbeat(make_heartbeat(join, 10)));
    DesiredState desired;
    desired.deployment_id = 7;
    desired.action = types::Action::Disband;
    ASSERT_TRUE(registry.set_desired(id, desired));

    const auto delayed = backend.heartbeat(make_heartbeat(join, 9));
    ASSERT_TRUE(delayed);
    ASSERT_EQ(delayed->desired.action, types::Action::Disband);
    auto stopped = make_heartbeat(join, 10);
    stopped.rpc_state = RpcState::Stopped;
    ASSERT_TRUE(backend.heartbeat(stopped));
    EXPECT_FALSE(registry.find(id)->disband_confirmed);

    stopped.seq = 11;
    const auto confirmed = backend.heartbeat(stopped);
    ASSERT_TRUE(confirmed);
    EXPECT_EQ(confirmed->node_state, "left");
    EXPECT_TRUE(registry.find(id)->disband_confirmed);
}

TEST(RegistryAgentBackend, LeaveAllowsExitOnNextHeartbeat) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};
    const auto join = backend.join(make_join_request());

    auto initial_heartbeat = make_heartbeat(join, 1);
    const auto before = backend.heartbeat(initial_heartbeat);
    ASSERT_TRUE(before.has_value());
    EXPECT_EQ(before->desired.action, types::Action::Measure);

    const auto stale = backend.heartbeat(initial_heartbeat);
    ASSERT_TRUE(stale.has_value());

    auto next_heartbeat = make_heartbeat(join, 2);
    const auto next = backend.heartbeat(next_heartbeat);
    ASSERT_TRUE(next.has_value());

    const auto leave = backend.leave(LeaveRequest{.swarm_id = join.swarm_id, .node_id = join.node_id});
    ASSERT_TRUE(leave.has_value());
    EXPECT_TRUE(leave->requested);

    const auto after = backend.heartbeat(make_heartbeat(join, 2));
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->desired.action, types::Action::LeaveAllowed);
    const auto internal_node_id = registry.snapshot().front().node_id;
    EXPECT_TRUE(backend.is_leave_allowed(internal_node_id));

    const auto rejoined = backend.join(make_join_request());
    EXPECT_EQ(rejoined.node_id, join.node_id);
    EXPECT_FALSE(backend.is_leave_allowed(internal_node_id));
    const auto after_rejoin = backend.heartbeat(make_heartbeat(rejoined, 3));
    ASSERT_TRUE(after_rejoin.has_value());
    EXPECT_EQ(after_rejoin->desired.action, types::Action::Measure);

    const auto node = registry.snapshot().front();
    auto desired = node.desired;
    desired.action = types::Action::Disband;
    ASSERT_TRUE(registry.set_desired(node.node_id, desired));
    const auto disband = backend.heartbeat(make_heartbeat(rejoined, 4));
    ASSERT_TRUE(disband.has_value());
    EXPECT_EQ(disband->desired.action, types::Action::Disband);

    const auto repeated = backend.leave(LeaveRequest{.swarm_id = join.swarm_id, .node_id = join.node_id});
    EXPECT_TRUE(repeated.has_value());

    EXPECT_FALSE(
        backend.leave(LeaveRequest{.swarm_id = join.swarm_id, .node_id = "00000000-0000-4000-8000-000000000999"})
            .has_value());
}

TEST(RegistryAgentBackend, LeaveAllowedCallbackFiresOnlyOnce) {
    NodeRegistry registry;
    int callback_count = 0;
    RegistryAgentBackend backend{registry, {}, [&callback_count](const NodeRecord&) { ++callback_count; }};
    const auto join = backend.join(make_join_request());

    ASSERT_TRUE(backend.leave(LeaveRequest{.swarm_id = join.swarm_id, .node_id = join.node_id}));
    ASSERT_TRUE(backend.heartbeat(make_heartbeat(join, 1)));
    ASSERT_TRUE(backend.heartbeat(make_heartbeat(join, 2)));

    EXPECT_EQ(callback_count, 1);
}

TEST(RegistryAgentBackend, ClearsPreviousMemoryMetricsForNewDeployment) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};
    const auto join = backend.join(make_join_request());
    ASSERT_TRUE(backend.heartbeat(make_heartbeat(join, 1)));

    auto next_deployment = make_heartbeat(join, 2);
    next_deployment.deployment_id = 8U;
    next_deployment.memory_used_bytes = 5300000000ULL;
    next_deployment.memory_limit_bytes.reset();
    next_deployment.memory_peak_bytes.reset();
    ASSERT_TRUE(backend.heartbeat(next_deployment));

    const auto node = registry.snapshot().front();
    EXPECT_EQ(node.observed.memory_deployment_id, 8U);
    EXPECT_EQ(node.observed.memory_current_bytes, 5300000000ULL);
    EXPECT_FALSE(node.observed.memory_limit_bytes.has_value());
    EXPECT_FALSE(node.observed.memory_peak_bytes.has_value());
}

TEST(RegistryAgentBackend, DoesNotCarryRpcReadinessAcrossDeployments) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};
    const auto join = backend.join(make_join_request());

    ASSERT_TRUE(backend.heartbeat(make_heartbeat(join, 1)));
    const auto node_id = registry.snapshot().front().node_id;
    ASSERT_EQ(registry.find(node_id)->observed.deployment_id, 7U);
    ASSERT_EQ(registry.find(node_id)->observed.rpc_state, RpcState::Running);
    ASSERT_EQ(registry.find(node_id)->observed.rpc_port, 50052U);

    DesiredState next_deployment;
    next_deployment.deployment_id = 8;
    next_deployment.action = types::Action::RpcRunning;
    next_deployment.layers = LayerRange{0, 4};
    next_deployment.rpc = RpcLaunchParameters{8589934592ULL, 4096, 8, std::chrono::milliseconds{15000}};
    ASSERT_TRUE(registry.set_desired(node_id, next_deployment));

    auto starting = make_heartbeat(join, 2);
    starting.deployment_id = 8;
    starting.rpc_state.reset();
    starting.rpc_port.reset();
    starting.memory_used_bytes.reset();
    starting.memory_limit_bytes.reset();
    starting.memory_peak_bytes.reset();
    ASSERT_TRUE(backend.heartbeat(starting));

    auto node = registry.find(node_id);
    ASSERT_TRUE(node.has_value());
    EXPECT_EQ(node->observed.deployment_id, 8U);
    EXPECT_EQ(node->observed.rpc_state, RpcState::Absent);
    EXPECT_EQ(node->observed.rpc_port, 0U);

    auto ready = make_heartbeat(join, 3);
    ready.deployment_id = 8;
    ready.rpc_state = RpcState::Running;
    ready.rpc_port = 50053;
    ASSERT_TRUE(backend.heartbeat(ready));

    node = registry.find(node_id);
    ASSERT_TRUE(node.has_value());
    EXPECT_EQ(node->observed.deployment_id, 8U);
    EXPECT_EQ(node->observed.rpc_state, RpcState::Running);
    EXPECT_EQ(node->observed.rpc_port, 50053U);
}

TEST(RegistryAgentBackend, DoesNotAcceptRpcReadinessWithoutDeploymentId) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};
    const auto join = backend.join(make_join_request());

    ASSERT_TRUE(backend.heartbeat(make_heartbeat(join, 1)));

    const auto node_id = registry.snapshot().front().node_id;

    DesiredState next_deployment;
    next_deployment.deployment_id = 8;
    next_deployment.action = types::Action::RpcRunning;
    next_deployment.layers = LayerRange{0, 4};
    next_deployment.rpc = RpcLaunchParameters{8589934592ULL, 4096, 8, std::chrono::milliseconds{15000}};
    ASSERT_TRUE(registry.set_desired(node_id, next_deployment));

    // The new deployment is observed, but RPC readiness is not confirmed yet.
    auto starting = make_heartbeat(join, 2);
    starting.deployment_id = 8;
    starting.rpc_state.reset();
    starting.rpc_port.reset();
    starting.memory_used_bytes.reset();
    starting.memory_limit_bytes.reset();
    starting.memory_peak_bytes.reset();

    ASSERT_TRUE(backend.heartbeat(starting));

    auto node = registry.find(node_id);
    ASSERT_TRUE(node.has_value());
    EXPECT_EQ(node->observed.deployment_id, 8U);
    EXPECT_EQ(node->observed.rpc_state, RpcState::Absent);
    EXPECT_EQ(node->observed.rpc_port, 0U);

    // An unscoped heartbeat must not confirm RPC readiness for deployment 8.
    auto unscoped = make_heartbeat(join, 3);
    unscoped.deployment_id.reset();
    unscoped.rpc_state = RpcState::Running;
    unscoped.rpc_port = 50053;
    unscoped.memory_used_bytes.reset();
    unscoped.memory_limit_bytes.reset();
    unscoped.memory_peak_bytes.reset();

    ASSERT_TRUE(backend.heartbeat(unscoped));

    node = registry.find(node_id);
    ASSERT_TRUE(node.has_value());
    EXPECT_EQ(node->observed.deployment_id, 8U);
    EXPECT_EQ(node->observed.rpc_state, RpcState::Absent);
    EXPECT_EQ(node->observed.rpc_port, 0U);

    // Readiness is accepted only when explicitly reported for deployment 8.
    auto ready = make_heartbeat(join, 4);
    ready.deployment_id = 8;
    ready.rpc_state = RpcState::Running;
    ready.rpc_port = 50053;
    ready.memory_used_bytes.reset();
    ready.memory_limit_bytes.reset();
    ready.memory_peak_bytes.reset();

    ASSERT_TRUE(backend.heartbeat(ready));

    node = registry.find(node_id);
    ASSERT_TRUE(node.has_value());
    EXPECT_EQ(node->observed.deployment_id, 8U);
    EXPECT_EQ(node->observed.rpc_state, RpcState::Running);
    EXPECT_EQ(node->observed.rpc_port, 50053U);
}

TEST(RegistryAgentBackend, RejectsMemoryMetricsWithoutDeploymentId) {
    NodeRegistry registry;
    RegistryAgentBackend backend{registry};
    const auto join = backend.join(make_join_request());

    auto heartbeat = make_heartbeat(join, 1);
    heartbeat.deployment_id.reset();
    EXPECT_FALSE(backend.heartbeat(heartbeat).has_value());
    EXPECT_FALSE(registry.snapshot().front().observed.memory_peak_bytes.has_value());
}

}  // namespace

}  // namespace swarm::initiator::http
