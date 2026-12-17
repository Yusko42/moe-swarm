#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>

#include "autopilot/autopilot_config.hpp"
#include "autopilot/deploy_context.hpp"
#include "engine/engine_error.hpp"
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
//   - trigger rebuilds on composition changes (FT-4 p.3.5, FT-6);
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
    // Callback for console output (e.g., errors, phase transitions).
    // The console reader will bind this to print messages to stdout.
    using ConsoleCallback = std::function<void(std::string_view)>;

    struct Dependencies {
        EventLoop* loop = nullptr;
        NodeRegistry* registry = nullptr;
        dispatcher::ChatDispatcher* dispatcher = nullptr;
        engine::Engine* engine = nullptr;
        TimerService* timers = nullptr;
        ConsoleCallback on_console_message{};
    };

    Autopilot(AutopilotConfig config, Dependencies deps);
    ~Autopilot();

    Autopilot(const Autopilot&) = delete;
    Autopilot& operator=(const Autopilot&) = delete;
    Autopilot(Autopilot&&) = delete;
    Autopilot& operator=(Autopilot&&) = delete;

    // Console commands.
    void on_start();
    void on_disband();

    // Composition changes (published by the loop on registry events).
    // NOTE: Uses string_view matching NodeRegistry's internal node_id ("n1", "n2").
    // Mapping between HTTP UUID and internal ID is handled by RegistryAgentBackend.
    // TODO: Unify identifier types across Autopilot, Registry, and Planner in a future refactor.
    void on_node_joined(std::string_view node_id);
    void on_node_left(std::string_view node_id);
    void on_node_lost(std::string_view node_id);

    // TimerService callback.
    void on_timer(std::uint64_t timer_id, types::DeploymentId deployment_id);

    // Read-only observers.
    [[nodiscard]] types::SwarmState state() const noexcept;
    [[nodiscard]] types::DeployPhase phase() const noexcept;
    [[nodiscard]] types::DeploymentId deployment_id() const noexcept;

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    // Private helpers for state transitions
    void start_phase(types::DeployPhase phase);
    void abort_deployment(std::string_view reason);

    // Phase transitions
    void advance_phase();

    // Engine callbacks (called from coroutine on io-thread)
    void on_engine_ready(types::DeploymentId deployment_id);
    void on_engine_failed(types::DeploymentId deployment_id, engine::EngineError error);

    // Complete deployment successfully (after verify phase)
    void complete_deployment();
};

}  // namespace autopilot
}  // namespace swarm::initiator