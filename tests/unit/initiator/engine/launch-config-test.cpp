#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "engine/launch_config.hpp"

namespace swarm::initiator::engine {
namespace {

LaunchConfig distributed_config() {
    LaunchConfig config;
    config.model_path = "/models/qwen3-30b-a3b-q3_k_m.gguf";
    config.rpc_endpoints = {"192.168.1.51:50052", "192.168.1.52:50052"};
    config.tensor_split = {15, 15};
    config.n_gpu_layers = 30;
    config.main_gpu = 0;
    config.threads = 8;
    config.metrics = true;
    return config;
}

// Exact reference from Architecture v0.6 §14.1 (pinned revision >= b12658).
std::vector<std::string> expected_distributed() {
    return {
        "/usr/local/bin/llama-server",
        "-m",
        "/models/qwen3-30b-a3b-q3_k_m.gguf",
        "--rpc",
        "192.168.1.51:50052,192.168.1.52:50052",
        "--split-mode",
        "layer",
        "--tensor-split",
        "15,16",
        "-ngl",
        "31",
        "--main-gpu",
        "0",
        "-lm",
        "none",
        "-lzm",
        "off",
        "-c",
        "8192",
        "-np",
        "1",
        "-b",
        "512",
        "-ub",
        "256",
        "--no-context-shift",
        "-fa",
        "on",
        "--cache-type-k",
        "q8_0",
        "--cache-type-v",
        "q8_0",
        "-fit",
        "off",
        "--cache-ram",
        "0",
        "--poll",
        "0",
        "--no-op-offload",
        "--no-repack",
        "--threads",
        "8",
        "--host",
        "127.0.0.1",
        "--port",
        "8081",
        "--no-slots",
        "--metrics",
        "--reasoning",
        "off",
    };
}

bool contains(const std::vector<std::string>& args, const std::string& flag) {
    return std::find(args.begin(), args.end(), flag) != args.end();
}

TEST(LaunchConfig, DistributedCaseMatchesArchitectureReference) {
    const auto args = build_args(distributed_config(), "/usr/local/bin/llama-server");
    EXPECT_EQ(args, expected_distributed());
}

TEST(LaunchConfig, CpuOnlyOmitsRpcFlags) {
    LaunchConfig config;
    config.model_path = "/models/model.gguf";
    config.n_gpu_layers = 0;

    const auto args = build_args(config, "/usr/local/bin/llama-server");

    EXPECT_EQ(args[0], "/usr/local/bin/llama-server");
    EXPECT_EQ(args[1], "-m");
    EXPECT_EQ(args[2], "/models/model.gguf");
    EXPECT_EQ(args[3], "--split-mode");
    EXPECT_EQ(args[4], "layer");

    EXPECT_FALSE(contains(args, "--rpc"));
    EXPECT_FALSE(contains(args, "--tensor-split"));
    EXPECT_FALSE(contains(args, "--main-gpu"));
    EXPECT_TRUE(contains(args, "-ngl"));
}

TEST(LaunchConfig, ThreadsOptionalNotEmittedWhenNullopt) {
    LaunchConfig config;
    config.model_path = "/m.gguf";

    const auto args = build_args(config, "llama-server");
    EXPECT_FALSE(contains(args, "--threads"));
}

TEST(LaunchConfig, ThreadsBatchOptionalNotEmittedWhenNullopt) {
    LaunchConfig config;
    config.model_path = "/m.gguf";

    const auto args = build_args(config, "llama-server");
    EXPECT_FALSE(contains(args, "--threads-batch"));
}

TEST(LaunchConfig, ThreadsBatchOptionalEmittedWhenSet) {
    LaunchConfig config;
    config.model_path = "/m.gguf";
    config.threads_batch = 4;

    const auto args = build_args(config, "llama-server");
    const auto it = std::find(args.begin(), args.end(), "--threads-batch");
    ASSERT_NE(it, args.end());
    EXPECT_EQ(*(it + 1), "4");
}

TEST(LaunchConfig, LoadModeDefaultIsNoneAndReplacesOldFlags) {
    LaunchConfig config;
    config.model_path = "/m.gguf";

    const auto args = build_args(config, "llama-server");
    const auto it = std::find(args.begin(), args.end(), "-lm");
    ASSERT_NE(it, args.end());
    EXPECT_EQ(*(it + 1), "none");
    // Old spelling is gone: --no-mmap/--mlock are replaced by -lm on the pin.
    EXPECT_FALSE(contains(args, "--no-mmap"));
    EXPECT_FALSE(contains(args, "--mlock"));
}

TEST(LaunchConfig, LoadModeMlock) {
    LaunchConfig config;
    config.model_path = "/m.gguf";
    config.load_mode = LoadMode::Mlock;

    const auto args = build_args(config, "llama-server");
    const auto it = std::find(args.begin(), args.end(), "-lm");
    ASSERT_NE(it, args.end());
    EXPECT_EQ(*(it + 1), "mlock");
    EXPECT_FALSE(contains(args, "--mlock"));
    EXPECT_FALSE(contains(args, "--no-mmap"));
}

TEST(LaunchConfig, LoadModeMmapForBaselineMeasurement) {
    LaunchConfig config;
    config.model_path = "/m.gguf";
    config.load_mode = LoadMode::Mmap;

    const auto args = build_args(config, "llama-server");
    const auto it = std::find(args.begin(), args.end(), "-lm");
    ASSERT_NE(it, args.end());
    EXPECT_EQ(*(it + 1), "mmap");
}

TEST(LaunchConfig, LazyModeDefaultIsOffAndCanBeEnabled) {
    LaunchConfig config;
    config.model_path = "/m.gguf";

    {
        const auto args = build_args(config, "llama-server");
        const auto it = std::find(args.begin(), args.end(), "-lzm");
        ASSERT_NE(it, args.end());
        EXPECT_EQ(*(it + 1), "off");
    }

    config.lazy = true;
    {
        const auto args = build_args(config, "llama-server");
        const auto it = std::find(args.begin(), args.end(), "-lzm");
        ASSERT_NE(it, args.end());
        EXPECT_EQ(*(it + 1), "on");
    }
}

TEST(LaunchConfig, FitDefaultIsOffAndCanBeOmitted) {
    LaunchConfig config;
    config.model_path = "/m.gguf";

    {
        const auto args = build_args(config, "llama-server");
        const auto it = std::find(args.begin(), args.end(), "-fit");
        ASSERT_NE(it, args.end());
        EXPECT_EQ(*(it + 1), "off");
    }

    config.fit = std::nullopt;
    {
        const auto args = build_args(config, "llama-server");
        EXPECT_FALSE(contains(args, "-fit"));
    }
}

TEST(LaunchConfig, CacheRamDefaultIsZeroAndCanBeOmitted) {
    LaunchConfig config;
    config.model_path = "/m.gguf";

    {
        const auto args = build_args(config, "llama-server");
        const auto it = std::find(args.begin(), args.end(), "--cache-ram");
        ASSERT_NE(it, args.end());
        EXPECT_EQ(*(it + 1), "0");
    }

    config.cache_ram = std::nullopt;
    {
        const auto args = build_args(config, "llama-server");
        EXPECT_FALSE(contains(args, "--cache-ram"));
    }
}

TEST(LaunchConfig, PollDefaultIsZeroAndCanBeChanged) {
    LaunchConfig config;
    config.model_path = "/m.gguf";

    {
        const auto args = build_args(config, "llama-server");
        const auto it = std::find(args.begin(), args.end(), "--poll");
        ASSERT_NE(it, args.end());
        EXPECT_EQ(*(it + 1), "0");
    }

    config.poll = 50;
    {
        const auto args = build_args(config, "llama-server");
        const auto it = std::find(args.begin(), args.end(), "--poll");
        ASSERT_NE(it, args.end());
        EXPECT_EQ(*(it + 1), "50");
    }
}

TEST(LaunchConfig, NoOpOffloadAndNoRepackDefaultOnAndCanBeDisabled) {
    LaunchConfig config;
    config.model_path = "/m.gguf";

    {
        const auto args = build_args(config, "llama-server");
        EXPECT_TRUE(contains(args, "--no-op-offload"));
        EXPECT_TRUE(contains(args, "--no-repack"));
    }

    config.no_op_offload = false;
    config.no_repack = false;
    {
        const auto args = build_args(config, "llama-server");
        EXPECT_FALSE(contains(args, "--no-op-offload"));
        EXPECT_FALSE(contains(args, "--no-repack"));
    }
}

TEST(LaunchConfig, PropsNotEmittedByDefault) {
    LaunchConfig config;
    config.model_path = "/m.gguf";

    {
        const auto args = build_args(config, "llama-server");
        EXPECT_FALSE(contains(args, "--props"));
    }

    // Enable only if the pinned revision gates /apply-template behind --props.
    config.props = true;
    {
        const auto args = build_args(config, "llama-server");
        EXPECT_TRUE(contains(args, "--props"));
    }
}

TEST(LaunchConfig, MetricsOptional) {
    LaunchConfig config;
    config.model_path = "/m.gguf";

    {
        const auto args = build_args(config, "llama-server");
        EXPECT_FALSE(contains(args, "--metrics"));
    }

    config.metrics = true;
    {
        const auto args = build_args(config, "llama-server");
        EXPECT_TRUE(contains(args, "--metrics"));
    }
}

TEST(LaunchConfig, ReasoningDefaultIsOffAndCanBeDisabled) {
    LaunchConfig config;
    config.model_path = "/m.gguf";

    {
        const auto args = build_args(config, "llama-server");
        const auto it = std::find(args.begin(), args.end(), "--reasoning");
        ASSERT_NE(it, args.end());
        EXPECT_EQ(*(it + 1), "off");
    }

    config.reasoning = std::nullopt;
    {
        const auto args = build_args(config, "llama-server");
        EXPECT_FALSE(contains(args, "--reasoning"));
    }
}

TEST(LaunchConfig, KvCacheF16) {
    LaunchConfig config;
    config.model_path = "/m.gguf";
    config.kv_cache_type = KvCacheType::F16;

    const auto args = build_args(config, "llama-server");
    const auto it_k = std::find(args.begin(), args.end(), "--cache-type-k");
    const auto it_v = std::find(args.begin(), args.end(), "--cache-type-v");
    ASSERT_NE(it_k, args.end());
    ASSERT_NE(it_v, args.end());
    EXPECT_EQ(*(it_k + 1), "f16");
    EXPECT_EQ(*(it_v + 1), "f16");
}

TEST(LaunchConfig, NoContextShiftOptional) {
    LaunchConfig config;
    config.model_path = "/m.gguf";

    {
        const auto args = build_args(config, "llama-server");
        EXPECT_TRUE(contains(args, "--no-context-shift"));
    }

    config.no_context_shift = false;
    {
        const auto args = build_args(config, "llama-server");
        EXPECT_FALSE(contains(args, "--no-context-shift"));
    }
}

TEST(LaunchConfig, FlashAttentionOptional) {
    LaunchConfig config;
    config.model_path = "/m.gguf";

    {
        const auto args = build_args(config, "llama-server");
        const auto it = std::find(args.begin(), args.end(), "-fa");
        ASSERT_NE(it, args.end());
        EXPECT_EQ(*(it + 1), "on");
    }

    config.flash_attention = false;
    {
        const auto args = build_args(config, "llama-server");
        EXPECT_FALSE(contains(args, "-fa"));
    }
}

TEST(LaunchConfig, PlacementDiagnosticsAddsLogVerbosityFive) {
    LaunchConfig config;
    config.model_path = "/m.gguf";

    {
        const auto args = build_args(config, "llama-server");
        EXPECT_FALSE(contains(args, "-lv"));
        EXPECT_FALSE(contains(args, "--log-verbosity"));
    }

    config.placement_diagnostics = true;
    config.expected_layers = 48;
    {
        const auto args = build_args(config, "llama-server");
        const auto it = std::find(args.begin(), args.end(), "-lv");
        ASSERT_NE(it, args.end());
        ASSERT_NE(it + 1, args.end());
        EXPECT_EQ(*(it + 1), "5");
    }
}

}  // namespace
}  // namespace swarm::initiator::engine