#pragma once

#include <cstdint>
#include <memory>

#include "autopilot/autopilot_config.hpp"
#include "autopilot/deploy_context.hpp"
#include "types/types.hpp"

namespace swarm::initiator {

class EventLoop;
class NodeRegistry;
class TimerService;

namespace dispatcher {
class ChatDispatcher;
}  // namespace dispatcher

namespace engine {
class Engine;
}  // namespace engine

namespace autopilot {

// Autopilot owns the swarm-level deployment state machine.
//
// Responsibility (architecture §3.1):
//   - drive the seven deployment phases (§5.1);
//   - maintain a monotonically increasing deployment_id (§5.1);
//   - trigger rebuilds on composition changes (ФТ-4 п.3.5, ФТ-6);
//   - verify the actual placement after load (§4.6);
//   - transition to Idle on any deployment error, never to Failed
//     (Failed is reserved for fatal initiator errors).
//
// Threading contract:
//   All public methods MUST be called from the EventLoop io-thread.
//   Autopilot mutates NodeRegistry / ChatDispatcher / Engine only via
//   direct calls on that thread; no internal mutexes.
//
// Lifecycle:
//   Construct once per `swarm create`. Call on_start() on "/start",
//   on_disband() on "/disband", on_node_*() on composition changes,
//   on_timer() on TimerService expiry. The Autopilot does not own the
//   EventLoop, Registry, Dispatcher, Engine or TimerService — their
//   lifetimes must exceed the Autopilot's.
class Autopilot {
   public:
    struct Dependencies {
        EventLoop* loop = nullptr;
        NodeRegistry* registry = nullptr;
        dispatcher::ChatDispatcher* dispatcher = nullptr;
        engine::Engine* engine = nullptr;
        TimerService* timers = nullptr;
    };

    Autopilot(AutopilotConfig config, Dependencies deps);
    ~Autopilot();  // NOLINT(performance-trivially-destructible): pimpl — Impl is incomplete here

    Autopilot(const Autopilot&) = delete;
    Autopilot& operator=(const Autopilot&) = delete;
    Autopilot(Autopilot&&) = delete;
    Autopilot& operator=(Autopilot&&) = delete;

    // Console commands.
    void on_start();
    void on_disband();

    // Composition changes (published by the loop on registry events).
    void on_node_joined(const types::NodeId& node_id);
    void on_node_left(const types::NodeId& node_id);
    void on_node_lost(const types::NodeId& node_id);

    // TimerService callback.
    void on_timer(std::uint64_t timer_id);

    // Read-only observers.
    [[nodiscard]] types::SwarmState state() const noexcept;
    [[nodiscard]] types::DeployPhase phase() const noexcept;
    [[nodiscard]] types::DeploymentId deployment_id() const noexcept;

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace autopilot
}  // namespace swarm::initiator