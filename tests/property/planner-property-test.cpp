#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <vector>

#include "planner/planner.hpp"

namespace swarm::planner {
namespace {

using types::Bytes;
using types::NodeState;
constexpr Bytes kMiB = Bytes{1} << 20U;

struct PinnedWeights {
    Bytes initiator;
    Bytes output;
};

RpcNode neighbor(std::uint8_t id, Bytes memory, NodeState state = NodeState::Assigned) {
    return {.node_id = {id}, .memory_limit_bytes = memory, .state = state};
}

Settings small_reserves() {
    return {.initiator_swarm_bytes = 3 * kMiB,
            .rpc_swarm_bytes = 2 * kMiB,
            .initiator_engine_base_bytes = 8 * kMiB,
            .rpc_engine_base_bytes = 4 * kMiB,
            .initiator_page_cache_bytes = 17 * kMiB,
            .ubatch = 128,
            .compute_by_ubatch = {{128, {5 * kMiB, 3 * kMiB}}, {256, {7 * kMiB, 6 * kMiB}}}};
}

Bytes margin(Bytes limit) { return std::max(512 * kMiB, (limit * 8 + 99) / 100); }

Bytes cost(const ModelProfile& model, std::size_t begin, std::size_t end) {
    Bytes bytes = 0;
    for (std::size_t i = begin; i < end; ++i) {
        bytes += model.layers[i].weight_bytes + model.layers[i].kv_bytes;
    }
    return bytes;
}

bool fits_rpc(Bytes payload, const RpcNode& node, const Settings& settings) {
    const auto compute = settings.compute_by_ubatch.at(settings.ubatch).rpc_bytes;
    const auto limit = node.memory_limit_bytes;
    const auto safety = margin(limit);
    const auto actual = payload + compute + settings.rpc_engine_base_bytes;
    const auto mib = std::max((payload + compute + kMiB - 1) / kMiB + 256, (actual + kMiB - 1) / kMiB);
    return actual + settings.rpc_swarm_bytes + safety <= limit &&
           mib * kMiB + settings.rpc_swarm_bytes + safety - 256 * kMiB <= limit;
}

std::vector<RpcNode> eligible(const ModelProfile& model, const NodeSet& nodes, const Settings& settings) {
    std::vector<RpcNode> result;
    for (const auto& node : nodes.rpc) {
        if (node.state == NodeState::Assigned && std::ranges::any_of(model.layers, [&](const LayerMemory& layer) {
                return fits_rpc(layer.weight_bytes + layer.kv_bytes, node, settings);
            })) {
            result.push_back(node);
        }
    }
    return result;
}

// Exhaustively enumerate CPU length, main device, and each sequence of nonempty RPC partitions.
std::optional<std::size_t> exhaustive(const ModelProfile& model, const NodeSet& nodes, const Settings& settings,
                                      PinnedWeights pinned, const std::vector<RpcNode>& rpc) {
    const auto layers = model.layers.size();
    const auto cpu_reserved = settings.initiator_swarm_bytes + settings.initiator_engine_base_bytes +
                              settings.initiator_page_cache_bytes +
                              settings.compute_by_ubatch.at(settings.ubatch).initiator_bytes +
                              margin(nodes.initiator_memory_limit_bytes) + pinned.initiator;
    const auto search = [&](const auto& self, std::size_t main, std::size_t device, std::size_t begin) -> bool {
        if (device == rpc.size()) {
            return begin == layers;
        }
        for (std::size_t end = begin + 1; end <= layers; ++end) {
            const auto payload = cost(model, begin, end) + (device == main ? pinned.output : 0);
            if (fits_rpc(payload, rpc[device], settings) && self(self, main, device + 1, end)) {
                return true;
            }
        }
        return false;
    };
    for (std::size_t cpu = layers + 1; cpu-- > 0;) {
        if (cost(model, 0, cpu) + cpu_reserved > nodes.initiator_memory_limit_bytes) {
            continue;
        }
        if (rpc.empty() && cpu == layers) {
            return cpu;
        }
        for (std::size_t main = 0; main < rpc.size(); ++main) {
            if (search(search, main, 0, cpu)) {
                return cpu;
            }
        }
    }
    return std::nullopt;
}

// GoogleTest assertion macros add branches to the clang-tidy complexity score.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void check_placement(const ModelProfile& model, const NodeSet& nodes, const Settings& settings, const Placement& plan,
                     PinnedWeights pinned, const std::vector<RpcNode>& rpc) {
    ASSERT_EQ(plan.rpc.size(), rpc.size());
    ASSERT_EQ(plan.tensor_split.size(), rpc.size());
    ASSERT_LT(plan.main_gpu, std::max<std::size_t>(1, rpc.size()));
    EXPECT_EQ(plan.n_layers_total, model.layers.size());
    EXPECT_EQ(plan.pinned_bytes, pinned.initiator);
    EXPECT_EQ(plan.predicted_tok_s, 0);
    EXPECT_TRUE(plan.work_share.empty());

    auto end = static_cast<std::size_t>(plan.cpu_layers);
    ASSERT_LE(end, model.layers.size());
    Bytes cpu_kv = 0;
    for (std::size_t i = 0; i < end; ++i) {
        cpu_kv += model.layers[i].kv_bytes;
    }
    const auto compute = settings.compute_by_ubatch.at(settings.ubatch);
    const auto limit = nodes.initiator_memory_limit_bytes;
    EXPECT_EQ(plan.initiator_budget_bytes + cpu_kv + compute.initiator_bytes + settings.initiator_swarm_bytes +
                  settings.initiator_engine_base_bytes + settings.initiator_page_cache_bytes + margin(limit),
              limit);
    EXPECT_LE(cost(model, 0, end) - cpu_kv + pinned.initiator, plan.initiator_budget_bytes);

    for (std::size_t i = 0; i < rpc.size(); ++i) {
        const auto& share = plan.rpc[i];
        EXPECT_EQ(share.node_id, rpc[i].node_id);
        ASSERT_GT(share.layers, 0);
        EXPECT_EQ(plan.tensor_split[i], share.layers);
        const auto begin = end;
        end += share.layers;
        ASSERT_LE(end, model.layers.size());
        Bytes weights = 0;
        Bytes kv = 0;
        for (std::size_t layer = begin; layer < end; ++layer) {
            weights += model.layers[layer].weight_bytes;
            kv += model.layers[layer].kv_bytes;
        }
        EXPECT_EQ(share.weights_bytes, weights);
        EXPECT_EQ(share.kv_bytes, kv);
        const auto payload = weights + kv + (i == plan.main_gpu ? pinned.output : 0);
        EXPECT_TRUE(fits_rpc(payload, rpc[i], settings));
        const auto rpc_limit = static_cast<Bytes>(share.rpc_mem_mib) * kMiB;
        EXPECT_GE(rpc_limit, payload + compute.rpc_bytes + settings.rpc_engine_base_bytes);
        EXPECT_GE(rpc_limit, payload + compute.rpc_bytes + 256 * kMiB);
        EXPECT_LE(rpc_limit + settings.rpc_swarm_bytes + margin(rpc[i].memory_limit_bytes) - 256 * kMiB,
                  rpc[i].memory_limit_bytes);
    }
    EXPECT_EQ(end, model.layers.size());
    EXPECT_EQ(end - plan.cpu_layers, plan.n_gpu_layers);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
TEST(PlannerProperty, MatchesExhaustiveSearch) {
    // A fixed seed makes a failing sample reproducible.
    // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp)
    std::mt19937 random(0x5EED);
    for (int sample = 0; sample < 2000; ++sample) {
        SCOPED_TRACE(sample);
        auto settings = small_reserves();
        settings.ubatch = random() % 2 == 0 ? 128 : 256;
        settings.rpc_engine_base_bytes *= random() % 2 == 0 ? 1 : 70;
        const Bytes output = (1 + random() % 12) * kMiB;
        const Bytes embedding = (1 + random() % 5) * kMiB;
        const PinnedWeights pinned{.initiator = output + embedding, .output = output};
        ModelProfile model;
        model.nonblock_tensors = {{"output.weight", output}, {"token_embd.weight", embedding}};
        model.layers.resize(1 + random() % 7);
        for (auto& layer : model.layers) {
            layer = {.weight_bytes = (1 + random() % 25) * kMiB + random() % 2, .kv_bytes = (random() % 5) * kMiB};
        }
        NodeSet nodes{.initiator_memory_limit_bytes = (520 + random() % 150) * kMiB + random() % 2, .rpc = {}};
        const auto node_count = random() % 5;
        for (std::uint8_t i = 0; i < node_count; ++i) {
            const auto state = random() % 5 == 0 ? NodeState::Lost : NodeState::Assigned;
            nodes.rpc.push_back(neighbor(i, settings.rpc_engine_base_bytes + (512 + random() % 60) * kMiB, state));
        }

        const auto rpc = eligible(model, nodes, settings);
        const auto expected = exhaustive(model, nodes, settings, pinned, rpc);
        const auto actual = plan(model, nodes, settings);
        ASSERT_EQ(actual.has_value(), expected.has_value());
        if (!actual) {
            EXPECT_EQ(actual.error(), PlanError::InsufficientMemory);
            continue;
        }
        EXPECT_EQ(actual->cpu_layers, *expected);
        EXPECT_EQ(plan(model, nodes, settings), actual);
        check_placement(model, nodes, settings, *actual, pinned, rpc);
    }
}

TEST(PlannerProperty, ExactCpuBudgetAndOneByteShort) {
    const auto settings = small_reserves();
    ModelProfile model;
    model.layers = {{.weight_bytes = kMiB, .kv_bytes = 13}};
    model.nonblock_tensors = {{"output.weight", 17}};
    NodeSet nodes{.initiator_memory_limit_bytes = (512 + 3 + 8 + 17 + 5 + 1) * kMiB + 30, .rpc = {}};
    const auto exact = plan(model, nodes, settings);
    ASSERT_TRUE(exact);
    EXPECT_EQ(exact->initiator_budget_bytes, kMiB + 17);
    EXPECT_TRUE(exact->rpc.empty());

    --nodes.initiator_memory_limit_bytes;
    const auto shortfall = plan(model, nodes, settings);
    ASSERT_FALSE(shortfall);
    EXPECT_EQ(shortfall.error(), PlanError::InsufficientMemory);
}

TEST(PlannerProperty, ReservesOutputOnCpuAndOnlyOnTheChosenRpcDevice) {
    const auto settings = small_reserves();
    ModelProfile model;
    model.layers = {{.weight_bytes = 10 * kMiB, .kv_bytes = 1}, {.weight_bytes = 11 * kMiB, .kv_bytes = 1}};
    model.nonblock_tensors = {{"token_embd.weight", 6 * kMiB}, {"output_norm.weight", 2 * kMiB}};
    NodeSet nodes{.initiator_memory_limit_bytes = (512 + 3 + 8 + 17 + 5 + 8) * kMiB,
                  .rpc = {neighbor(5, (512 + 2 + 4 + 3 + 11) * kMiB), neighbor(2, (512 + 2 + 4 + 3 + 20) * kMiB)}};
    const auto actual = plan(model, nodes, settings);
    ASSERT_TRUE(actual);
    EXPECT_EQ(actual->main_gpu, 1);
    ASSERT_EQ(actual->rpc.size(), 2);
    EXPECT_EQ(actual->rpc[0].node_id, nodes.rpc[0].node_id);
    EXPECT_EQ(actual->rpc[1].node_id, nodes.rpc[1].node_id);
    EXPECT_EQ(actual->rpc[0].rpc_mem_mib, 270);
    EXPECT_EQ(actual->rpc[1].rpc_mem_mib, 279);
    EXPECT_EQ(actual->pinned_bytes, 8 * kMiB);

    --nodes.initiator_memory_limit_bytes;
    const auto shortfall = plan(model, nodes, settings);
    ASSERT_FALSE(shortfall);
    EXPECT_EQ(shortfall.error(), PlanError::InsufficientMemory);
}

TEST(PlannerProperty, RequiresEachEligibleNeighborEvenWhenTheCpuCanHoldTheModel) {
    const auto settings = small_reserves();
    ModelProfile model;
    model.layers = {{.weight_bytes = kMiB}};
    const NodeSet nodes{.initiator_memory_limit_bytes = types::kGib,
                        .rpc = {neighbor(1, types::kGib), neighbor(2, types::kGib)}};
    const auto actual = plan(model, nodes, settings);
    ASSERT_FALSE(actual);
    EXPECT_EQ(actual.error(), PlanError::InsufficientMemory);
}

TEST(PlannerProperty, ReferenceModelFitsThreeEightGibNodes) {
    const Settings settings;
    constexpr Bytes limit = 8 * types::kGib;
    constexpr Bytes output = 190 * kMiB;
    constexpr PinnedWeights pinned{.initiator = 2 * output, .output = output};
    ModelProfile model;
    model.layers.resize(48, {.weight_bytes = 278 * kMiB, .kv_bytes = Bytes{1088} * 8192});
    model.nonblock_tensors = {{"token_embd.weight", output}, {"output.weight", output}};
    NodeSet nodes{.initiator_memory_limit_bytes = limit, .rpc = {neighbor(1, limit)}};
    const auto two_nodes = plan(model, nodes, settings);
    ASSERT_FALSE(two_nodes);
    EXPECT_EQ(two_nodes.error(), PlanError::InsufficientMemory);

    nodes.rpc.push_back(neighbor(2, limit));
    const auto three_nodes = plan(model, nodes, settings);
    ASSERT_TRUE(three_nodes);
    check_placement(model, nodes, settings, *three_nodes, pinned, nodes.rpc);
}

TEST(PlannerProperty, RejectsOverflowAndDuplicateAssignedIds) {
    const auto settings = small_reserves();
    ModelProfile model;
    model.layers = {{.weight_bytes = std::numeric_limits<Bytes>::max(), .kv_bytes = 1}};
    NodeSet nodes{.initiator_memory_limit_bytes = types::kGib, .rpc = {}};
    auto actual = plan(model, nodes, settings);
    ASSERT_FALSE(actual);
    EXPECT_EQ(actual.error(), PlanError::ProtocolError);

    model.layers = {{.weight_bytes = kMiB}};
    nodes.rpc = {neighbor(1, types::kGib), neighbor(1, types::kGib)};
    actual = plan(model, nodes, settings);
    ASSERT_FALSE(actual);
    EXPECT_EQ(actual.error(), PlanError::ProtocolError);
}

TEST(PlannerProperty, Q8ProfileUsesSeparateKeyAndValueBlocksAndPaddedContext) {
    GgufHeader header;
    header.metadata["general.architecture"].type = 8;
    header.metadata["general.architecture"].text = "qwen3moe";
    header.metadata["qwen3moe.block_count"].integers = {1};
    header.metadata["qwen3moe.attention.head_count"].integers = {8};
    header.metadata["qwen3moe.attention.head_count_kv"].integers = {4};
    header.metadata["qwen3moe.attention.key_length"].integers = {128};
    header.metadata["qwen3moe.attention.value_length"].integers = {64};
    header.tensors.resize(1);
    header.tensors.front().name = "blk.0.weight";
    header.tensors.front().size_bytes = kMiB;

    const auto q8 = build_profile(header, 257, KvCacheType::Q8_0);
    const auto f16 = build_profile(header, 257, KvCacheType::F16);
    EXPECT_EQ(q8.layers.at(0).kv_bytes, (16 + 8) * 34 * 512);
    EXPECT_EQ(f16.layers.at(0).kv_bytes, (128 + 64) * 4 * 2 * 512);
    EXPECT_EQ(build_profile(header, 257).layers.at(0).kv_bytes, (128 + 64) * 4 * 2 * 257);

    const NodeSet nodes{.initiator_memory_limit_bytes = types::kGib, .rpc = {neighbor(1, types::kGib)}};
    const auto actual = plan(q8, nodes, small_reserves());
    ASSERT_TRUE(actual);
    ASSERT_EQ(actual->rpc.size(), 1);
    EXPECT_EQ(actual->rpc.front().kv_bytes, q8.layers.front().kv_bytes);
}

}  // namespace
}  // namespace swarm::planner
