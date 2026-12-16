// Keep guards independent of checkout path (LLVM otherwise embeds absolute paths).
#ifndef SRC_INITIATOR_MODEL_PROFILE_MODEL_PROFILE_HPP  // NOLINT(llvm-header-guard)
#define SRC_INITIATOR_MODEL_PROFILE_MODEL_PROFILE_HPP

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "gguf_reader/gguf_reader.hpp"

namespace swarm {
struct LayerMemory {
    std::uint64_t weight_bytes = 0;
    std::uint64_t kv_bytes = 0;
};
struct ModelProfile {
    std::string architecture;
    std::uint64_t context_tokens = 8192;
    std::vector<LayerMemory> layers;
    std::map<std::string, std::uint64_t> nonblock_tensors;
};
struct NodePlacement {
    std::string name;
    std::uint64_t first = 0;
    std::uint64_t end = 0;
    std::vector<std::string> nonblock_tensors;
    std::uint64_t engine_buffer_bytes = 0;
    std::uint64_t overhead_bytes = 0;
    std::uint64_t limit_bytes = 0;
};
struct NodeMemory {
    std::string name;
    std::uint64_t weight_bytes = 0;
    std::uint64_t nonblock_bytes = 0;
    std::uint64_t kv_bytes = 0;
    std::uint64_t engine_buffer_bytes = 0;
    std::uint64_t overhead_bytes = 0;
    std::uint64_t total_bytes = 0;
    std::uint64_t limit_bytes = 0;
    bool fits = false;
};
enum class KvCacheType { F16, Q8_0 };

ModelProfile build_profile(const GgufHeader& header, std::uint64_t context_tokens = 8192);
// Selects the engine's cache format and accounts for context padding.
ModelProfile build_profile(const GgufHeader& header, std::uint64_t context_tokens, KvCacheType cache_type);
std::vector<NodeMemory> estimate_ram(const ModelProfile& model, const std::vector<NodePlacement>& nodes);
}  // namespace swarm
#endif
