#include "engine/launch_config.hpp"

#include <cstddef>
#include <string>
#include <utility>

namespace swarm::initiator::engine {
namespace {

void append_joined(std::vector<std::string>& args, const std::vector<std::string>& items) {
    std::string combined;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) {
            combined += ',';
        }
        combined += items[i];
    }
    args.emplace_back(std::move(combined));
}

void append_joined_numbers(std::vector<std::string>& args, const std::vector<std::uint16_t>& items,
                           bool add_output_layer = false) {
    std::string combined;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) {
            combined += ',';
        }
        const std::uint32_t value =
            static_cast<std::uint32_t>(items[i]) + (add_output_layer && i + 1 == items.size() ? 1U : 0U);
        combined += std::to_string(value);
    }
    args.emplace_back(std::move(combined));
}

const char* kv_cache_type_name(KvCacheType type) { return type == KvCacheType::Q8_0 ? "q8_0" : "f16"; }

const char* load_mode_name(LoadMode mode) {
    switch (mode) {
        case LoadMode::None:
            return "none";
        case LoadMode::Mlock:
            return "mlock";
        case LoadMode::Mmap:
            return "mmap";
    }
    return "none";  // unreachable; silences -Wreturn-type
}

}  // namespace

std::vector<std::string> build_args(const LaunchConfig& config, const std::filesystem::path& executable) {
    std::vector<std::string> args;
    args.emplace_back(executable.string());

    // Model and topology
    args.emplace_back("-m");
    args.emplace_back(config.model_path.string());
    if (!config.rpc_endpoints.empty()) {
        args.emplace_back("--rpc");
        append_joined(args, config.rpc_endpoints);
    }
    args.emplace_back("--split-mode");
    args.emplace_back("layer");
    if (!config.tensor_split.empty()) {
        args.emplace_back("--tensor-split");
        append_joined_numbers(args, config.tensor_split, config.n_gpu_layers > 0);
    }
    args.emplace_back("-ngl");
    args.emplace_back(
        std::to_string(static_cast<std::uint32_t>(config.n_gpu_layers) + (config.n_gpu_layers > 0 ? 1U : 0U)));
    // --main-gpu (n_gpu_layers > 0).
    if (config.n_gpu_layers > 0) {
        args.emplace_back("--main-gpu");
        args.emplace_back(std::to_string(config.main_gpu));
    }

    // Memory: -lm replaces --no-mmap/--mlock on the pinned revision.
    args.emplace_back("-lm");
    args.emplace_back(load_mode_name(config.load_mode));
    args.emplace_back("-lzm");
    args.emplace_back(config.lazy ? "on" : "off");
    args.emplace_back("-c");
    args.emplace_back(std::to_string(config.context_tokens));

    // Runtime
    args.emplace_back("-np");
    args.emplace_back(std::to_string(config.parallel));
    args.emplace_back("-b");
    args.emplace_back(std::to_string(config.batch_size));
    args.emplace_back("-ub");
    args.emplace_back(std::to_string(config.ubatch_size));
    if (config.no_context_shift) {
        args.emplace_back("--no-context-shift");
    }
    if (config.flash_attention) {
        args.emplace_back("-fa");
        args.emplace_back("on");
    }
    args.emplace_back("--cache-type-k");
    args.emplace_back(kv_cache_type_name(config.kv_cache_type));
    args.emplace_back("--cache-type-v");
    args.emplace_back(kv_cache_type_name(config.kv_cache_type));

    // Pinned-revision defaults are explicit (M-04f): -fit on -> off,
    // --cache-ram 8192 -> 0, --poll 50 -> 0.
    if (config.fit.has_value()) {
        args.emplace_back("-fit");
        args.emplace_back(*config.fit);
    }
    if (config.cache_ram.has_value()) {
        args.emplace_back("--cache-ram");
        args.emplace_back(*config.cache_ram);
    }
    args.emplace_back("--poll");
    args.emplace_back(std::to_string(config.poll));
    if (config.no_op_offload) {
        args.emplace_back("--no-op-offload");
    }
    if (config.no_repack) {
        args.emplace_back("--no-repack");
    }
    if (config.props) {
        args.emplace_back("--props");
    }

    if (config.threads.has_value()) {
        args.emplace_back("--threads");
        args.emplace_back(std::to_string(*config.threads));
    }
    if (config.threads_batch.has_value()) {
        args.emplace_back("--threads-batch");
        args.emplace_back(std::to_string(*config.threads_batch));
    }

    // Network
    args.emplace_back("--host");
    args.emplace_back(config.host);
    args.emplace_back("--port");
    args.emplace_back(std::to_string(config.port));

    // Diagnostics & behavior
    if (config.no_slots) {
        args.emplace_back("--no-slots");
    }
    if (config.metrics) {
        args.emplace_back("--metrics");
    }
    if (config.placement_diagnostics) {
        args.emplace_back("-lv");
        args.emplace_back("5");
    }
    if (config.reasoning.has_value()) {
        args.emplace_back("--reasoning");
        args.emplace_back(*config.reasoning);
    }
    return args;
}

}  // namespace swarm::initiator::engine