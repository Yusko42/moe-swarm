#include "autopilot/autopilot.hpp"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <string>
#include <utility>

#include "dispatcher/chat_dispatcher.hpp"
#include "engine/engine.hpp"
#include "loop/event.hpp"
#include "loop/event_loop.hpp"
#include "loop/timer_service.hpp"
#include "model_profile.hpp"
#include "planner/planner.hpp"
#include "registry/node_registry.hpp"
#include "types/types.hpp"

namespace swarm::initiator::autopilot {

namespace {

[[nodiscard]] std::chrono::milliseconds get_phase_timeout(const AutopilotConfig& config, types::DeployPhase phase) {
    switch (phase) {
        case types::DeployPhase::Baseline:
            return config.timeouts.baseline;
        case types::DeployPhase::Measure:
            return config.timeouts.measure;
        case types::DeployPhase::Plan:
            return config.timeouts.plan;
        case types::DeployPhase::RpcStart:
            return config.timeouts.rpc_start;
        case types::DeployPhase::LoadingWeights:
            return config.timeouts.loading_weights;
        case types::DeployPhase::Warmup:
            return config.timeouts.warmup;
        case types::DeployPhase::Verify:
            return config.timeouts.verify;
    }
    return config.timeouts.baseline;
}

// Build NodeSet from registry snapshot for planner.
// NOTE: types::NodeId is UUID (array<uint8_t, 16>), but NodeRegistry uses
// internal string IDs ("n1", "n2"). This is a known contract mismatch
// (see review on commit 1). For now, we leave node_id as default (empty UUID)
// and rely on vector order matching between NodeSet::rpc and Placement::rpc.
// TODO: Unify identifier types across Autopilot, Registry, and Planner.
[[nodiscard]] planner::NodeSet build_node_set(const std::vector<NodeRecord>& records,
                                              const std::string& initiator_node_id) {
    planner::NodeSet nodes;

    for (const auto& record : records) {
        if (record.node_id == initiator_node_id) {
            nodes.initiator_memory_limit_bytes = record.memory_limit_bytes;
            nodes.initiator_mem_bw_Bps = record.caps.memory_bandwidth_bps;
        } else if (record.state == types::NodeState::Assigned || record.state == types::NodeState::Idle) {
            planner::RpcNode rpc_node;
            // node_id left as default (empty UUID) — see note above
            rpc_node.memory_limit_bytes = record.memory_limit_bytes;
            rpc_node.state = record.state;
            rpc_node.bandwidth_Bps = record.observed.measurements.bandwidth_bps;
            rpc_node.rtt_us = record.observed.measurements.rtt_us;
            rpc_node.cpu_cores = record.caps.cores;
            rpc_node.mem_bw_Bps = record.caps.memory_bandwidth_bps;
            nodes.rpc.push_back(rpc_node);
        }
    }

    return nodes;
}

// Build LaunchConfig from Placement for engine.
// Matches Placement::rpc shares with NodeRecord by vector index (order is
// preserved by planner invariant: NodeSet::rpc order == Placement::rpc order).
[[nodiscard]] engine::LaunchConfig build_launch_config(const AutopilotConfig& config,
                                                       const planner::Placement& placement,
                                                       const std::vector<NodeRecord>& records,
                                                       const std::string& initiator_node_id,
                                                       types::DeploymentId deployment_id) {
    engine::LaunchConfig launch_config;
    launch_config.model_path = config.model_path;
    launch_config.port = config.engine_port;
    launch_config.deployment_id = deployment_id;

    // Filter only neighbor nodes (exclude initiator) in the same order as build_node_set
    std::vector<const NodeRecord*> neighbor_records;
    for (const auto& record : records) {
        if (record.node_id != initiator_node_id &&
            (record.state == types::NodeState::Assigned || record.state == types::NodeState::Idle)) {
            neighbor_records.push_back(&record);
        }
    }

    // Build RPC endpoints from placement, matching by index
    for (std::size_t i = 0; i < placement.rpc.size(); ++i) {
        if (i < neighbor_records.size()) {
            const auto& record = *neighbor_records[i];
            std::string endpoint = record.rpc_host + ":" + std::to_string(record.observed.rpc_port);
            launch_config.rpc_endpoints.push_back(endpoint);
        }
    }

    // Convert tensor_split from uint32_t to uint16_t
    launch_config.tensor_split.reserve(placement.tensor_split.size());
    for (const auto& value : placement.tensor_split) {
        launch_config.tensor_split.push_back(static_cast<std::uint16_t>(value));
    }

    launch_config.n_gpu_layers = placement.n_gpu_layers;
    launch_config.main_gpu = placement.main_gpu;

    return launch_config;
}

}  // namespace

struct Autopilot::Impl {
    AutopilotConfig config;
    Dependencies deps;
    types::SwarmState state = types::SwarmState::Idle;
    DeployContext current;
    types::DeploymentId next_deployment_id = 0;

    // Cached model profile (loaded once per swarm lifetime)
    std::optional<swarm::ModelProfile> model_profile;
    std::string initiator_node_id;  // Set during first on_start

    Impl(AutopilotConfig cfg, Dependencies d) : config(std::move(cfg)), deps(std::move(d)) {}
};

Autopilot::Autopilot(AutopilotConfig config, Dependencies deps)
    : impl_(std::make_unique<Impl>(std::move(config), std::move(deps))) {}

Autopilot::~Autopilot() {
    if (impl_->current.timer_id != 0 && impl_->deps.timers != nullptr) {
        impl_->deps.timers->cancel(impl_->current.timer_id);
    }
}

void Autopilot::on_start() {
    if (impl_->state == types::SwarmState::Deploying || impl_->state == types::SwarmState::Ready) {
        if (impl_->deps.on_console_message) {
            impl_->deps.on_console_message("Model is already running\n");
        }
        return;
    }

    impl_->next_deployment_id++;

    impl_->current = DeployContext{.deployment_id = impl_->next_deployment_id,
                                   .phase = types::DeployPhase::Baseline,
                                   .phase_started_at = std::chrono::steady_clock::now(),
                                   .placement = std::nullopt,
                                   .timer_id = 0,
                                   .baseline_done = false};

    impl_->state = types::SwarmState::Deploying;

    if (impl_->deps.registry != nullptr) {
        impl_->deps.registry->set_model_state(types::ModelState::Placing);

        // Find initiator node_id (first node with role == Initiator)
        auto snapshot = impl_->deps.registry->snapshot();
        for (const auto& record : snapshot) {
            if (record.role == NodeRole::Initiator) {
                impl_->initiator_node_id = record.node_id;
                break;
            }
        }
    }

    if (impl_->deps.on_console_message) {
        impl_->deps.on_console_message("Starting deployment sequence (phase: baseline)\n");
    }

    start_phase(types::DeployPhase::Baseline);
}

void Autopilot::on_disband() {
    if (impl_->state == types::SwarmState::Deploying) {
        abort_deployment("Disband requested");
    }
}

void Autopilot::on_node_joined(std::string_view /*node_id*/) {
    // TODO(commit 5): Schedule rebuild if state == Ready.
}

void Autopilot::on_node_left(std::string_view /*node_id*/) {
    // TODO(commit 5): Schedule rebuild if state == Ready.
}

void Autopilot::on_node_lost(std::string_view /*node_id*/) {
    // TODO(commit 5): Abort current deployment or schedule rebuild.
}

void Autopilot::on_timer(std::uint64_t /*timer_id*/, types::DeploymentId deployment_id) {
    if (deployment_id != impl_->current.deployment_id) {
        return;
    }

    if (impl_->state == types::SwarmState::Deploying) {
        abort_deployment("Phase timeout exceeded");
    }
}

types::SwarmState Autopilot::state() const noexcept { return impl_->state; }

types::DeployPhase Autopilot::phase() const noexcept { return impl_->current.phase; }

types::DeploymentId Autopilot::deployment_id() const noexcept { return impl_->current.deployment_id; }

void Autopilot::start_phase(types::DeployPhase phase) {
    impl_->current.phase = phase;
    impl_->current.phase_started_at = std::chrono::steady_clock::now();

    if (impl_->current.timer_id != 0 && impl_->deps.timers != nullptr) {
        impl_->deps.timers->cancel(impl_->current.timer_id);
        impl_->current.timer_id = 0;
    }

    if (impl_->deps.timers != nullptr) {
        const auto timeout = get_phase_timeout(impl_->config, phase);
        Event timer_event = TimerExpired{0, impl_->current.deployment_id};
        impl_->current.timer_id = impl_->deps.timers->schedule(timeout, std::move(timer_event));
    }

    switch (phase) {
        case types::DeployPhase::Baseline:
            if (impl_->deps.on_console_message) {
                impl_->deps.on_console_message("Baseline measurement (stub)\n");
            }
            impl_->current.baseline_done = true;
            advance_phase();
            break;

        case types::DeployPhase::Measure:
            if (impl_->deps.on_console_message) {
                impl_->deps.on_console_message("Node measurements (stub)\n");
            }
            advance_phase();
            break;

        case types::DeployPhase::Plan: {
            if (impl_->deps.on_console_message) {
                impl_->deps.on_console_message("Planning placement...\n");
            }

            if (impl_->deps.registry == nullptr) {
                abort_deployment("Registry not available");
                break;
            }

            if (!impl_->model_profile.has_value()) {
                try {
                    auto header = swarm::read_gguf_header(impl_->config.model_path.string());
                    impl_->model_profile = swarm::build_profile(header);
                } catch (const std::exception& e) {
                    abort_deployment(std::string("Failed to load model profile: ") + e.what());
                    break;
                }
            }

            auto snapshot = impl_->deps.registry->snapshot();
            auto nodes = build_node_set(snapshot, impl_->initiator_node_id);

            planner::Settings settings;
            auto placement_result = planner::plan(*impl_->model_profile, nodes, settings);

            if (!placement_result) {
                auto error_code = placement_result.error().code;
                std::string error_msg = "Planning failed: ";
                if (error_code == types::ErrorCode::InsufficientMemory) {
                    error_msg += "insufficient memory";
                } else {
                    error_msg += "unknown error";
                }
                abort_deployment(error_msg);
                break;
            }

            impl_->current.placement = std::move(placement_result.value());

            if (impl_->deps.on_console_message) {
                impl_->deps.on_console_message("Placement planned successfully\n");
            }

            advance_phase();
            break;
        }

        case types::DeployPhase::RpcStart: {
            if (impl_->deps.on_console_message) {
                impl_->deps.on_console_message("Starting RPC servers...\n");
            }

            if (impl_->deps.engine == nullptr || !impl_->current.placement.has_value()) {
                abort_deployment("Engine or placement not available");
                break;
            }

            auto snapshot = impl_->deps.registry->snapshot();
            auto launch_config = build_launch_config(impl_->config, *impl_->current.placement, snapshot,
                                                     impl_->initiator_node_id, impl_->current.deployment_id);

            auto start_result = impl_->deps.engine->start(launch_config);
            if (!start_result) {
                abort_deployment("Failed to start engine");
                break;
            }

            if (impl_->deps.on_console_message) {
                impl_->deps.on_console_message("Engine started, waiting for ready...\n");
            }

            advance_phase();
            break;
        }

        case types::DeployPhase::LoadingWeights: {
            if (impl_->deps.on_console_message) {
                impl_->deps.on_console_message("Loading weights...\n");
            }

            if (impl_->deps.engine == nullptr || impl_->deps.loop == nullptr) {
                abort_deployment("Engine or loop not available");
                break;
            }

            auto deployment_id = impl_->current.deployment_id;
            auto timeout = get_phase_timeout(impl_->config, types::DeployPhase::LoadingWeights);

            boost::asio::co_spawn(
                impl_->deps.loop->ioc(),
                [this, deployment_id, timeout]() -> boost::asio::awaitable<void> {
                    auto result = co_await impl_->deps.engine->wait_ready(timeout);
                    if (result) {
                        on_engine_ready(deployment_id);
                    } else {
                        on_engine_failed(deployment_id, result.error());
                    }
                },
                boost::asio::detached);
            break;
        }

        case types::DeployPhase::Warmup:
            if (impl_->deps.on_console_message) {
                impl_->deps.on_console_message("Warmup (stub)\n");
            }
            advance_phase();
            break;

        case types::DeployPhase::Verify:
            if (impl_->deps.on_console_message) {
                impl_->deps.on_console_message("Verification (stub)\n");
            }
            complete_deployment();
            break;
    }
}

void Autopilot::advance_phase() {
    types::DeployPhase next_phase = types::DeployPhase::Baseline;  // Default, will be overwritten
    switch (impl_->current.phase) {
        case types::DeployPhase::Baseline:
            next_phase = types::DeployPhase::Measure;
            break;
        case types::DeployPhase::Measure:
            next_phase = types::DeployPhase::Plan;
            break;
        case types::DeployPhase::Plan:
            next_phase = types::DeployPhase::RpcStart;
            break;
        case types::DeployPhase::RpcStart:
            next_phase = types::DeployPhase::LoadingWeights;
            break;
        case types::DeployPhase::LoadingWeights:
            next_phase = types::DeployPhase::Warmup;
            break;
        case types::DeployPhase::Warmup:
            next_phase = types::DeployPhase::Verify;
            break;
        case types::DeployPhase::Verify:
            abort_deployment("Unexpected phase transition from Verify");
            return;
    }

    start_phase(next_phase);
}

void Autopilot::on_engine_ready(types::DeploymentId deployment_id) {
    if (deployment_id != impl_->current.deployment_id) {
        return;
    }

    if (impl_->state != types::SwarmState::Deploying || impl_->current.phase != types::DeployPhase::LoadingWeights) {
        return;
    }

    if (impl_->deps.on_console_message) {
        impl_->deps.on_console_message("Engine is ready\n");
    }

    advance_phase();
}

void Autopilot::on_engine_failed(types::DeploymentId deployment_id, engine::EngineError error) {
    if (deployment_id != impl_->current.deployment_id) {
        return;
    }

    if (impl_->state != types::SwarmState::Deploying || impl_->current.phase != types::DeployPhase::LoadingWeights) {
        return;
    }

    std::string error_msg = "Engine failed: " + std::string(engine::to_string(error));
    abort_deployment(error_msg);
}

void Autopilot::complete_deployment() {
    if (impl_->current.timer_id != 0 && impl_->deps.timers != nullptr) {
        impl_->deps.timers->cancel(impl_->current.timer_id);
        impl_->current.timer_id = 0;
    }

    if (impl_->deps.registry != nullptr) {
        impl_->deps.registry->set_model_state(types::ModelState::Ready);
    }

    if (impl_->deps.dispatcher != nullptr) {
        dispatcher::ModelStatus status;
        status.availability = dispatcher::ModelAvailability::Ready;
        status.deployment_id = impl_->current.deployment_id;
        status.predicted_tok_s = impl_->current.placement.has_value() ? impl_->current.placement->predicted_tok_s : 0.0;
        impl_->deps.dispatcher->set_model_status(status);
    }

    impl_->state = types::SwarmState::Ready;

    if (impl_->deps.on_console_message) {
        double speed = impl_->current.placement.has_value() ? impl_->current.placement->predicted_tok_s : 0.0;
        impl_->deps.on_console_message("Model ready. Predicted speed: " + std::to_string(speed) + " tok/s\n");
    }
}

void Autopilot::abort_deployment(std::string_view reason) {
    if (impl_->current.timer_id != 0 && impl_->deps.timers != nullptr) {
        impl_->deps.timers->cancel(impl_->current.timer_id);
        impl_->current.timer_id = 0;
    }

    if (impl_->deps.registry != nullptr) {
        impl_->deps.registry->set_model_state(types::ModelState::NotStarted);
    }

    impl_->state = types::SwarmState::Idle;
    impl_->current = DeployContext{};

    if (impl_->deps.on_console_message) {
        impl_->deps.on_console_message(std::string("Deployment aborted: ") + std::string(reason) + "\n");
    }
}

}  // namespace swarm::initiator::autopilot