#pragma once  // NOLINT(llvm-header-guard)

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "types/types.hpp"

namespace swarm::initiator::engine {

enum class KvCacheType : std::uint8_t { F16, Q8_0 };

// -lm <mode>: none = anonymous RAM (distributed mode, no SSD paging),
// mlock = locked pages, mmap = baseline S1 measurement only ("RAM + SSD").
// Spelling is verified against the pinned revision (M-04f).
enum class LoadMode : std::uint8_t { None, Mlock, Mmap };

// Fields change by autopilot: converts planner::Placement
// at LaunchConfig. Engine does not know about planner.
struct LaunchConfig {
    // Model and topology
    std::filesystem::path model_path;        // -m
    std::vector<std::string> rpc_endpoints;  // --rpc, "ip:port"; order = tensor_split
    std::vector<std::uint16_t>
        tensor_split;                // --tensor-split (repeating block shares; output layer is added on last RPC)
    std::uint16_t n_gpu_layers = 0;  // Offloaded repeating blocks; build_args adds output layer for -ngl
    std::uint16_t main_gpu = 0;      // --main-gpu (only if n_gpu_layers > 0)

    // Runtime
    types::ContextTokens context_tokens = types::kContextLimit;  // -c 8192
    std::uint16_t parallel = 1;                                  // -np 1
    std::uint16_t batch_size = 512;                              // -b 512
    std::uint16_t ubatch_size = 256;                             // -ub 256
    std::optional<std::uint16_t> threads;                        // --threads (nullopt: llama-server default)
    std::optional<std::uint16_t> threads_batch;                  // --threads-batch

    // Memory
    LoadMode load_mode = LoadMode::None;            // -lm none (replaces --no-mmap/--mlock)
    bool lazy = false;                              // -lzm off (lazy loading forbidden)
    KvCacheType kv_cache_type = KvCacheType::Q8_0;  // --cache-type-k/v (q8_0 requires -fa on)

    // Behavior
    bool flash_attention = true;                                // -fa on
    bool no_context_shift = true;                               // --no-context-shift
    bool no_slots = true;                                       // --no-slots (cancel strategy: close connection)
    std::optional<std::string> reasoning = std::string{"off"};  // --reasoning off (Qwen3 thinking, M-04f)
    // Pinned-revision defaults are set explicitly (M-04f checklist):
    std::optional<std::string> fit = std::string{"off"};      // -fit off keeps the planner's layer placement
    std::optional<std::string> cache_ram = std::string{"0"};  // --cache-ram 0 disables the RAM prompt cache
    std::uint16_t poll = 0;                                   // --poll 0 (revision default 50 -> 0)
    bool no_op_offload = true;                                // --no-op-offload
    bool no_repack = true;                                    // --no-repack
    bool props = false;  // --props; enable only if the pin gates /apply-template behind it (M-04f)

    // Network
    std::string host = "127.0.0.1";  // --host
    std::uint16_t port = 8081;       // --port

    // Diagnostics
    bool metrics = false;                // --metrics
    bool placement_diagnostics = false;  // -lv 5: capture layer placement diagnostics
    std::uint16_t expected_layers = 0;   // n_layers_total for placement diagnostics

    // Identity
    types::DeploymentId deployment_id = 0;
};

[[nodiscard]] std::vector<std::string> build_args(const LaunchConfig& config, const std::filesystem::path& executable);

}  // namespace swarm::initiator::engine