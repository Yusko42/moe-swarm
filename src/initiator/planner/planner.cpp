#include "planner/planner.hpp"

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <optional>
#include <set>
#include <vector>

namespace swarm::planner {
namespace {

using types::Bytes;
constexpr Bytes kMiB = Settings::kMiB;
constexpr Bytes kRpcMarginMib = 256;
constexpr auto kUnreachable = std::numeric_limits<std::size_t>::max();

std::optional<Bytes> remaining(Bytes limit, std::initializer_list<Bytes> expenses) {
    for (const Bytes expense : expenses) {
        if (expense > limit) {
            return std::nullopt;
        }
        limit -= expense;
    }
    return limit;
}

Bytes ceil_div(Bytes value, Bytes divisor) { return value / divisor + (value % divisor != 0 ? 1 : 0); }

Bytes safety_margin(Bytes limit) {
    // 8% = 2/25. Split the quotient and remainder to avoid multiplication overflow.
    return std::max(512 * kMiB, 2 * (limit / 25) + ceil_div(2 * (limit % 25), 25));
}

struct ModelMemory {
    std::vector<Bytes> prefix{0};
    Bytes pinned = 0;
    Bytes output = 0;
    Bytes cheapest_layer = std::numeric_limits<Bytes>::max();
};

std::optional<ModelMemory> model_memory(const ModelProfile& model) {
    constexpr Bytes max = std::numeric_limits<Bytes>::max();
    ModelMemory memory;
    memory.prefix.reserve(model.layers.size() + 1);
    for (const auto& layer : model.layers) {
        if (!remaining(max, {memory.prefix.back(), layer.weight_bytes, layer.kv_bytes})) {
            return std::nullopt;
        }
        const Bytes bytes = layer.weight_bytes + layer.kv_bytes;
        memory.cheapest_layer = std::min(memory.cheapest_layer, bytes);
        memory.prefix.push_back(memory.prefix.back() + bytes);
    }
    for (const auto& [name, bytes] : model.nonblock_tensors) {
        if (bytes > max - memory.pinned) {
            return std::nullopt;
        }
        memory.pinned += bytes;
        if (name.starts_with("output.") || name.starts_with("output_norm.") ||
            (name == "token_embd.weight" && !model.nonblock_tensors.contains("output.weight"))) {
            // A tied embedding can also serve as the output projection.
            memory.output += bytes;
        }
    }
    return memory;
}

std::optional<Bytes> rpc_capacity(Bytes limit, Bytes compute, const Settings& settings) {
    const Bytes margin = safety_margin(limit);
    const auto budget = remaining(limit, {settings.rpc_swarm_bytes, settings.rpc_engine_base_bytes, compute, margin});
    if (!budget) {
        return std::nullopt;
    }

    // The process allowance uses 256 MiB of the node's safety margin (§14.4).
    const Bytes max_mib = std::min<Bytes>((limit - settings.rpc_swarm_bytes - (margin - kRpcMarginMib * kMiB)) / kMiB,
                                          std::numeric_limits<std::uint32_t>::max());
    const auto rounded_budget = remaining(max_mib * kMiB, {kRpcMarginMib * kMiB, compute});
    const auto process_budget = remaining(max_mib * kMiB, {settings.rpc_engine_base_bytes, compute});
    if (!rounded_budget || !process_budget) {
        return std::nullopt;
    }
    return std::min({*budget, *rounded_budget, *process_budget});
}

std::uint32_t rpc_limit_mib(Bytes payload, Bytes compute, const Settings& settings) {
    return static_cast<std::uint32_t>(std::max(ceil_div(payload + compute, kMiB) + kRpcMarginMib,
                                               ceil_div(payload + compute + settings.rpc_engine_base_bytes, kMiB)));
}

struct Device {
    types::NodeId id;
    Bytes capacity;
};

struct Partition {
    std::size_t cpu_layers;
    std::vector<std::size_t> rpc_ends;
    std::size_t main_gpu = 0;
};

struct Transition {
    std::size_t without_output = kUnreachable;
    std::size_t with_output = kUnreachable;
    bool place_output_here = false;
};

std::vector<std::vector<Transition>> build_suffixes(const ModelMemory& memory, const std::vector<Device>& devices,
                                                    std::size_t slack) {
    const std::size_t device_count = devices.size();
    // At device i, the start is i + offset: each preceding device takes at least one layer.
    std::vector<std::vector<Transition>> suffix(device_count + 1, std::vector<Transition>(slack + 1));
    suffix.back().back().without_output = slack;

    for (std::size_t i = device_count; i-- > 0;) {
        std::size_t next_without = kUnreachable;
        std::size_t next_with = kUnreachable;
        for (std::size_t offset = slack + 1; offset-- > 0;) {
            const auto& next = suffix[i + 1][offset];
            if (next.without_output != kUnreachable) {
                next_without = offset;
            }
            if (next.with_output != kUnreachable) {
                next_with = offset;
            }
            const auto fits = [&](std::size_t end_offset, Bytes output) {
                return end_offset != kUnreachable &&
                       remaining(devices[i].capacity,
                                 {memory.prefix[i + 1 + end_offset] - memory.prefix[i + offset], output})
                           .has_value();
            };

            // A later reachable end only adds bytes, so each state needs its nearest candidate.
            auto& current = suffix[i][offset];
            if (fits(next_without, 0)) {
                current.without_output = next_without;
            }
            if (fits(next_without, memory.output)) {
                current.with_output = next_without;
                current.place_output_here = true;
            } else if (fits(next_with, 0)) {
                current.with_output = next_with;
            }
        }
    }
    return suffix;
}

std::optional<Partition> partition(const ModelMemory& memory, Bytes cpu_capacity, const std::vector<Device>& devices) {
    const std::size_t layer_count = memory.prefix.size() - 1;
    const std::size_t device_count = devices.size();
    if (devices.empty()) {
        if (memory.prefix.back() <= cpu_capacity) {
            return Partition{.cpu_layers = layer_count, .rpc_ends = {}};
        }
        return std::nullopt;
    }

    const std::size_t slack = layer_count - device_count;
    const auto suffix = build_suffixes(memory, devices, slack);
    for (std::size_t cpu_layers = slack + 1; cpu_layers-- > 0;) {
        if (memory.prefix[cpu_layers] > cpu_capacity || suffix.front()[cpu_layers].with_output == kUnreachable) {
            continue;
        }
        Partition result{.cpu_layers = cpu_layers, .rpc_ends = {}};
        result.rpc_ends.reserve(device_count);
        auto offset = cpu_layers;
        bool needs_output = true;
        for (std::size_t i = 0; i < device_count; ++i) {
            const auto& step = suffix[i][offset];
            offset = needs_output ? step.with_output : step.without_output;
            if (needs_output && step.place_output_here) {
                result.main_gpu = i;
                needs_output = false;
            }
            result.rpc_ends.push_back(i + 1 + offset);
        }
        return result;
    }
    return std::nullopt;
}

LayerMemory block_memory(const ModelProfile& model, std::size_t begin, std::size_t end) {
    LayerMemory sum;
    for (std::size_t i = begin; i < end; ++i) {
        sum.weight_bytes += model.layers[i].weight_bytes;
        sum.kv_bytes += model.layers[i].kv_bytes;
    }
    return sum;
}

}  // namespace

tl::expected<Placement, PlanError> plan(const ModelProfile& model, const NodeSet& nodes, const Settings& settings) {
    const auto layer_count = model.layers.size();
    const auto compute = settings.compute_by_ubatch.find(settings.ubatch);
    if (layer_count == 0 || layer_count > std::numeric_limits<std::uint16_t>::max() || model.context_tokens == 0 ||
        settings.ubatch == 0 || compute == settings.compute_by_ubatch.end()) {
        return tl::unexpected(PlanError::ProtocolError);
    }
    const auto memory = model_memory(model);
    if (!memory) {
        return tl::unexpected(PlanError::ProtocolError);
    }

    std::vector<Device> devices;
    std::set<types::NodeId> assigned;
    for (const auto& node : nodes.rpc) {
        if (node.state != types::NodeState::Assigned) {
            continue;
        }
        if (!assigned.insert(node.node_id).second) {
            return tl::unexpected(PlanError::ProtocolError);
        }
        const auto capacity = rpc_capacity(node.memory_limit_bytes, compute->second.rpc_bytes, settings);
        if (capacity && *capacity >= memory->cheapest_layer) {
            devices.push_back({.id = node.node_id, .capacity = *capacity});
        }
    }

    const Bytes limit = nodes.initiator_memory_limit_bytes;
    const auto cpu_budget =
        remaining(limit, {settings.initiator_swarm_bytes, settings.initiator_engine_base_bytes,
                          compute->second.initiator_bytes, settings.initiator_page_cache_bytes, safety_margin(limit)});
    if (!cpu_budget || *cpu_budget < memory->pinned || devices.size() > layer_count) {
        return tl::unexpected(PlanError::InsufficientMemory);
    }
    const auto layout = partition(*memory, *cpu_budget - memory->pinned, devices);
    if (!layout) {
        return tl::unexpected(PlanError::InsufficientMemory);
    }

    Placement result;
    result.n_layers_total = static_cast<std::uint16_t>(layer_count);
    result.cpu_layers = static_cast<std::uint16_t>(layout->cpu_layers);
    result.n_gpu_layers = static_cast<std::uint16_t>(layer_count - layout->cpu_layers);
    result.main_gpu = static_cast<std::uint16_t>(layout->main_gpu);
    result.initiator_budget_bytes = *cpu_budget - block_memory(model, 0, layout->cpu_layers).kv_bytes;
    result.pinned_bytes = memory->pinned;
    result.rpc.reserve(devices.size());
    result.tensor_split.reserve(devices.size());

    auto begin = layout->cpu_layers;
    for (std::size_t i = 0; i < devices.size(); ++i) {
        const auto end = layout->rpc_ends[i];
        const auto bytes = block_memory(model, begin, end);
        const auto layers = static_cast<std::uint16_t>(end - begin);
        const auto output = i == layout->main_gpu ? memory->output : 0;
        result.rpc.push_back({.node_id = devices[i].id,
                              .layers = layers,
                              .weights_bytes = bytes.weight_bytes,
                              .kv_bytes = bytes.kv_bytes,
                              .rpc_mem_mib = rpc_limit_mib(bytes.weight_bytes + bytes.kv_bytes + output,
                                                           compute->second.rpc_bytes, settings)});
        result.tensor_split.push_back(layers);
        begin = end;
    }
    return result;
}

}  // namespace swarm::planner
