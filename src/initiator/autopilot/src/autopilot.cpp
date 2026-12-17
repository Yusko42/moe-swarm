#include "autopilot/autopilot.hpp"

#include <utility>

#include "console/messages.hpp"
#include "dispatcher/chat_dispatcher.hpp"
#include "engine/engine.hpp"
#include "loop/event_loop.hpp"
#include "loop/timer_service.hpp"
#include "registry/node_registry.hpp"

namespace swarm::initiator::autopilot {

struct Autopilot::Impl {
    AutopilotConfig config;
    Dependencies deps;
    types::SwarmState state = types::SwarmState::Idle;
    DeployContext current;
    types::DeploymentId next_deployment_id = 1;

    Impl(AutopilotConfig cfg, Dependencies d) : config(std::move(cfg)), deps(std::move(d)) {}
};

Autopilot::Autopilot(AutopilotConfig config, Dependencies deps)
    : impl_(std::make_unique<Impl>(std::move(config), std::move(deps))) {}

Autopilot::~Autopilot() = default;

void Autopilot::on_start() {
    // TODO: drive Idle -> Deploying, start baseline phase.
    if (impl_->deps.on_console_message) {
        impl_->deps.on_console_message(impl_->state == types::SwarmState::Ready ? console::messages::kAlreadyStarted
                                                                                : console::messages::kBaseline);
    }
}

void Autopilot::on_disband() {
    // TODO: drive any state -> Disbanding.
    if (impl_->deps.on_console_message) {
        impl_->deps.on_console_message(console::messages::kDisbanded);
    }
    if (impl_->deps.loop) {
        impl_->deps.loop->stop();
    }
}

void Autopilot::on_node_joined(std::string_view /*node_id*/) {
    // TODO: schedule rebuild if state == Ready.
}

void Autopilot::on_node_left(std::string_view /*node_id*/) {
    // TODO: schedule rebuild if state == Ready.
}

void Autopilot::on_node_lost(std::string_view /*node_id*/) {
    // TODO: abort current deployment or schedule rebuild.
}

void Autopilot::on_timer(std::uint64_t /*timer_id*/, types::DeploymentId /*deployment_id*/) {
    // TODO: phase deadline expired -> fail deployment -> Idle.
    // The deployment_id check ensures we ignore stale timers from previous attempts.
}

types::SwarmState Autopilot::state() const noexcept { return impl_->state; }

types::DeployPhase Autopilot::phase() const noexcept { return impl_->current.phase; }

types::DeploymentId Autopilot::deployment_id() const noexcept { return impl_->current.deployment_id; }

}  // namespace swarm::initiator::autopilot
