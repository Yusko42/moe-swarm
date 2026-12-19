#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>

namespace swarm::initiator::autopilot {

// Timeouts for each deployment phase (architecture §5.1, §8).
// All deadlines use steady_clock; the autopilot never reads wall time.
struct PhaseTimeouts {
    std::chrono::milliseconds baseline{300'000};         // §5.1: 300 s default
    std::chrono::milliseconds measure{10'000};           // §5.1: 10 s
    std::chrono::milliseconds plan{100};                 // §5.1: 100 ms
    std::chrono::milliseconds rpc_start{15'000};         // §5.1: 15 s
    std::chrono::milliseconds loading_weights{300'000};  // §8: function of size/bw
    std::chrono::milliseconds warmup{60'000};            // §5.1: 60 s
    std::chrono::milliseconds verify{60'000};            // §5.1: 60 s [Э-03d]
};

// Static configuration for the autopilot, set once at construction.
// Paths, model identity and phase timeouts do not change across deployments.
struct AutopilotConfig {
    std::filesystem::path model_path;
    std::filesystem::path engine_executable{"llama-server"};
    std::uint16_t engine_port = 8081;
    PhaseTimeouts timeouts;
};

}  // namespace swarm::initiator::autopilot