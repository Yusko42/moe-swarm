#pragma once  // NOLINT(llvm-header-guard)

#include <boost/asio/awaitable.hpp>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <tl/expected.hpp>
#include <vector>

#include "dispatcher/engine_gateway.hpp"
#include "engine/engine_error.hpp"
#include "engine/launch_config.hpp"
#include "engine/placement_diagnostics.hpp"
#include "loop/event_loop.hpp"
#include "types/types.hpp"

namespace swarm::initiator::engine {

// Snapshot of the engine process state. Returned by status().
struct EngineStatus {
    types::RpcState rpc_state = types::RpcState::Absent;
    std::uint16_t port = 0;
    types::DeploymentId deployment_id = 0;
    std::optional<EngineError> last_error;
    std::string spawn_error;
};

enum class PlacementDiagnosticsState : std::uint8_t {
    Pending,  // diagnostics enabled for an active run, layers are still being parsed
    Ready,    // all repeated layers parsed without errors
    Failed,   // parse error, diagnostics disabled, or no active engine run
};

// Layer placement parsed from llama-server diagnostics (-lv 5) for the current
// engine run. Complete only when every repeated block layer [0, expected_layers)
// was assigned without parser conflicts. The output layer (index
// expected_layers) is stored separately and never part of the block map.
struct EnginePlacementObservation {
    types::DeploymentId deployment_id = 0;
    std::uint16_t expected_layers = 0;
    bool complete = false;
    bool parse_error = false;
    std::map<std::uint16_t, std::string> layer_to_device;
    std::vector<std::uint16_t> layers;
    std::vector<std::string> layer_devices;
    std::map<std::string, std::string> device_endpoints;
    std::optional<std::string> output_layer_device;
};

struct ProbeResult {
    double tok_s = 0.0;
    std::uint32_t output_tokens = 0;
    std::optional<nlohmann::json> timings;
};

// Adapter between dispatcher/autopilot and the external llama-server process.
//
// Lifecycle (autopilot):
//   auto r = engine.start(config);          // sync spawn
//   co_await engine.wait_ready(60s);        // async poll /health
//   ...
//   co_await engine.stop();                 // async SIGTERM -> 2s -> SIGKILL
//
// Gateway (dispatcher):
//   start_generation(), estimate_context().
//
// Not thread-safe: all public methods must be called from the EventLoop io
// thread. `EventLoop&` must outlive Engine and all active coroutines.
class Engine final : public dispatcher::EngineGateway {
   public:
    // `executable` — path to llama-server. Tests pass a fake script.
    explicit Engine(EventLoop& loop, std::filesystem::path executable = "llama-server");
    ~Engine() override;

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;
    Engine(Engine&&) = delete;
    Engine& operator=(Engine&&) = delete;

    //  Lifecycle (autopilot)

    // Spawn llama-server. Does NOT wait for /health (use wait_ready for that).
    // Returns AlreadyRunning if state is Starting / Loading / Running.
    // Returns SpawnFailed on fork/exec failure.
    tl::expected<void, EngineError> start(const LaunchConfig& config);

    // Poll GET /health until 200 or timeout. On 200 -> state = Running, ok.
    // If the process dies during wait -> ProcessKilled/ProcessCrashed.
    // On timeout -> ReadyTimeout (state stays Starting).
    boost::asio::awaitable<tl::expected<void, EngineError>> wait_ready(std::chrono::milliseconds timeout);

    // SIGTERM -> 2 s grace -> SIGKILL. Idempotent. Async via pidfd polling.
    boost::asio::awaitable<void> stop();

    // Single-token streaming probe. Returns predicted_per_second from timings.
    // Note: on a real llama-server, a 1-token generation yields
    // predicted_per_second = 0 (Э-2.1) — this probe is liveness-only;
    // for verify speed measurement, autopilot calls start_generation and reads
    // GenerationDone::predicted_tok_s.
    boost::asio::awaitable<tl::expected<ProbeResult, EngineError>> probe();

    [[nodiscard]] EngineStatus status() const;

    // Actual layer placement observed from the current engine process output.
    // Returns nullopt when placement diagnostics are disabled, no run is
    // active, or the previous run has been stopped/fenced. Stale data from a
    // previous start/stop is never exposed.
    [[nodiscard]] std::optional<EnginePlacementObservation> placement_observation() const;

    // Distinguishes pending diagnostics from deterministic failures so
    // Autopilot::Verify can fail fast instead of waiting for the full timeout.
    [[nodiscard]] PlacementDiagnosticsState placement_diagnostics_state() const;
    [[nodiscard]] std::optional<std::string> placement_failure_reason() const;

    // Gateway (dispatcher)

    std::unique_ptr<dispatcher::GenerationHandle> start_generation(const dispatcher::GenerationRequest& request,
                                                                   dispatcher::GenerationCallbacks callbacks) override;

    void estimate_context(const nlohmann::json& messages,
                          dispatcher::EngineGateway::EstimateCallback callback) override;

   private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace swarm::initiator::engine
