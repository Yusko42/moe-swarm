#include "autopilot/autopilot.hpp"

#include <utility>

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

    Impl(AutopilotConfig cfg, Dependencies d) : config(std::move(cfg)), deps(d) {}
};

Autopilot::Autopilot(AutopilotConfig config, Dependencies deps)
    : impl_(std::make_unique<Impl>(std::move(config), deps)) {}

Autopilot::~Autopilot() = default;

void Autopilot::on_start() {
    // TODO: drive Idle -> Deploying, start baseline phase.
}

void Autopilot::on_disband() {
    // TODO: drive any state -> Disbanding.
}

void Autopilot::on_node_joined(const types::NodeId& /*node_id*/) {
    // TODO: schedule rebuild if state == Ready.
}

void Autopilot::on_node_left(const types::NodeId& /*node_id*/) {
    // TODO: schedule rebuild if state == Ready.
}

void Autopilot::on_node_lost(const types::NodeId& /*node_id*/) {
    // TODO: abort current deployment or schedule rebuild.
}

void Autopilot::on_timer(std::uint64_t /*timer_id*/) {
    // TODO: phase deadline expired -> fail deployment -> Idle.
}

types::SwarmState Autopilot::state() const noexcept { return impl_->state; }

types::DeployPhase Autopilot::phase() const noexcept { return impl_->current.phase; }

types::DeploymentId Autopilot::deployment_id() const noexcept {
    return impl_->current.deployment_id;
}

}  // namespace swarm::initiator::autopilot