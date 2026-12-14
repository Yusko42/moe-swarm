#include "log/logger.hpp"

#include <gtest/gtest.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <nlohmann/json.hpp>
#include <regex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace swarm::log {
namespace {
LogContext context() {
    types::Uuid id{};
    id[6] = 0x40;
    id[8] = 0x80;
    return {.swarm_id = id, .node_id = id};
}
LogEvent event(std::string name) {
    LogEvent result{};
    result.event = std::move(name);
    return result;
}
class LogContractTest : public ::testing::Test {
   protected:
    void SetUp() override {
        auto pattern = (std::filesystem::temp_directory_path() / "swarm-log-XXXXXX").string();
        ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
        directory = pattern;
        path = directory / "events.log";
    }
    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
        EXPECT_FALSE(error);
    }
    static std::vector<nlohmann::json> read(const std::filesystem::path& file) {
        std::ifstream input(file);
        input.exceptions(std::ios::badbit);
        std::vector<nlohmann::json> records;
        std::string line;
        while (std::getline(input, line)) records.push_back(nlohmann::json::parse(line));
        return records;
    }
    std::filesystem::path directory;
    std::filesystem::path path;
};

TEST_F(LogContractTest, WritesRequiredFieldsAndUtcMilliseconds) {
    SwarmLogger logger(path, context());
    logger.write(event("node_joined"));
    logger.flush();
    const auto records = read(path);
    ASSERT_EQ(records.size(), 1U);
    const auto& record = records.front();
    EXPECT_EQ(record.size(), 5U);
    EXPECT_EQ(record.at("event"), "node_joined");
    EXPECT_EQ(record.at("swarm_id"), "00000000-0000-4000-8000-000000000000");
    EXPECT_EQ(record.at("node_id"), record.at("swarm_id"));
    EXPECT_TRUE(std::regex_match(record.at("timestamp").get<std::string>(),
                                 std::regex(R"(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z)")));
    const auto& mono = record.at("ts_mono_ns");
    const auto value = mono.is_string() ? std::stoll(mono.get<std::string>()) : mono.get<std::int64_t>();
    EXPECT_GE(value, 0);
    EXPECT_EQ(mono.is_string(), value > ((std::int64_t{1} << 53U) - 1));
}

TEST_F(LogContractTest, WritesEveryOptionalFieldAndLargeCounters) {
    SwarmLogger logger(path, context());
    auto item = event("weights_loaded");
    item.operation_id = context().swarm_id;
    item.request_id = context().node_id;
    item.deployment_id = 7;
    item.attempt = 2;
    item.phase = types::DeployPhase::Verify;
    item.code = types::ErrorCode::PlacementMismatch;
    item.bytes = std::numeric_limits<std::uint64_t>::max();
    item.peak_bytes = 12;
    item.rtt_us = 42;
    item.bandwidth_Bps = std::uint64_t{1} << 54U;
    item.layers = std::vector<types::LayerIndex>{0, 1, 2};
    item.tokens = std::uint64_t{1} << 54U;
    logger.write(item);
    const auto records = read(path);
    ASSERT_EQ(records.size(), 1U);
    const auto& record = records.front();
    EXPECT_EQ(record.size(), 17U);
    EXPECT_EQ(record.at("operation_id"), record.at("swarm_id"));
    EXPECT_EQ(record.at("request_id"), record.at("node_id"));
    EXPECT_EQ(record.at("deployment_id"), 7);
    EXPECT_EQ(record.at("attempt"), 2);
    EXPECT_EQ(record.at("phase"), "verify");
    EXPECT_EQ(record.at("code"), "placement_mismatch");
    EXPECT_EQ(record.at("bytes"), "18446744073709551615");
    EXPECT_EQ(record.at("peak_bytes"), 12);
    EXPECT_EQ(record.at("rtt_us"), 42);
    EXPECT_EQ(record.at("bandwidth_Bps"), "18014398509481984");
    EXPECT_EQ(record.at("tokens"), "18014398509481984");
    EXPECT_EQ(record.at("layers"), nlohmann::json({0, 1, 2}));
}

TEST_F(LogContractTest, LimitsLineWithoutChangingEventName) {
    SwarmLogger logger(path, context());
    auto item = event("placement_checked");
    item.layers = std::vector<types::LayerIndex>(10000, 47);
    logger.write(item);
    const auto records = read(path);
    ASSERT_EQ(records.size(), 1U);
    EXPECT_LE(std::filesystem::file_size(path), 4096U);
    EXPECT_EQ(records.front().at("event"), item.event);
    EXPECT_LT(records.front().at("layers").size(), item.layers->size());
    EXPECT_FALSE(records.front().at("layers").empty());
    EXPECT_EQ(records.front().at("layers").back(), 47);
    EXPECT_THROW(logger.write(event(std::string(8192, 'a'))), std::invalid_argument);
    EXPECT_NO_THROW(logger.write(event("still_usable")));
}

TEST_F(LogContractTest, RejectsInvalidFieldsWithoutWriting) {
    SwarmLogger logger(path, context());
    EXPECT_THROW(logger.write(event("bad\nevent")), std::invalid_argument);
    auto item = event("checked");
    item.attempt = 3;
    EXPECT_THROW(logger.write(item), std::invalid_argument);
    item.attempt = 1;
    item.operation_id = types::Uuid{};
    EXPECT_THROW(logger.write(item), std::invalid_argument);
    EXPECT_TRUE(read(path).empty());
    auto invalid = context();
    invalid.node_id = {};
    EXPECT_THROW(SwarmLogger(directory / "invalid.log", invalid), std::invalid_argument);
}

TEST_F(LogContractTest, PreservesCompletedLinesAndRemovesUnfinishedTailOnReopen) {
    {
        SwarmLogger logger(path, context());
        logger.write(event("first"));
    }
    const auto original = read(path).front();
    {
        std::ofstream output(path, std::ios::app);
        output << R"({"event":"broken)";
    }
    {
        SwarmLogger logger(path, context());
        logger.write(event("third"));
    }
    const auto records = read(path);
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records.front(), original);
    EXPECT_EQ(records.back().at("event"), "third");
    {
        SwarmLogger logger(path, context());
        logger.write(event("fourth"));
    }
    EXPECT_EQ(read(path).size(), 3U);
}

TEST_F(LogContractTest, RepairsFileContainingOnlyIncompleteRecord) {
    {
        std::ofstream output(path);
        output << "{broken";
    }
    {
        SwarmLogger logger(path, context());
        logger.write(event("recovered"));
    }
    const auto records = read(path);
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records.front().at("event"), "recovered");
}

int partial_write_scenario(const std::filesystem::path& path) {
    struct rlimit original {};
    if (::getrlimit(RLIMIT_FSIZE, &original) != 0 || std::signal(SIGXFSZ, SIG_IGN) == SIG_ERR) return 1;
    try {
        {
            SwarmLogger logger(path, context());
            logger.write(event("first"));
            const auto prefix = std::filesystem::file_size(path);
            auto limit = original;
            limit.rlim_cur = prefix + 50;
            if (::setrlimit(RLIMIT_FSIZE, &limit) != 0) return 2;
            auto item = event("partial_write");
            item.layers = std::vector<types::LayerIndex>(200, 47);
            bool failed = false;
            try {
                logger.write(item);
            } catch (const std::runtime_error&) {
                failed = true;
            }
            if (!failed || std::filesystem::file_size(path) <= prefix) return 3;
            bool rejected = false;
            try {
                logger.write(event("must_reopen"));
            } catch (const std::runtime_error&) {
                rejected = true;
            }
            if (!rejected) return 4;
        }
        if (::setrlimit(RLIMIT_FSIZE, &original) != 0) return 5;
        {
            SwarmLogger logger(path, context());
            logger.write(event("third"));
        }
    } catch (...) {
        return 6;
    }
    return 0;
}

TEST_F(LogContractTest, RecoversAfterRealPartialWriteFailure) {
    // Ограничение файла и SIGXFSZ меняются только в дочернем процессе.
    const auto child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) ::_exit(partial_write_scenario(path));
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);
    const auto records = read(path);
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records[0].at("event"), "first");
    EXPECT_EQ(records[1].at("event"), "third");
}

TEST_F(LogContractTest, RotatesToFiveFilesWithinTenMibEach) {
    {
        SwarmLogger logger(path, context());
        auto item = event("placement_checked");
        item.layers = std::vector<types::LayerIndex>(2000, 47);
        for (int i = 0; i < 16000; ++i) logger.write(item);
    }
    std::size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        ++count;
        EXPECT_LE(entry.file_size(), std::uintmax_t{10} * 1024 * 1024);
        EXPECT_FALSE(read(entry.path()).empty());
    }
    EXPECT_EQ(count, 5U);
    EXPECT_TRUE(std::filesystem::exists(directory / "events.4.log"));
    EXPECT_FALSE(std::filesystem::exists(directory / "events.5.log"));
}

TEST_F(LogContractTest, ConcurrentWritesStayOnSeparateJsonLines) {
    SwarmLogger logger(path, context());
    std::vector<std::jthread> writers;
    writers.reserve(4);
    for (int i = 0; i < 4; ++i)
        writers.emplace_back([&] {
            for (int j = 0; j < 50; ++j) logger.write(event("heartbeat_received"));
        });
    writers.clear();
    EXPECT_EQ(read(path).size(), 200U);
}
}  // namespace
}  // namespace swarm::log
