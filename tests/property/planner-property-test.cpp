#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <utility>
#include <vector>

#include "planner/planner.hpp"

namespace swarm::planner {
namespace {
using types::Bytes;
using types::ErrorCode;
using types::NodeState;
constexpr Bytes kMiB = Settings::kMiB;
constexpr Bytes kMargin = 512 * kMiB;

struct PinnedWeights {
    Bytes initiator;
    Bytes output;
};

// Keep only the mandatory safety margin to make boundary cases exact in bytes.
Settings minimal_reserves() {
    return {.initiator_swarm_bytes = 0,
            .rpc_swarm_bytes = 0,
            .initiator_engine_base_bytes = 0,
            .rpc_engine_base_bytes = 0,
            .initiator_page_cache_bytes = 0,
            .ubatch = 256,
            .compute_by_ubatch = {{256, {0, 0}}}};
}
RpcNode neighbor(std::uint8_t id, Bytes memory, NodeState state = NodeState::Assigned) {
    return {.node_id = {id}, .memory_limit_bytes = memory, .state = state};
}
ModelProfile uniform_model(std::size_t count) {
    ModelProfile model;
    model.layers.resize(count, {.weight_bytes = 8 * kMiB, .kv_bytes = 2 * kMiB});
    return model;
}
Bytes safety_margin(Bytes limit) {
    // Test inputs in check_placement stay small enough for this independent formula.
    return std::max(kMargin, (limit * 8 + 99) / 100);
}
LayerMemory layer_sum(const ModelProfile& model, std::size_t begin, std::size_t end) {
    LayerMemory sum;
    for (std::size_t i = begin; i < end; ++i) {
        sum.weight_bytes += model.layers[i].weight_bytes;
        sum.kv_bytes += model.layers[i].kv_bytes;
    }
    return sum;
}
void expect_error(const ModelProfile& model, const NodeSet& nodes, const Settings& settings, ErrorCode code) {
    const auto actual = plan(model, nodes, settings);
    ASSERT_FALSE(actual);
    EXPECT_EQ(actual.error().code, code);
}

void check_rpc(const RpcShare& share, const RpcNode& node, Bytes output, const Settings& settings) {
    const auto compute = settings.compute_by_ubatch.at(settings.ubatch).rpc_bytes;
    const Bytes payload = share.weights_bytes + share.kv_bytes + output;
    const Bytes process = static_cast<Bytes>(share.rpc_mem_mib) * kMiB;
    EXPECT_GT(share.layers, 0);
    EXPECT_TRUE(eligible_for_layers(node.state));
    EXPECT_GE(process, payload + compute + 256 * kMiB);
    EXPECT_GE(process, payload + compute + settings.rpc_engine_base_bytes);
    EXPECT_LE(payload + compute + settings.rpc_engine_base_bytes + settings.rpc_swarm_bytes +
                  safety_margin(node.memory_limit_bytes),
              node.memory_limit_bytes);
    EXPECT_LE(process + settings.rpc_swarm_bytes + safety_margin(node.memory_limit_bytes) - 256 * kMiB,
              node.memory_limit_bytes);
}

// GoogleTest assertion macros add branches to otherwise straight-line checks.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void check_placement(const ModelProfile& model, const NodeSet& nodes, const Settings& settings,
                     const Placement& placement, PinnedWeights pinned) {
    EXPECT_EQ(placement.main_gpu, 0);
    EXPECT_EQ(placement.n_layers_total, model.layers.size());
    EXPECT_EQ(placement.cpu_layers + placement.n_gpu_layers, model.layers.size());
    EXPECT_EQ(placement.pinned_bytes, pinned.initiator);
    EXPECT_EQ(placement.predicted_tok_s, 0);
    EXPECT_TRUE(placement.work_share.empty());
    ASSERT_EQ(placement.tensor_split.size(), placement.rpc.size());
    if (placement.rpc.empty()) {
        EXPECT_FALSE(placement.output_node_id.has_value());
    } else {
        ASSERT_TRUE(placement.output_node_id.has_value());
        EXPECT_EQ(*placement.output_node_id, placement.rpc.back().node_id);
    }
    ASSERT_LE(placement.cpu_layers, model.layers.size());
    const auto cpu = layer_sum(model, 0, placement.cpu_layers);
    const auto compute = settings.compute_by_ubatch.at(settings.ubatch).initiator_bytes;
    EXPECT_EQ(placement.initiator_budget_bytes + cpu.kv_bytes + compute + settings.initiator_swarm_bytes +
                  settings.initiator_engine_base_bytes + settings.initiator_page_cache_bytes +
                  safety_margin(nodes.initiator_memory_limit_bytes),
              nodes.initiator_memory_limit_bytes);
    EXPECT_LE(cpu.weight_bytes + pinned.initiator, placement.initiator_budget_bytes);

    std::size_t begin = placement.cpu_layers;
    auto node = nodes.rpc.begin();
    for (std::size_t i = 0; i < placement.rpc.size(); ++i) {
        const auto& share = placement.rpc[i];
        // Searching only the remaining suffix also verifies device order and uniqueness.
        node = std::find_if(node, nodes.rpc.end(), [&](const RpcNode& candidate) {
            return candidate.node_id == share.node_id && eligible_for_layers(candidate.state);
        });
        ASSERT_NE(node, nodes.rpc.end());
        const std::size_t end = begin + share.layers;
        ASSERT_LE(end, model.layers.size());
        const auto expected = layer_sum(model, begin, end);
        EXPECT_EQ(share.weights_bytes, expected.weight_bytes);
        EXPECT_EQ(share.kv_bytes, expected.kv_bytes);
        EXPECT_EQ(placement.tensor_split[i], share.layers);
        check_rpc(share, *node, i + 1 == placement.rpc.size() ? pinned.output : 0, settings);
        begin = end;
        ++node;
    }
    EXPECT_EQ(begin, model.layers.size());
}

TEST(PlannerTest, EqualCapacitiesSplitLayersEqually) {
    const auto model = uniform_model(9);
    const NodeSet nodes{.initiator_memory_limit_bytes = kMargin + 30 * kMiB,
                        .rpc = {neighbor(9, kMargin + 30 * kMiB), neighbor(2, kMargin + 30 * kMiB)}};
    const auto settings = minimal_reserves();
    const auto actual = plan(model, nodes, settings);
    ASSERT_TRUE(actual);
    EXPECT_EQ(actual->cpu_layers, 3);
    EXPECT_EQ(actual->tensor_split, (std::vector<std::uint32_t>{3, 3}));
    check_placement(model, nodes, settings, *actual, {.initiator = 0, .output = 0});
}

TEST(PlannerTest, UsesProportionsAndLargestRemainders) {
    const auto model = uniform_model(7);
    const NodeSet nodes{.initiator_memory_limit_bytes = kMargin + 50 * kMiB,
                        .rpc = {neighbor(1, kMargin + 30 * kMiB), neighbor(2, kMargin + 20 * kMiB)}};
    const auto actual = plan(model, nodes, minimal_reserves());
    ASSERT_TRUE(actual);
    // Capacities 5:3:2, quotas 3.5:2.1:1.4; the remaining layer goes to CPU.
    EXPECT_EQ(actual->cpu_layers, 4);
    EXPECT_EQ(actual->tensor_split, (std::vector<std::uint32_t>{2, 1}));
    ASSERT_TRUE(actual->output_node_id.has_value());
    EXPECT_EQ(*actual->output_node_id, nodes.rpc.back().node_id);
}

TEST(PlannerTest, ResolvesEqualRemaindersInDeviceOrder) {
    const NodeSet nodes{.initiator_memory_limit_bytes = kMargin + 30 * kMiB,
                        .rpc = {neighbor(9, kMargin + 30 * kMiB), neighbor(1, kMargin + 30 * kMiB)}};
    const auto actual = plan(uniform_model(4), nodes, minimal_reserves());
    ASSERT_TRUE(actual);
    EXPECT_EQ(actual->cpu_layers, 2);
    EXPECT_EQ(actual->tensor_split, (std::vector<std::uint32_t>{1, 1}));
}

TEST(PlannerTest, GivesEveryEligibleNeighborAtLeastOneLayer) {
    const NodeSet nodes{.initiator_memory_limit_bytes = kMargin + 90 * kMiB,
                        .rpc = {neighbor(9, kMargin + 10 * kMiB), neighbor(1, kMargin + 10 * kMiB)}};
    const auto actual = plan(uniform_model(4), nodes, minimal_reserves());
    ASSERT_TRUE(actual);
    EXPECT_EQ(actual->cpu_layers, 2);
    EXPECT_EQ(actual->tensor_split, (std::vector<std::uint32_t>{1, 1}));
}

TEST(PlannerTest, FiltersUnavailableAndUndersizedRpcNodes) {
    const auto model = uniform_model(4);
    const NodeSet nodes{.initiator_memory_limit_bytes = kMargin + 20 * kMiB,
                        .rpc = {neighbor(5, types::kGib, NodeState::Leaving), neighbor(6, types::kGib, NodeState::Lost),
                                neighbor(7, kMargin + 9 * kMiB), neighbor(8, kMargin + 20 * kMiB)}};
    const auto settings = minimal_reserves();
    const auto actual = plan(model, nodes, settings);
    ASSERT_TRUE(actual);
    ASSERT_EQ(actual->rpc.size(), 1);
    EXPECT_EQ(actual->rpc.front().node_id, nodes.rpc.back().node_id);
    EXPECT_EQ(actual->cpu_layers, 2);
    check_placement(model, nodes, settings, *actual, {.initiator = 0, .output = 0});
}

// FT-1 p.6.1: before the first deployment no node is Assigned yet, so an Idle
// neighbor must still receive layers. Regression guard for the Assigned-only
// filter that made every /start collapse to a CPU-only placement.
TEST(PlannerTest, IdleNeighborParticipatesInFirstPlacement) {
    const auto model = uniform_model(4);
    const NodeSet nodes{.initiator_memory_limit_bytes = kMargin + 20 * kMiB,
                        .rpc = {neighbor(5, kMargin + 20 * kMiB, NodeState::Idle)}};
    const auto settings = minimal_reserves();
    const auto actual = plan(model, nodes, settings);
    ASSERT_TRUE(actual);
    ASSERT_EQ(actual->rpc.size(), 1);
    EXPECT_EQ(actual->rpc.front().node_id, nodes.rpc.front().node_id);
    EXPECT_EQ(actual->cpu_layers + actual->n_gpu_layers, 4);
    EXPECT_GT(actual->rpc.front().layers, 0);
    check_placement(model, nodes, settings, *actual, {.initiator = 0, .output = 0});
}

TEST(PlannerTest, CpuOnlyFitsExactlyAndRejectsOneByteLess) {
    const auto settings = minimal_reserves();
    ModelProfile model;
    model.layers = {{.weight_bytes = 10 * kMiB, .kv_bytes = 7}};
    model.nonblock_tensors = {{"output.weight", 17}};
    const Bytes exact_limit = kMargin + 10 * kMiB + 24;
    NodeSet nodes{.initiator_memory_limit_bytes = exact_limit, .rpc = {}};
    const auto exact = plan(model, nodes, settings);
    ASSERT_TRUE(exact);
    EXPECT_EQ(exact->cpu_layers, 1);
    EXPECT_EQ(exact->n_gpu_layers, 0);
    EXPECT_TRUE(exact->rpc.empty());
    EXPECT_TRUE(exact->tensor_split.empty());
    check_placement(model, nodes, settings, *exact, {.initiator = 17, .output = 17});
    --nodes.initiator_memory_limit_bytes;
    const auto shortfall = plan(model, nodes, settings);
    ASSERT_FALSE(shortfall);
    EXPECT_EQ(shortfall.error().code, ErrorCode::InsufficientMemory);
    EXPECT_EQ(shortfall.error().provided_bytes, exact_limit - 1);
    EXPECT_EQ(shortfall.error().required_bytes, exact_limit);
}

TEST(PlannerTest, ReservesPinnedWeightsAndFullOffloadOutputOnBothCandidates) {
    const auto settings = minimal_reserves();
    auto model = uniform_model(4);
    model.nonblock_tensors = {
        {"token_embd.weight", 3 * kMiB}, {"output.weight", 5 * kMiB}, {"output_norm.weight", 2 * kMiB}};
    const NodeSet nodes{.initiator_memory_limit_bytes = kMargin + 10 * kMiB,
                        .rpc = {neighbor(5, kMargin + 37 * kMiB), neighbor(2, kMargin + 20 * kMiB)}};
    const auto actual = plan(model, nodes, settings);
    ASSERT_TRUE(actual);
    EXPECT_EQ(actual->cpu_layers, 0);
    EXPECT_EQ(actual->main_gpu, 0);
    EXPECT_EQ(actual->tensor_split, (std::vector<std::uint32_t>{3, 1}));
    ASSERT_EQ(actual->rpc.size(), 2);
    EXPECT_EQ(actual->rpc[0].rpc_mem_mib, 286);
    EXPECT_EQ(actual->rpc[1].rpc_mem_mib, 273);
    check_placement(model, nodes, settings, *actual, {.initiator = 10 * kMiB, .output = 7 * kMiB});
}

TEST(PlannerTest, PlacesOutputOnLastRpcDuringPartialOffload) {
    auto model = uniform_model(4);
    model.nonblock_tensors = {{"token_embd.weight", 3 * kMiB}, {"output.weight", 7 * kMiB}};
    const NodeSet nodes{.initiator_memory_limit_bytes = kMargin + 30 * kMiB, .rpc = {neighbor(1, kMargin + 27 * kMiB)}};
    const auto settings = minimal_reserves();
    const auto actual = plan(model, nodes, settings);
    ASSERT_TRUE(actual);
    EXPECT_EQ(actual->cpu_layers, 2);
    ASSERT_EQ(actual->rpc.size(), 1);
    EXPECT_EQ(actual->rpc.front().layers, 2);
    EXPECT_EQ(actual->rpc.front().rpc_mem_mib, 283);
    ASSERT_TRUE(actual->output_node_id.has_value());
    EXPECT_EQ(*actual->output_node_id, nodes.rpc.front().node_id);
    check_placement(model, nodes, settings, *actual, {.initiator = 10 * kMiB, .output = 7 * kMiB});
}

TEST(PlannerTest, FullOffloadKeepsOutputUnitOnLastRpc) {
    auto model = uniform_model(4);
    model.nonblock_tensors = {{"token_embd.weight", 3 * kMiB}, {"output.weight", 7 * kMiB}};
    const NodeSet nodes{.initiator_memory_limit_bytes = kMargin + 10 * kMiB,
                        .rpc = {neighbor(1, kMargin + 50 * kMiB), neighbor(2, kMargin + 50 * kMiB)}};
    const auto settings = minimal_reserves();
    const auto actual = plan(model, nodes, settings);
    ASSERT_TRUE(actual);
    EXPECT_EQ(actual->cpu_layers, 0);
    EXPECT_EQ(actual->n_gpu_layers, 4);
    EXPECT_EQ(actual->tensor_split, (std::vector<std::uint32_t>{2, 2}));
    ASSERT_TRUE(actual->output_node_id.has_value());
    EXPECT_EQ(*actual->output_node_id, nodes.rpc.back().node_id);
    check_placement(model, nodes, settings, *actual, {.initiator = 10 * kMiB, .output = 7 * kMiB});
}

TEST(PlannerTest, ReservesTiedEmbeddingAsOutputForFullOffload) {
    auto model = uniform_model(2);
    model.nonblock_tensors = {{"token_embd.weight", 6 * kMiB}, {"output_norm.weight", 2 * kMiB}};
    const NodeSet nodes{.initiator_memory_limit_bytes = kMargin + 8 * kMiB, .rpc = {neighbor(1, kMargin + 28 * kMiB)}};
    const auto settings = minimal_reserves();
    const auto actual = plan(model, nodes, settings);
    ASSERT_TRUE(actual);
    ASSERT_EQ(actual->rpc.size(), 1);
    EXPECT_EQ(actual->rpc.front().rpc_mem_mib, 284);
    check_placement(model, nodes, settings, *actual, {.initiator = 8 * kMiB, .output = 8 * kMiB});
}

TEST(PlannerTest, RoundsRpcLimitsUpAndIncludesEngineBase) {
    ModelProfile model;
    model.layers = {{.weight_bytes = kMiB + 1, .kv_bytes = 13}};
    const NodeSet nodes{.initiator_memory_limit_bytes = kMargin, .rpc = {neighbor(1, types::kGib)}};
    for (const auto& [base, expected] :
         std::array<std::pair<Bytes, std::uint32_t>, 2>{{{4 * kMiB, 261}, {300 * kMiB, 305}}}) {
        auto settings = minimal_reserves();
        settings.rpc_engine_base_bytes = base;
        settings.compute_by_ubatch.at(settings.ubatch).rpc_bytes = 3 * kMiB;
        const auto actual = plan(model, nodes, settings);
        ASSERT_TRUE(actual);
        ASSERT_EQ(actual->rpc.size(), 1);
        EXPECT_EQ(actual->rpc.front().rpc_mem_mib, expected);
        check_placement(model, nodes, settings, *actual, {.initiator = 0, .output = 0});
    }
}

TEST(PlannerTest, RejectsMoreParticipantsThanLayers) {
    const NodeSet nodes{.initiator_memory_limit_bytes = types::kGib,
                        .rpc = {neighbor(1, types::kGib), neighbor(2, types::kGib)}};
    const auto actual = plan(uniform_model(1), nodes, minimal_reserves());
    ASSERT_FALSE(actual);
    EXPECT_EQ(actual.error().code, ErrorCode::InsufficientMemory);
    EXPECT_EQ(actual.error().provided_bytes, 3 * types::kGib);
    EXPECT_FALSE(actual.error().required_bytes.has_value());
}

TEST(PlannerTest, ReferenceModelNeedsThreeEightGibNodes) {
    const Settings settings;
    ModelProfile model;
    model.layers.resize(48, {.weight_bytes = 278 * kMiB, .kv_bytes = Bytes{1088} * 8192});
    model.nonblock_tensors = {{"token_embd.weight", 190 * kMiB}, {"output.weight", 190 * kMiB}};
    NodeSet nodes{.initiator_memory_limit_bytes = 8 * types::kGib, .rpc = {neighbor(1, 8 * types::kGib)}};
    const auto two = plan(model, nodes, settings);
    ASSERT_FALSE(two);
    EXPECT_EQ(two.error().code, ErrorCode::InsufficientMemory);
    EXPECT_EQ(two.error().provided_bytes, 16 * types::kGib);
    ASSERT_TRUE(two.error().required_bytes.has_value());
    EXPECT_GT(*two.error().required_bytes, two.error().provided_bytes);
    nodes.rpc.push_back(neighbor(2, 8 * types::kGib));
    const auto three = plan(model, nodes, settings);
    ASSERT_TRUE(three);
    check_placement(model, nodes, settings, *three, {.initiator = 380 * kMiB, .output = 190 * kMiB});
}

TEST(PlannerTest, RejectsInvalidProfileSettingsAndDuplicateAssignedIds) {
    auto model = uniform_model(1);
    const NodeSet nodes{.initiator_memory_limit_bytes = types::kGib, .rpc = {}};
    const auto settings = minimal_reserves();
    expect_error(ModelProfile{}, nodes, settings, ErrorCode::ProtocolError);
    model.context_tokens = 0;
    expect_error(model, nodes, settings, ErrorCode::ProtocolError);
    model.context_tokens = 8192;
    auto invalid_settings = settings;
    invalid_settings.ubatch = 0;
    expect_error(model, nodes, invalid_settings, ErrorCode::ProtocolError);
    invalid_settings.ubatch = 999;
    expect_error(model, nodes, invalid_settings, ErrorCode::ProtocolError);
    const NodeSet duplicate{.initiator_memory_limit_bytes = types::kGib,
                            .rpc = {neighbor(1, types::kGib), neighbor(1, types::kGib)}};
    expect_error(model, duplicate, settings, ErrorCode::ProtocolError);
    model.layers.resize(static_cast<std::size_t>(std::numeric_limits<std::uint16_t>::max()) + 1);
    expect_error(model, nodes, settings, ErrorCode::ProtocolError);
}

TEST(PlannerTest, RejectsOverflowInLayerAndPinnedSums) {
    const NodeSet nodes{.initiator_memory_limit_bytes = types::kGib, .rpc = {}};
    const auto settings = minimal_reserves();
    ModelProfile model;
    model.layers = {{.weight_bytes = std::numeric_limits<Bytes>::max(), .kv_bytes = 1}};
    expect_error(model, nodes, settings, ErrorCode::ProtocolError);
    model.layers = {{.weight_bytes = std::numeric_limits<Bytes>::max()}, {.weight_bytes = 1}};
    expect_error(model, nodes, settings, ErrorCode::ProtocolError);
    model.layers = {{.weight_bytes = kMiB}};
    model.nonblock_tensors = {{"token_embd.weight", std::numeric_limits<Bytes>::max()}, {"output.weight", 1}};
    expect_error(model, nodes, settings, ErrorCode::ProtocolError);
}

TEST(PlannerTest, HandlesVeryLargeCapacitiesWithoutQuotaOverflow) {
    ModelProfile model;
    model.layers.resize(7, {.weight_bytes = 1});
    const NodeSet nodes{.initiator_memory_limit_bytes = std::numeric_limits<Bytes>::max(),
                        .rpc = {neighbor(1, types::kGib)}};
    const auto actual = plan(model, nodes, minimal_reserves());
    ASSERT_TRUE(actual);
    EXPECT_EQ(actual->cpu_layers, 6);
    EXPECT_EQ(actual->tensor_split, (std::vector<std::uint32_t>{1}));
    EXPECT_EQ(actual->main_gpu, 0);
}

TEST(PlannerTest, ProfilesQ8AndF16WithExplicitContextPadding) {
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
}

// GoogleTest assertions inside the sample loop contribute to the complexity score.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
TEST(PlannerProperty, SuccessfulPlansPreserveMemoryAndPlacementInvariants) {
    // Fixed seed for reproducible failures, not for security-sensitive randomness.
    // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp)
    std::mt19937 random(0x5EED);
    std::size_t successes = 0;
    std::size_t failures = 0;
    const Settings settings;
    for (unsigned sample = 0; sample < 1000; ++sample) {
        SCOPED_TRACE(sample);
        ModelProfile model;
        model.layers.resize(1 + random() % 16);
        model.nonblock_tensors = {{"token_embd.weight", 3 * kMiB}, {"output.weight", 2 * kMiB}};
        for (auto& layer : model.layers) {
            layer = {.weight_bytes = (1 + random() % 40) * kMiB + random() % 2, .kv_bytes = (random() % 10) * kMiB};
        }
        NodeSet nodes{.initiator_memory_limit_bytes = (1100 + random() % 1200) * kMiB + random() % 2, .rpc = {}};
        const auto count = random() % 5;
        for (std::uint8_t i = 0; i < count; ++i) {
            const auto state = random() % 4 == 0 ? NodeState::Idle : NodeState::Assigned;
            nodes.rpc.push_back(neighbor(i, (600 + random() % 600) * kMiB + random() % 2, state));
        }
        const auto actual = plan(model, nodes, settings);
        EXPECT_EQ(plan(model, nodes, settings), actual);
        if (!actual) {
            ++failures;
            EXPECT_EQ(actual.error().code, ErrorCode::InsufficientMemory);
            continue;
        }
        ++successes;
        check_placement(model, nodes, settings, *actual, {.initiator = 5 * kMiB, .output = 2 * kMiB});
    }
    EXPECT_GT(successes, 100);
    EXPECT_GT(failures, 100);
}
}  // namespace
}  // namespace swarm::planner
