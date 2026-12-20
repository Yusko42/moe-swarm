#include "planner/planner.hpp"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <limits>
#include <numeric>
#include <optional>
#include <queue>
#include <set>
#include <utility>
#include <vector>

namespace swarm::planner {
namespace {

using types::Bytes;
using types::ErrorCode;
constexpr Bytes kMiB = Settings::kMiB;
constexpr Bytes kRpcMarginMib = 256;
constexpr Bytes kMaxBytes = std::numeric_limits<Bytes>::max();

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

Bytes capped_sum(Bytes lhs, Bytes rhs) { return lhs + std::min(rhs, kMaxBytes - lhs); }

Bytes capped_product(Bytes value, std::size_t count) {
    return count == 0 ? 0 : (value > kMaxBytes / count ? kMaxBytes : value * count);
}

struct ModelMemory {
    std::vector<Bytes> prefix{0};
    Bytes pinned = 0;
    Bytes output = 0;
    Bytes largest_layer = 0;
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
        memory.largest_layer = std::max(memory.largest_layer, bytes);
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

    // The process allowance uses 256 MiB of the node's safety margin.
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
    const RpcNode* rpc = nullptr;  // Null for the initiator.
    Bytes budget;
    Bytes capacity;  // Number of worst-case layers that fit after pinned weights.
};

struct CapacityPlan {
    Bytes cpu_fixed;
    std::optional<Bytes> cpu_budget;
    Bytes layer_cost;
    Bytes provided;
    Bytes rpc_layers = 0;
    std::vector<Device> devices;
};

std::optional<CapacityPlan> calculate_capacity(const ModelMemory& memory, const NodeSet& nodes,
                                               const Settings& settings, const ComputeReserve& compute) {
    const std::array cpu_reserves{settings.initiator_swarm_bytes, settings.initiator_engine_base_bytes,
                                  compute.initiator_bytes, settings.initiator_page_cache_bytes};
    const Bytes cpu_fixed = std::accumulate(cpu_reserves.begin(), cpu_reserves.end(), Bytes{0}, capped_sum);
    const Bytes limit = nodes.initiator_memory_limit_bytes;
    const auto cpu_budget = remaining(limit, {cpu_fixed, safety_margin(limit)});
    const Bytes cpu_available = remaining(cpu_budget.value_or(0), {memory.pinned}).value_or(0);
    const Bytes layer_cost = std::max<Bytes>(1, memory.largest_layer);
    CapacityPlan result{.cpu_fixed = cpu_fixed,
                        .cpu_budget = cpu_budget,
                        .layer_cost = layer_cost,
                        .provided = limit,
                        .devices = {{.budget = cpu_available, .capacity = cpu_available / layer_cost}}};
    struct Candidate {
        const RpcNode* rpc = nullptr;
        Bytes raw_budget = 0;
    };
    std::vector<Candidate> candidates;

    std::set<types::NodeId> seen;
    for (const auto& node : nodes.rpc) {
        if (!eligible_for_layers(node.state)) {
            continue;
        }
        if (!seen.insert(node.node_id).second) {
            return std::nullopt;
        }
        result.provided = capped_sum(result.provided, node.memory_limit_bytes);
        const Bytes raw_budget = rpc_capacity(node.memory_limit_bytes, compute.rpc_bytes, settings).value_or(0);
        if (raw_budget >= layer_cost) {
            candidates.push_back({.rpc = &node, .raw_budget = raw_budget});
        }
    }

    // The output layer is always offloaded to the last participating RPC
    // device when any GPU offload is used. Drop trailing nodes that cannot
    // hold the output tensors together with at least one repeating block.
    while (!candidates.empty()) {
        const auto last_budget = remaining(candidates.back().raw_budget, {memory.output});
        if (last_budget && *last_budget >= layer_cost) {
            break;
        }
        candidates.pop_back();
    }
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        Bytes budget = candidates[i].raw_budget;
        if (i + 1 == candidates.size()) {
            budget = remaining(budget, {memory.output}).value_or(0);
        }
        const Bytes capacity = budget / layer_cost;
        if (capacity != 0) {
            result.devices.push_back({.rpc = candidates[i].rpc, .budget = budget, .capacity = capacity});
            result.rpc_layers = capped_sum(result.rpc_layers, capacity);
        }
    }
    return result;
}

struct Remainder {
    std::int64_t priority;
    std::size_t device;
};

std::vector<std::size_t> apportion(const std::vector<Device>& devices, std::size_t layer_count) {
    // Scale very large synthetic budgets together so the integer quota products fit in int64_t.
    const Bytes bound = static_cast<Bytes>(std::numeric_limits<std::int64_t>::max()) / layer_count / devices.size();
    const auto max_capacity = std::ranges::max_element(devices, {}, &Device::capacity)->capacity;
    const Bytes scale = std::max<Bytes>(1, ceil_div(max_capacity, bound));
    const auto scaled = [scale](const Device& device) { return ceil_div(device.capacity, scale); };
    const Bytes total = std::accumulate(devices.begin(), devices.end(), Bytes{0},
                                        [&](Bytes sum, const Device& device) { return sum + scaled(device); });
    const auto denominator = static_cast<std::int64_t>(total);

    std::vector<std::size_t> counts;
    counts.reserve(devices.size());
    for (const auto& device : devices) {
        const auto capacity = scaled(device);
        const auto whole = static_cast<std::size_t>(layer_count * capacity / total);
        counts.push_back(capacity == 0 ? 0 : std::max<std::size_t>(1, whole));
    }
    auto assigned = std::accumulate(counts.begin(), counts.end(), std::size_t{0});
    const bool adding = assigned < layer_count;
    const auto lower_priority = [adding](const Remainder& lhs, const Remainder& rhs) {
        if (lhs.priority != rhs.priority) {
            return lhs.priority < rhs.priority;
        }
        return adding ? lhs.device > rhs.device : lhs.device < rhs.device;
    };
    std::priority_queue<Remainder, std::vector<Remainder>, decltype(lower_priority)> queue(lower_priority);
    const auto can_adjust = [&](std::size_t i) { return adding ? counts[i] < scaled(devices[i]) : counts[i] > 1; };
    for (std::size_t i = 0; i < devices.size(); ++i) {
        if (can_adjust(i)) {
            const auto difference = static_cast<std::int64_t>(layer_count * scaled(devices[i])) -
                                    static_cast<std::int64_t>(counts[i] * total);
            queue.push({.priority = adding ? difference : -difference, .device = i});
        }
    }
    while (assigned != layer_count) {
        auto best = queue.top();
        queue.pop();
        if (adding) {
            ++counts[best.device];
            ++assigned;
        } else {
            --counts[best.device];
            --assigned;
        }
        if (can_adjust(best.device)) {
            best.priority -= denominator;
            queue.push(best);
        }
    }
    return counts;
}

bool transfer_layer(const ModelMemory& memory, const std::vector<Device>& devices, std::vector<std::size_t>& offsets,
                    std::size_t from) {
    const auto begin = offsets[from];
    const auto end = offsets[from + 1];
    if (end - begin <= 1) {
        return false;
    }
    if (from != 0 && devices[from - 1].capacity != 0 &&
        memory.prefix[begin + 1] - memory.prefix[offsets[from - 1]] <= devices[from - 1].budget) {
        ++offsets[from];
        return true;
    }
    if (from + 1 < devices.size() &&
        memory.prefix[offsets[from + 2]] - memory.prefix[end - 1] <= devices[from + 1].budget) {
        --offsets[from + 1];
        return true;
    }
    return false;
}

std::optional<std::vector<std::size_t>> partition(const ModelMemory& memory, const std::vector<Device>& devices) {
    const std::size_t layer_count = memory.prefix.size() - 1;
    const auto counts = apportion(devices, layer_count);
    std::vector<std::size_t> offsets(devices.size() + 1);
    std::partial_sum(counts.begin(), counts.end(), offsets.begin() + 1);

    for (std::size_t moves = 0; moves <= layer_count; ++moves) {
        bool fits = true;
        bool moved = false;
        for (std::size_t i = 0; i < devices.size(); ++i) {
            if (memory.prefix[offsets[i + 1]] - memory.prefix[offsets[i]] <= devices[i].budget) {
                continue;
            }
            fits = false;
            if (moves < layer_count && transfer_layer(memory, devices, offsets, i)) {
                moved = true;
                break;
            }
        }
        if (fits) {
            return offsets;
        }
        if (!moved) {
            break;
        }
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

bool valid_prediction(const ModelProfile& model, const Settings& settings) {
    if (!settings.prediction) {
        return true;
    }
    const auto& active = settings.prediction->active_weights_by_layer;
    if (settings.rpc_passes == 0 || active.size() != model.layers.size()) {
        return false;
    }
    for (std::size_t i = 0; i < active.size(); ++i) {
        if (active[i] == 0 || active[i] > model.layers[i].weight_bytes) {
            return false;
        }
    }
    return true;
}

void add_prediction(Placement& placement, const NodeSet& nodes, const Settings& settings,
                    const std::vector<Device>& devices, const std::vector<std::size_t>& offsets, Bytes output) {
    if (!settings.prediction) {
        return;
    }
    const auto& profile = *settings.prediction;
    const std::size_t output_device = placement.rpc.empty() ? 0 : devices.size() - 1;
    double network_seconds = 0;
    if (output_device != 0) {
        if (profile.logits_bytes == 0) {
            return;
        }
        constexpr types::BandwidthBps initial_bandwidth = 100'000'000;
        const auto measured = devices[output_device].rpc->bandwidth_Bps;
        const auto bandwidth = measured == 0 ? initial_bandwidth : measured;
        network_seconds = static_cast<double>(profile.logits_bytes) / static_cast<double>(bandwidth);
    }

    std::vector<double> times;
    times.reserve(devices.size());
    const auto& active = profile.active_weights_by_layer;
    for (std::size_t i = 0; i < devices.size(); ++i) {
        const auto* rpc = devices[i].rpc;
        if (rpc != nullptr) {
            network_seconds += static_cast<double>(settings.rpc_passes) * rpc->rtt_us / 1'000'000.0;
        }
        const auto bandwidth = rpc == nullptr ? nodes.initiator_mem_bw_Bps : rpc->mem_bw_Bps;
        Bytes bytes = i == output_device ? output : 0;
        for (auto layer = offsets[i]; layer < offsets[i + 1]; ++layer) {
            bytes += active[layer];
        }
        if (bytes != 0 && bandwidth == 0) {
            return;
        }
        times.push_back(bytes == 0 ? 0.0 : static_cast<double>(bytes) / static_cast<double>(bandwidth));
    }

    const double compute_seconds = std::accumulate(times.begin(), times.end(), 0.0);
    placement.predicted_tok_s = 1.0 / (compute_seconds + network_seconds);
    // Attribute computation to nodes and leave transport costs in the token latency.
    for (auto& time : times) {
        time /= compute_seconds;
    }
    placement.work_share = std::move(times);
}

Bytes limit_with_safety_margin(Bytes expenses) {
    // Invert M - max(512 MiB, ceil(8% * M)) >= expenses, using 8 / 92 = 2 / 23.
    const Bytes proportional = 2 * (expenses / 23) + ceil_div(2 * (expenses % 23), 23);
    return capped_sum(expenses, std::max(512 * kMiB, proportional));
}

}  // namespace

tl::expected<Placement, PlanError> plan(const ModelProfile& model, const NodeSet& nodes, const Settings& settings) {
    const auto layer_count = model.layers.size();
    const auto compute = settings.compute_by_ubatch.find(settings.ubatch);
    if (layer_count == 0 || layer_count > std::numeric_limits<std::uint16_t>::max() || model.context_tokens == 0 ||
        settings.ubatch == 0 || compute == settings.compute_by_ubatch.end()) {
        return tl::unexpected(PlanError{.code = ErrorCode::ProtocolError});
    }
    const auto memory = model_memory(model);
    if (!memory || !valid_prediction(model, settings)) {
        return tl::unexpected(PlanError{.code = ErrorCode::ProtocolError});
    }
    const auto capacities = calculate_capacity(*memory, nodes, settings, compute->second);
    if (!capacities) {
        return tl::unexpected(PlanError{.code = ErrorCode::ProtocolError});
    }

    const auto& [cpu_fixed, cpu_budget, layer_cost, provided, rpc_layers, devices] = *capacities;
    const auto cpu_layers = devices.front().capacity;
    const std::size_t participants = devices.size() - (cpu_layers == 0 ? 1 : 0);
    const auto error = PlanError{.code = ErrorCode::InsufficientMemory, .provided_bytes = provided};
    if (participants > layer_count) {
        return tl::unexpected(error);
    }
    if (!cpu_budget || *cpu_budget < memory->pinned || capped_sum(rpc_layers, cpu_layers) < layer_count) {
        // Estimate the extra memory needed on the initiator to cover the conservative layer deficit.
        const auto missing = layer_count - std::min<Bytes>(layer_count, rpc_layers);
        const Bytes expenses = capped_sum(capped_sum(cpu_fixed, memory->pinned), capped_product(layer_cost, missing));
        const Bytes required_cpu = limit_with_safety_margin(expenses);
        const Bytes limit = nodes.initiator_memory_limit_bytes;
        auto shortfall = error;
        shortfall.required_bytes = capped_sum(provided, required_cpu > limit ? required_cpu - limit : 0);
        return tl::unexpected(shortfall);
    }
    const auto layout = partition(*memory, devices);
    if (!layout) {
        return tl::unexpected(error);
    }

    Placement result;
    result.n_layers_total = static_cast<std::uint16_t>(layer_count);
    result.cpu_layers = static_cast<std::uint16_t>((*layout)[1]);
    result.n_gpu_layers = static_cast<std::uint16_t>(layer_count - result.cpu_layers);
    result.initiator_budget_bytes = *cpu_budget - block_memory(model, 0, result.cpu_layers).kv_bytes;
    result.pinned_bytes = memory->pinned;
    result.rpc.reserve(devices.size() - 1);
    result.tensor_split.reserve(devices.size() - 1);

    for (std::size_t i = 1; i < devices.size(); ++i) {
        const auto begin = (*layout)[i];
        const auto end = (*layout)[i + 1];
        const auto bytes = block_memory(model, begin, end);
        const auto layers = static_cast<std::uint16_t>(end - begin);
        const auto output = (i + 1 == devices.size()) ? memory->output : 0;
        result.rpc.push_back({.node_id = devices[i].rpc->node_id,
                              .layers = layers,
                              .weights_bytes = bytes.weight_bytes,
                              .kv_bytes = bytes.kv_bytes,
                              .rpc_mem_mib = rpc_limit_mib(bytes.weight_bytes + bytes.kv_bytes + output,
                                                           compute->second.rpc_bytes, settings)});
        result.tensor_split.push_back(layers);
    }
    result.main_gpu = 0;
    if (!result.rpc.empty()) {
        result.output_node_id = result.rpc.back().node_id;
    }
    add_prediction(result, nodes, settings, devices, *layout, memory->output);
    return result;
}

}  // namespace swarm::planner