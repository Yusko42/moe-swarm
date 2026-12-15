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
    args.push_back(std::move(combined));
}

void append_joined_numbers(std::vector<std::string>& args, const std::vector<std::uint16_t>& items) {
    std::string combined;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) {
            combined += ',';
        }
        combined += std::to_string(items[i]);
    }
    args.push_back(std::move(combined));
}

const char* kv_cache_type_name(KvCacheType type) { return type == KvCacheType::Q8_0 ? "q8_0" : "f16"; }

}  // namespace

std::vector<std::string> build_args(const LaunchConfig& config, const std::filesystem::path& executable) {
    std::vector<std::string> args;
    args.push_back(executable.string());

    // Model and topology
    args.push_back("-m");
    args.push_back(config.model_path.string());

    if (!config.rpc_endpoints.empty()) {
        args.push_back("--rpc");
        append_joined(args, config.rpc_endpoints);
    }

    args.push_back("--split-mode");
    args.push_back("layer");

    if (!config.tensor_split.empty()) {
        args.push_back("--tensor-split");
        append_joined_numbers(args, config.tensor_split);
    }

    args.push_back("-ngl");
    args.push_back(std::to_string(config.n_gpu_layers));

    // --main-gpu (n_gpu_layers > 0).
    if (config.n_gpu_layers > 0) {
        args.push_back("--main-gpu");
        args.push_back(std::to_string(config.main_gpu));
    }

    // Memory
    if (config.no_mmap) {
        args.push_back("--no-mmap");
    }
    if (config.mlock) {
        args.push_back("--mlock");
    }
    args.push_back("-c");
    args.push_back(std::to_string(config.context_tokens));

    // Runtime
    args.push_back("-np");
    args.push_back(std::to_string(config.parallel));
    args.push_back("-b");
    args.push_back(std::to_string(config.batch_size));
    args.push_back("-ub");
    args.push_back(std::to_string(config.ubatch_size));

    if (config.no_context_shift) {
        args.push_back("--no-context-shift");
    }
    if (config.flash_attention) {
        args.push_back("-fa");
        args.push_back("on");
    }

    args.push_back("--cache-type-k");
    args.push_back(kv_cache_type_name(config.kv_cache_type));
    args.push_back("--cache-type-v");
    args.push_back(kv_cache_type_name(config.kv_cache_type));

    if (config.threads.has_value()) {
        args.push_back("--threads");
        args.push_back(std::to_string(*config.threads));
    }
    if (config.threads_batch.has_value()) {
        args.push_back("--threads-batch");
        args.push_back(std::to_string(*config.threads_batch));
    }

    // Network
    args.push_back("--host");
    args.push_back(config.host);
    args.push_back("--port");
    args.push_back(std::to_string(config.port));

    // Diagnostics & behavior
    if (config.no_slots) {
        args.push_back("--no-slots");
    }
    if (config.metrics) {
        args.push_back("--metrics");
    }
    if (config.reasoning.has_value()) {
        args.push_back("--reasoning");
        args.push_back(*config.reasoning);
    }

    return args;
}

}  // namespace swarm::initiator::engine