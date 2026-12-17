#include "autopilot/autopilot.hpp"

#include <chrono>
#include <string>
#include <utility>

#include "dispatcher/chat_dispatcher.hpp"
#include "engine/engine.hpp"
#include "loop/event.hpp"
#include "loop/event_loop.hpp"
#include "loop/timer_service.hpp"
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

}  // namespace

struct Autopilot::Impl {
    AutopilotConfig config;
    Dependencies deps;
    types::SwarmState state = types::SwarmState::Idle;
    DeployContext current;
    types::DeploymentId next_deployment_id = 0;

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

void Autopilot::on_node_joined(std::string_view /*node_id*/) {}
void Autopilot::on_node_left(std::string_view /*node_id*/) {}
void Autopilot::on_node_lost(std::string_view /*node_id*/) {}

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