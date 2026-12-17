#include "planner/prediction.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace swarm::planner {
namespace {
using types::Bytes;

std::uint64_t positive_scalar(const GgufHeader& header, const std::string& key) {
    const auto it = header.metadata.find(key);
    if (it == header.metadata.end()) {
        throw std::invalid_argument("GGUF: missing " + key);
    }
    const auto& value = it->second;
    const bool is_unsigned = value.type == 0 || value.type == 2 || value.type == 4 || value.type == 10;
    if (!is_unsigned || value.integers.size() != 1 || value.integers.front() == 0) {
        throw std::invalid_argument("GGUF: invalid " + key);
    }
    return value.integers.front();
}

struct Experts {
    std::uint64_t total;
    std::uint64_t used;
};

Experts read_experts(const GgufHeader& header, const std::string& architecture) {
    const auto count = architecture + ".expert_count";
    const auto used = architecture + ".expert_used_count";
    if (!header.metadata.contains(count) && !header.metadata.contains(used) && architecture != "qwen3moe" &&
        architecture != "qwen2moe") {
        return {};
    }
    const Experts experts{positive_scalar(header, count), positive_scalar(header, used)};
    if (experts.used > experts.total) {
        throw std::invalid_argument("GGUF: expert_used_count exceeds expert_count");
    }
    return experts;
}

Bytes active_bytes(const TensorInfo& tensor, std::string_view name, Experts experts) {
    if (name != "ffn_gate_exps.weight" && name != "ffn_up_exps.weight" && name != "ffn_down_exps.weight" &&
        name != "ffn_gate_up_exps.weight") {
        return tensor.size_bytes;
    }
    if (experts.total == 0 || tensor.shape.size() != 3 || tensor.shape.back() != experts.total ||
        tensor.size_bytes == 0 || tensor.size_bytes % experts.total != 0) {
        throw std::invalid_argument("GGUF: invalid expert tensor " + tensor.name);
    }
    // Packed experts have identical slices, including quantization overhead.
    return (tensor.size_bytes / experts.total) * experts.used;
}

std::uint64_t vocabulary_size(const GgufHeader& header) {
    const auto tokens = header.metadata.find("tokenizer.ggml.tokens");
    if (tokens != header.metadata.end()) {
        const auto& vocab = tokens->second;
        if (vocab.type != 9 || vocab.element_type != 8 || vocab.count == 0) {
            throw std::invalid_argument("GGUF: invalid tokenizer.ggml.tokens");
        }
        return vocab.count;
    }
    for (const auto* name : {"output.weight", "token_embd.weight"}) {
        const auto it = std::ranges::find(header.tensors, name, &TensorInfo::name);
        if (it != header.tensors.end() && it->shape.size() == 2) {
            return it->shape[1];
        }
    }
    return 0;
}
}  // namespace

PredictionProfile build_prediction_profile(const GgufHeader& header, const ModelProfile& model) {
    const auto arch = header.metadata.find("general.architecture");
    if (arch == header.metadata.end() || arch->second.text != model.architecture) {
        throw std::invalid_argument("GGUF: architecture does not match model profile");
    }
    constexpr Bytes bytes_per_logit = 4;
    const auto vocab = vocabulary_size(header);
    if (vocab > std::numeric_limits<Bytes>::max() / bytes_per_logit) {
        throw std::invalid_argument("GGUF: logits size overflow");
    }
    const auto experts = read_experts(header, model.architecture);
    PredictionProfile result;
    result.logits_bytes = vocab * bytes_per_logit;
    result.active_weights_by_layer.resize(model.layers.size());
    std::vector<Bytes> total(model.layers.size());
    for (const auto& tensor : header.tensors) {
        std::string_view name = tensor.name;
        if (!name.starts_with("blk.")) {
            continue;
        }
        name.remove_prefix(4);
        std::size_t layer = 0;
        const auto end = name.data() + name.size();
        const auto [ptr, error] = std::from_chars(name.data(), end, layer);
        if (error != std::errc{} || ptr == end || *ptr != '.' || ptr + 1 == end || layer >= model.layers.size()) {
            throw std::invalid_argument("GGUF: invalid block tensor " + tensor.name);
        }
        if (tensor.size_bytes > model.layers[layer].weight_bytes - total[layer]) {
            throw std::invalid_argument("GGUF: block weights exceed model profile");
        }
        total[layer] += tensor.size_bytes;
        result.active_weights_by_layer[layer] += active_bytes(tensor, std::string_view(ptr + 1, end), experts);
    }
    for (std::size_t i = 0; i < total.size(); ++i) {
        if (total[i] != model.layers[i].weight_bytes || total[i] == 0) {
            throw std::invalid_argument("GGUF: block weights do not match model profile");
        }
    }
    return result;
}

}  // namespace swarm::planner