#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "planner/planner.hpp"

namespace swarm::planner {
namespace {

using types::Bytes;
constexpr Bytes kMiB = Settings::kMiB;

GgufHeader read_fixture() { return read_gguf_header(std::filesystem::path{PLANNER_GGUF_DIR} / "two_layers.gguf"); }

TEST(PlannerPrediction, SupportsQ3KMWeightsWithQ8Cache) {
    const auto header = read_fixture();
    ASSERT_EQ(header.metadata.at("general.file_type").integers.at(0), 12U);
    constexpr std::uint32_t q3_k = 11;
    EXPECT_TRUE(std::ranges::any_of(header.tensors, [](const TensorInfo& tensor) { return tensor.type == q3_k; }));
    const auto model = build_profile(header, 8192, KvCacheType::Q8_0);
    ASSERT_EQ(model.layers.size(), 2U);
    for (const auto& layer : model.layers) {
        // K and V each have 4 heads of 128 elements, 34 bytes per 32 elements.
        EXPECT_EQ(layer.kv_bytes, 2ULL * 4 * 128 / 32 * 34 * 8192);
    }
}

TEST(PlannerPrediction, ReadsLayerAndVocabularySizesFromGguf) {
    const auto header = read_fixture();
    const auto model = build_profile(header);
    const auto profile = build_prediction_profile(header, model);
    EXPECT_EQ(profile.active_weights_by_layer, (std::vector<Bytes>{176, 252}));
    EXPECT_EQ(profile.logits_bytes, 16);
}

TEST(PlannerPrediction, InfersVocabularyFromTiedOrSeparateOutputWeights) {
    auto header = read_gguf_header(std::filesystem::path{PLANNER_GGUF_DIR} / "with_pinned.gguf");
    header.metadata.erase("tokenizer.ggml.tokens");
    const auto tied = build_prediction_profile(header, build_profile(header));
    EXPECT_EQ(tied.logits_bytes, 16);
    header.tensors.push_back({.name = "output.weight", .shape = {32, 6}, .size_bytes = 768});
    const auto separate = build_prediction_profile(header, build_profile(header));
    EXPECT_EQ(separate.logits_bytes, 24);
}

TEST(PlannerPrediction, ScalesOnlyRoutedExpertsAndKeepsQuantizedSizes) {
    auto header = read_fixture();
    // This test adds four synthetic experts, two of which run per token.
    header.metadata.at("qwen3moe.expert_count").integers = {4};
    header.metadata.at("qwen3moe.expert_used_count").integers = {2};
    header.tensors.push_back({.name = "blk.0.ffn_gate_inp.weight", .shape = {32, 4}, .size_bytes = 512});
    header.tensors.push_back({.name = "blk.0.ffn_gate_exps.weight", .shape = {32, 2, 4}, .type = 8, .size_bytes = 272});
    header.tensors.push_back({.name = "blk.0.ffn_up_exps.weight", .shape = {32, 2, 4}, .type = 8, .size_bytes = 272});
    header.tensors.push_back({.name = "blk.1.ffn_down_exps.weight", .shape = {2, 32, 4}, .size_bytes = 1024});
    header.tensors.push_back({.name = "blk.1.ffn_down_shexp.weight", .shape = {2, 32}, .size_bytes = 256});
    const auto model = build_profile(header);
    Settings settings;
    settings.prediction = build_prediction_profile(header, model);
    EXPECT_EQ(settings.prediction->active_weights_by_layer, (std::vector<Bytes>{960, 1020}));
    EXPECT_EQ(model.layers[0].weight_bytes, 1232);
    EXPECT_EQ(model.layers[1].weight_bytes, 1532);
    const NodeSet nodes{.initiator_memory_limit_bytes = 4 * types::kGib, .rpc = {}, .initiator_mem_bw_Bps = 198000};
    const auto actual = plan(model, nodes, settings);
    ASSERT_TRUE(actual);
    EXPECT_DOUBLE_EQ(actual->predicted_tok_s, 100.0);
}

TEST(PlannerPrediction, DenseBlocksKeepAllTheirWeights) {
    auto header = read_fixture();
    header.metadata.at("general.architecture").text = "qwen3";
    for (const auto& key : {"block_count", "embedding_length", "attention.head_count", "attention.head_count_kv",
                            "attention.key_length", "attention.value_length"}) {
        header.metadata[std::string{"qwen3."} + key] = header.metadata.at(std::string{"qwen3moe."} + key);
    }
    const auto model = build_profile(header);
    const auto profile = build_prediction_profile(header, model);
    EXPECT_EQ(profile.active_weights_by_layer, (std::vector<Bytes>{176, 252}));
}

TEST(PlannerPrediction, RejectsInvalidExpertCountsAndShapes) {
    auto header = read_fixture();
    const auto model = build_profile(header);
    auto& used = header.metadata.at("qwen3moe.expert_used_count");
    used.integers = {129};
    EXPECT_THROW((void)build_prediction_profile(header, model), std::invalid_argument);
    used.integers = {0};
    EXPECT_THROW((void)build_prediction_profile(header, model), std::invalid_argument);
    used.integers = {8};
    header.tensors.push_back({.name = "blk.1.ffn_gate_exps.weight", .shape = {2, 8, 3}, .size_bytes = 192});
    const auto bad_shape = build_profile(header);
    EXPECT_THROW((void)build_prediction_profile(header, bad_shape), std::invalid_argument);
    header.metadata.erase("qwen3moe.expert_used_count");
    EXPECT_THROW((void)build_prediction_profile(header, model), std::invalid_argument);
}

TEST(PlannerPrediction, RejectsMismatchedProfilesAndVocabularyOverflow) {
    auto header = read_fixture();
    const auto model = build_profile(header);
    header.tensors.front().size_bytes += 1;
    EXPECT_THROW((void)build_prediction_profile(header, model), std::invalid_argument);
    header.tensors.front().size_bytes -= 1;
    header.metadata.at("tokenizer.ggml.tokens").count = std::numeric_limits<Bytes>::max();
    EXPECT_THROW((void)build_prediction_profile(header, model), std::invalid_argument);
}

TEST(PlannerPrediction, CpuOnlyReadsActiveWeightsInsteadOfAllResidentWeights) {
    ModelProfile model;
    model.layers = {{.weight_bytes = 272 * kMiB}};
    const NodeSet nodes{
        .initiator_memory_limit_bytes = 4 * types::kGib, .rpc = {}, .initiator_mem_bw_Bps = 3200 * kMiB};
    Settings settings;
    settings.prediction = PredictionProfile{{32 * kMiB}};
    const auto actual = plan(model, nodes, settings);
    ASSERT_TRUE(actual);
    EXPECT_DOUBLE_EQ(actual->predicted_tok_s, 100.0);
    EXPECT_EQ(actual->work_share, (std::vector<double>{1.0}));
}

RpcNode assigned_node(std::uint8_t id) {
    return {.node_id = {id},
            .memory_limit_bytes = 4 * types::kGib,
            .state = types::NodeState::Assigned,
            .bandwidth_Bps = 200'000'000,
            .rtt_us = 1000,
            .mem_bw_Bps = 400 * kMiB};
}

ModelProfile make_model(std::size_t count) {
    ModelProfile model;
    model.layers.resize(count, {.weight_bytes = 8 * kMiB, .kv_bytes = 2 * kMiB});
    return model;
}

TEST(PlannerPrediction, SeparatesTransportFromNormalizedComputeTimes) {
    const auto model = make_model(2);
    const NodeSet nodes{
        .initiator_memory_limit_bytes = 4 * types::kGib, .rpc = {assigned_node(1)}, .initiator_mem_bw_Bps = 800 * kMiB};
    Settings settings;
    settings.prediction = PredictionProfile{{8 * kMiB, 8 * kMiB}, 607744};
    const auto actual = plan(model, nodes, settings);
    ASSERT_TRUE(actual);
    ASSERT_EQ(actual->cpu_layers, 1);
    // 10 ms CPU, 20 ms RPC, two 1 ms round trips. Output layer is on the RPC.
    EXPECT_DOUBLE_EQ(actual->predicted_tok_s, 1.0 / (0.032 + 607744.0 / 200'000'000));
    ASSERT_EQ(actual->work_share.size(), 2);
    EXPECT_NEAR(actual->work_share[0], 1.0 / 3, 1e-12);
    EXPECT_NEAR(actual->work_share[1], 2.0 / 3, 1e-12);
}

TEST(PlannerPrediction, UsesLayerOrderAndOnlyParticipatingNeighbors) {
    const auto model = make_model(3);
    // A lost node must not participate despite having enough memory. Idle is
    // deliberately not used here: since v0.6 an idle node is placement-eligible.
    auto unavailable = assigned_node(1);
    unavailable.state = types::NodeState::Lost;
    unavailable.mem_bw_Bps = 0;
    auto small = assigned_node(2);
    small.memory_limit_bytes = 1;
    auto last = assigned_node(3);
    last.rtt_us = 3000;
    const NodeSet nodes{.initiator_memory_limit_bytes = 4 * types::kGib,
                        .rpc = {unavailable, assigned_node(4), small, last},
                        .initiator_mem_bw_Bps = 400 * kMiB};
    Settings settings;
    settings.rpc_passes = 3;
    settings.prediction = PredictionProfile{{4 * kMiB, 2 * kMiB, 8 * kMiB}, 607744};
    const auto actual = plan(model, nodes, settings);
    ASSERT_TRUE(actual);
    ASSERT_EQ(actual->rpc.size(), 2);
    EXPECT_EQ(actual->rpc[0].node_id, nodes.rpc[1].node_id);
    EXPECT_EQ(actual->rpc[1].node_id, last.node_id);
    EXPECT_NEAR(actual->predicted_tok_s, 1.0 / (0.035 + 3 * 0.004 + 607744.0 / 200'000'000), 1e-12);
    ASSERT_EQ(actual->work_share.size(), 3);
    EXPECT_NEAR(actual->work_share[0], 2.0 / 7, 1e-12);
    EXPECT_NEAR(actual->work_share[1], 1.0 / 7, 1e-12);
    EXPECT_NEAR(actual->work_share[2], 4.0 / 7, 1e-12);
}

TEST(PlannerPrediction, ChargesOutputOnLastRpc) {
    auto model = make_model(2);
    model.nonblock_tensors = {
        {"token_embd.weight", 20 * kMiB}, {"output.weight", 3 * kMiB}, {"output_norm.weight", kMiB}};
    const NodeSet nodes{
        .initiator_memory_limit_bytes = 4 * types::kGib, .rpc = {assigned_node(1)}, .initiator_mem_bw_Bps = 400 * kMiB};
    Settings settings;
    settings.prediction = PredictionProfile{{8 * kMiB, 8 * kMiB}, 400'000};
    const auto actual = plan(model, nodes, settings);
    ASSERT_TRUE(actual);
    ASSERT_EQ(actual->cpu_layers, 1);
    EXPECT_NEAR(actual->predicted_tok_s, 1.0 / 0.054, 1e-12);
    ASSERT_EQ(actual->work_share.size(), 2);
    EXPECT_NEAR(actual->work_share[0], 0.4, 1e-12);
    EXPECT_NEAR(actual->work_share[1], 0.6, 1e-12);
}

Bytes initiator_reserves() {
    const Settings settings;
    constexpr Bytes margin = 512 * kMiB;
    return settings.initiator_swarm_bytes + settings.initiator_engine_base_bytes + settings.initiator_page_cache_bytes +
           settings.compute_by_ubatch.at(settings.ubatch).initiator_bytes + margin;
}

TEST(PlannerPrediction, FullOffloadTransfersLogitsFromLastRpc) {
    auto model = make_model(2);
    model.nonblock_tensors = {{"token_embd.weight", 4 * kMiB}};
    auto second = assigned_node(2);
    second.bandwidth_Bps = 1;
    NodeSet nodes{.initiator_memory_limit_bytes = initiator_reserves() + 4 * kMiB, .rpc = {assigned_node(1), second}};
    Settings settings;
    settings.prediction = PredictionProfile{{8 * kMiB, 8 * kMiB}, 607744};
    const auto actual = plan(model, nodes, settings);
    ASSERT_TRUE(actual);
    ASSERT_EQ(actual->cpu_layers, 0);
    ASSERT_EQ(actual->rpc.size(), 2);
    // Tied output weights are read on the last RPC; logits return from it.
    EXPECT_NEAR(actual->predicted_tok_s, 1.0 / (0.054 + 607744.0), 1e-12);
    ASSERT_EQ(actual->work_share.size(), 3);
    EXPECT_DOUBLE_EQ(actual->work_share[0], 0.0);
    EXPECT_NEAR(actual->work_share[1], 0.4, 1e-12);
    EXPECT_NEAR(actual->work_share[2], 0.6, 1e-12);

    nodes.rpc.back().bandwidth_Bps = 0;
    const auto initial = plan(model, nodes, settings);
    ASSERT_TRUE(initial);
    EXPECT_NEAR(initial->predicted_tok_s, 1.0 / (0.054 + 607744.0 / 100'000'000), 1e-12);
    EXPECT_EQ(initial->work_share, actual->work_share);
}

TEST(PlannerPrediction, MissingMeasurementsKeepTheMemoryPlan) {
    const auto model = make_model(2);
    NodeSet nodes{
        .initiator_memory_limit_bytes = 4 * types::kGib, .rpc = {assigned_node(1)}, .initiator_mem_bw_Bps = 800 * kMiB};
    Settings settings;
    const auto baseline = plan(model, nodes, settings);
    ASSERT_TRUE(baseline);
    settings.prediction = PredictionProfile{{8 * kMiB, 8 * kMiB}};
    nodes.rpc.front().mem_bw_Bps = 0;
    EXPECT_EQ(plan(model, nodes, settings), baseline);
    nodes.rpc.front().mem_bw_Bps = 400 * kMiB;
    nodes.initiator_mem_bw_Bps = 0;
    EXPECT_EQ(plan(model, nodes, settings), baseline);
    nodes.initiator_memory_limit_bytes = initiator_reserves();
    const auto no_vocab = plan(model, nodes, settings);
    ASSERT_TRUE(no_vocab);
    EXPECT_EQ(no_vocab->cpu_layers, 0);
    EXPECT_DOUBLE_EQ(no_vocab->predicted_tok_s, 0);
    EXPECT_TRUE(no_vocab->work_share.empty());
}

TEST(PlannerPrediction, RejectsInconsistentInputs) {
    const auto model = make_model(1);
    const NodeSet nodes{.initiator_memory_limit_bytes = 4 * types::kGib, .rpc = {}};
    Settings settings;
    const auto expect_invalid = [&] {
        const auto actual = plan(model, nodes, settings);
        ASSERT_FALSE(actual);
        EXPECT_EQ(actual.error().code, types::ErrorCode::ProtocolError);
    };
    settings.prediction = PredictionProfile{};
    expect_invalid();
    settings.prediction = PredictionProfile{{0}};
    expect_invalid();
    settings.prediction = PredictionProfile{{8 * kMiB + 1}};
    expect_invalid();
    settings.prediction = PredictionProfile{{8 * kMiB}};
    settings.rpc_passes = 0;
    expect_invalid();
}

void check_prediction(const ModelProfile& model, const NodeSet& nodes, const PredictionProfile& profile) {
    const auto baseline = plan(model, nodes, Settings{});
    ASSERT_TRUE(baseline);
    Settings settings;
    settings.prediction = profile;
    auto actual = plan(model, nodes, settings);
    ASSERT_TRUE(actual);
    EXPECT_EQ(actual, plan(model, nodes, settings));
    EXPECT_TRUE(std::isfinite(actual->predicted_tok_s));
    EXPECT_GT(actual->predicted_tok_s, 0.0);
    const auto& shares = actual->work_share;
    ASSERT_EQ(shares.size(), actual->rpc.size() + 1);
    for (const auto share : shares) {
        EXPECT_GE(share, 0.0);
        EXPECT_LE(share, 1.0);
    }
    EXPECT_NEAR(std::accumulate(shares.begin(), shares.end(), 0.0), 1.0, 1e-12);
    actual->predicted_tok_s = 0;
    actual->work_share.clear();
    EXPECT_EQ(actual, baseline);
}

TEST(PlannerPrediction, PreservesPlacementForTwoToFourNodes) {
    const auto model = make_model(48);
    const PredictionProfile profile{std::vector<Bytes>(48, 3 * kMiB), 607744};
    for (const auto limit : {4 * types::kGib, 8 * types::kGib, 16 * types::kGib}) {
        NodeSet nodes{.initiator_memory_limit_bytes = limit, .rpc = {}, .initiator_mem_bw_Bps = 12 * types::kGib};
        for (std::uint8_t id = 1; id <= 3; ++id) {
            SCOPED_TRACE(limit);
            SCOPED_TRACE(nodes.rpc.size() + 2);
            auto rpc = assigned_node(id);
            rpc.memory_limit_bytes = limit;
            nodes.rpc.push_back(rpc);
            check_prediction(model, nodes, profile);
        }
    }
}

TEST(PlannerPrediction, NormalizesSharesAcrossHeterogeneousNodes) {
    // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp)
    std::mt19937 random(19856);
    for (unsigned sample = 0; sample < 200; ++sample) {
        SCOPED_TRACE(sample);
        const auto model = make_model(4 + random() % 45);
        PredictionProfile profile;
        profile.logits_bytes = 607744;
        for (const auto& layer : model.layers) {
            profile.active_weights_by_layer.push_back(1 + random() % layer.weight_bytes);
        }
        NodeSet nodes{.initiator_memory_limit_bytes = (sample % 2 == 0 ? initiator_reserves() : 4 * types::kGib),
                      .rpc = {},
                      .initiator_mem_bw_Bps = (1 + random() % 40) * types::kGib};
        const auto neighbors = 1 + random() % 3;
        for (std::uint8_t id = 1; id <= neighbors; ++id) {
            auto rpc = assigned_node(id);
            rpc.memory_limit_bytes = (2 + random() % 15) * types::kGib;
            rpc.mem_bw_Bps = (1 + random() % 40) * types::kGib;
            rpc.rtt_us = random() % 10'000;
            nodes.rpc.push_back(rpc);
        }
        check_prediction(model, nodes, profile);
    }
}

}  // namespace
}  // namespace swarm::planner