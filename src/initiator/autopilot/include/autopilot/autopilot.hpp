#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "autopilot/autopilot_config.hpp"
#include "autopilot/deploy_context.hpp"
#include "engine/engine_error.hpp"
#include "registry/states.hpp"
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

// Layer range actually observed on a node after the model has loaded.
// node_id is the registry's internal id ("n1", "n2", ...).
struct ObservedLayers {
    std::string node_id;
    LayerRange range;
};

// Placement diagnostics are valid only for the deployment that produced them.
struct PlacementProbeResult {
    types::DeploymentId deployment_id = 0;
    std::vector<ObservedLayers> nodes;
    // Registry id of the node that hosts the output layer. Missing value is a
    // probe mismatch when verification expects an output placement.
    std::optional<std::string> output_node_id = std::nullopt;
};

enum class PlacementProbeStatus : std::uint8_t {
    Pending,  // diagnostics are still being drained
    Ready,    // probe result is available
    Failed,   // deterministic failure (parse error, disabled diagnostics, no run, invalid data)
};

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

    // Source of the actual placement for the verify phase (§4.6). The callback
    // must return every node in the placement; missing data fails verification.
    using PlacementProbe = std::function<std::optional<PlacementProbeResult>()>;
    using PlacementProbeStatusCallback = std::function<PlacementProbeStatus()>;
    using PlacementProbeFailureReason = std::function<std::string()>;
    using ShutdownCallback = std::function<void()>;

    struct Dependencies {
        EventLoop* loop = nullptr;
        NodeRegistry* registry = nullptr;
        dispatcher::ChatDispatcher* dispatcher = nullptr;
        engine::Engine* engine = nullptr;
        TimerService* timers = nullptr;
        ConsoleCallback on_console_message{};
        PlacementProbe placement_probe{};
        ShutdownCallback on_shutdown{};
        // Optional: distinguishes pending vs deterministic failure so Verify
        // can abort immediately on parse errors / disabled diagnostics.
        PlacementProbeStatusCallback placement_probe_status{};
        PlacementProbeFailureReason placement_probe_failure_reason{};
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

    // Unexpected engine process termination (ProcessExited event).
    // deployment_id fences stale events from a previous attempt.
    void on_engine_exited(types::DeploymentId deployment_id, types::ErrorCode code);

    // TimerService callback.
    void on_timer(std::uint64_t timer_id, types::DeploymentId deployment_id);

    // Read-only observers.
    [[nodiscard]] types::SwarmState state() const noexcept;
    [[nodiscard]] types::DeployPhase phase() const noexcept;
    [[nodiscard]] types::DeploymentId deployment_id() const noexcept;
    [[nodiscard]] std::optional<double> actual_tok_s() const noexcept;
    // Code of the last failed deployment; cleared on a new /start.
    [[nodiscard]] std::optional<types::ErrorCode> last_error_code() const noexcept;

   private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace autopilot
}  // namespace swarm::initiator