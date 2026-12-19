#include "measure/measure.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <stop_token>
#include <string_view>
#include <system_error>
#include <thread>

namespace swarm::measure {

using namespace std::chrono_literals;

TEST(MeasureMemory, AvailableBytesRespectHostAndCgroupWithoutUnderflow) {
    MemoryMeasurement memory{};
    memory.host.mem_available_bytes = 1000;
    EXPECT_EQ(memory.available_bytes(), 1000U);
    memory.cgroup.limits.memory_max = 2000;
    memory.cgroup.memory_current = 500;
    EXPECT_EQ(memory.available_bytes(), 1000U);
    memory.cgroup.memory_current = 1800;
    EXPECT_EQ(memory.available_bytes(), 200U);
    memory.cgroup.memory_current = 2000;
    EXPECT_EQ(memory.available_bytes(), 0U);
    memory.cgroup.memory_current = 2100;
    EXPECT_EQ(memory.available_bytes(), 0U);
}

TEST(MeasureMemory, CalculatesBuffersAndRejectsInconsistentUsage) {
    const auto buffers = MemoryMeasure::buffers(1000, 400, 200, 100);
    if (!buffers.has_value()) {
        FAIL() << "Ожидался результат измерения";
    }
    EXPECT_EQ(*buffers, 300U);
    EXPECT_FALSE(MemoryMeasure::buffers(100, 80, 30, 0).has_value());
}

TEST(MeasureMemory, LoadingProgressStaysWithinZeroAndHundred) {
    EXPECT_EQ(MemoryMeasure::loading_progress(350, 100, 500), 50.0);
    EXPECT_EQ(MemoryMeasure::loading_progress(50, 100, 500), 0.0);
    EXPECT_EQ(MemoryMeasure::loading_progress(900, 100, 500), 100.0);
    EXPECT_FALSE(MemoryMeasure::loading_progress(350, 100, 0).has_value());
}

TEST(MeasureTiming, MeasuresRttAndRejectsReversedTimes) {
    const MeasureClock::time_point sent{};
    EXPECT_EQ(measure_rtt(sent, sent + 1500us), 1500U);
    EXPECT_THROW(static_cast<void>(measure_rtt(sent + 1ms, sent)), std::invalid_argument);
}

TEST(MeasureTransfer, UsesElapsedTimeAndTransferredByteDifference) {
    const MeasureClock::time_point started{};
    const TransferMeasure transfer(100, started);
    EXPECT_EQ(transfer.sample(1100, started + 2s), 500U);
    EXPECT_FALSE(transfer.sample(100, started).has_value());
    EXPECT_THROW(static_cast<void>(transfer.sample(99, started + 1s)), std::invalid_argument);
}

TEST(MeasureTiming, CalculatesWorkSharesAndHandlesMissingMeasurements) {
    const std::array times{1ns, 3ns, 0ns};
    const auto shares = measured_work_share(times);
    if (!shares.has_value()) {
        FAIL() << "Ожидался результат измерения";
    }
    ASSERT_EQ(shares->size(), 3U);
    EXPECT_DOUBLE_EQ(shares->at(0), 0.25);
    EXPECT_DOUBLE_EQ(shares->at(1), 0.75);
    EXPECT_DOUBLE_EQ(shares->at(2), 0.0);
    const std::array zero_times{0ns, 0ns};
    EXPECT_FALSE(measured_work_share(zero_times).has_value());
    const std::array negative_times{1ns, -1ns};
    EXPECT_THROW(static_cast<void>(measured_work_share(negative_times)), std::invalid_argument);
}

TEST(MeasureTiming, HandlesExtremeClockValuesWithoutOverflow) {
    const auto first = MeasureClock::time_point::min();
    const auto last = MeasureClock::time_point::max();
    EXPECT_THROW(static_cast<void>(measure_rtt(first, last)), std::overflow_error);
    const TransferMeasure transfer(0, first);
    const auto rate = transfer.sample(1, last);
    if (!rate.has_value()) {
        FAIL() << "Ожидался результат измерения";
    }
    EXPECT_EQ(*rate, 0U);

    EXPECT_EQ(measure_rtt(last - 1500us, last), 1500U);
    const TransferMeasure near_last(100, last - 2s);
    EXPECT_EQ(near_last.sample(1100, last), 500U);
}

TEST(MeasureMemory, ReadsHostMemory) {
    const auto host = MemoryMeasure::host_memory();
    EXPECT_GT(host.ram_bytes, 0U);
    EXPECT_LE(host.mem_available_bytes, host.ram_bytes);
}

namespace {

class MeasureCgroupTest : public ::testing::Test {
   protected:
    void SetUp() override {
        auto pattern = (std::filesystem::temp_directory_path() / "swarm-measure-XXXXXX").string();
        ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
        directory = pattern;
    }

    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
        EXPECT_FALSE(error);
    }

    void write(const std::filesystem::path& name, std::string_view value) const {
        std::ofstream output(directory / name);
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output << value;
    }

    std::filesystem::path directory;
};

TEST_F(MeasureCgroupTest, ReadsHostAndAssignedCgroupSnapshot) {
    write("cgroup.type", "domain\n");
    write("memory.max", "8589934592\n");
    write("memory.swap.max", "0\n");
    write("memory.oom.group", "0\n");
    write("memory.current", "1048576\n");
    write("memory.peak", "2097152\n");
    write("memory.events", "oom 2\noom_kill 1\n");
    write("memory.stat", "anon 11\nfile 22\nslab 33\nsock 44\n");
    const std::string_view pressure =
        "some avg10=0.00 avg60=0.00 avg300=0.00 total=0\n"
        "full avg10=0.00 avg60=0.00 avg300=0.00 total=0\n";
    write("memory.pressure", pressure);
    write("cpu.stat", "usage_usec 100\nuser_usec 70\nsystem_usec 30\n");
    write("pids.max", "max\n");

    const MemoryMeasure measure{swarm::process::Cgroup(directory)};
    const auto snapshot = measure.read();
    EXPECT_GT(snapshot.host.ram_bytes, 0U);
    EXPECT_LE(snapshot.host.mem_available_bytes, snapshot.host.ram_bytes);
    EXPECT_EQ(snapshot.cgroup.limits.memory_max, 8589934592ULL);
    EXPECT_EQ(snapshot.cgroup.limits.swap_max, 0U);
    EXPECT_FALSE(snapshot.cgroup.limits.oom_group);
    EXPECT_EQ(snapshot.cgroup.memory_current, 1048576U);
    EXPECT_EQ(snapshot.cgroup.memory_peak, 2097152U);
    EXPECT_EQ(snapshot.cgroup.memory_events.at("oom_kill"), 1U);
    EXPECT_EQ(snapshot.cgroup.memory_stat.at("anon"), 11U);
    EXPECT_EQ(snapshot.cgroup.memory_pressure, pressure);
    EXPECT_EQ(snapshot.cgroup.cpu_stat.at("usage_usec"), 100U);
    EXPECT_FALSE(snapshot.cgroup.pids_max.has_value());
}

}  // namespace

TEST(MeasureCpu, ReadsInfoAndRunsShortSingleThreadMeasurement) {
    const auto cpu = CpuMeasure::info();
    ASSERT_GT(cpu.logical_cpus, 0U);
    if (cpu.physical_cores) {
        EXPECT_GT(*cpu.physical_cores, 0U);
        EXPECT_LE(*cpu.physical_cores, cpu.logical_cpus);
    }
    const CpuMeasureOptions options{.working_set_bytes = std::size_t{1024} * 1024,
                                    .reference_bandwidth_Bps = 1000000000,
                                    .threads = 1,
                                    .duration_per_run = 20ms};
    const auto result = CpuMeasure::run(options);
    if (!result.has_value()) {
        FAIL() << "Ожидался результат измерения";
    }
    EXPECT_EQ(result->cpu.logical_cpus, cpu.logical_cpus);
    EXPECT_EQ(result->threads, 1U);
    EXPECT_GT(result->working_set_bytes, 0U);
    EXPECT_LE(result->working_set_bytes, options.working_set_bytes);
    EXPECT_GT(result->single_thread_Bps, 0U);
    EXPECT_GT(result->mem_bw_Bps, 0U);
    EXPECT_GT(result->cpu_score, 0.0);
}

TEST(MeasureCpu, CancelsBeforeAndDuringMeasurement) {
    const CpuMeasureOptions options{.working_set_bytes = std::size_t{1024} * 1024,
                                    .reference_bandwidth_Bps = 1000000000,
                                    .threads = 1,
                                    .duration_per_run = 100ms};
    std::stop_source cancelled;
    cancelled.request_stop();
    EXPECT_FALSE(CpuMeasure::run(options, cancelled.get_token()).has_value());

    std::stop_source stop;
    const std::jthread cancel([&stop] {
        std::this_thread::sleep_for(5ms);
        stop.request_stop();
    });
    EXPECT_FALSE(CpuMeasure::run(options, stop.get_token()).has_value());
}

}  // namespace swarm::measure
