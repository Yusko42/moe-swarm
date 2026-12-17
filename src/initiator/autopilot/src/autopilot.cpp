#include "autopilot/autopilot.hpp"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <exception>
#include <utility>

#include "console/messages.hpp"
#include "dispatcher/chat_dispatcher.hpp"
#include "engine/engine.hpp"
#include "loop/event_loop.hpp"
#include "loop/timer_service.hpp"
#include "registry/node_registry.hpp"

namespace swarm::initiator::autopilot {
namespace {

bool needs_disband(const NodeRecord& node) { return node.role == NodeRole::Neighbor && node.state != NodeState::Left; }

boost::asio::awaitable<void> disband(Autopilot::Dependencies deps) {
    if (deps.engine) {
        co_await deps.engine->stop();
    }
    if (deps.dispatcher) {
        deps.dispatcher->stop_all(
            {.code = types::ErrorCode::Disbanded, .message = std::string{console::messages::kDisbanded}});
    }
    if (deps.registry) {
        deps.registry->set_model_state(ModelState::NotStarted);
        bool waiting = false;
        for (const auto& node : deps.registry->snapshot()) {
            if (needs_disband(node)) {
                auto desired = node.desired;
                desired.action = types::Action::Disband;
                deps.registry->set_desired(node.node_id, desired);
                waiting = true;
            }
        }
        if (waiting) {
            boost::asio::steady_timer deadline{deps.loop->ioc(), std::chrono::seconds{3}};
            co_await deadline.async_wait(boost::asio::use_awaitable);
            for (const auto& node : deps.registry->snapshot()) {
                if (needs_disband(node) && deps.on_console_message) {
                    deps.on_console_message(console::messages::not_notified(node.name));
                }
            }
        }
    }
    if (deps.on_console_message) {
        deps.on_console_message(console::messages::kDisbanded);
    }
    deps.loop->stop();
}

}  // namespace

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
    if (impl_->state == types::SwarmState::Disbanding) {
        return;
    }
    // TODO: drive Idle -> Deploying, start baseline phase.
    if (impl_->deps.on_console_message) {
        impl_->deps.on_console_message(impl_->state == types::SwarmState::Ready ? console::messages::kAlreadyStarted
                                                                                : console::messages::kBaseline);
    }
}

void Autopilot::on_disband() {
    if (impl_->state == types::SwarmState::Disbanding || !impl_->deps.loop) {
        return;
    }
    impl_->state = types::SwarmState::Disbanding;
    boost::asio::co_spawn(impl_->deps.loop->ioc(), disband(impl_->deps), [](const std::exception_ptr& failure) {
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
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
