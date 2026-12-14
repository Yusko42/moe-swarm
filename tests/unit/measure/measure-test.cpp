#include "measure/measure.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <stdexcept>

namespace swarm::measure {

using namespace std::chrono_literals;

TEST(MeasureMemory, CalculatesBuffersAndRejectsInconsistentUsage) {
    const auto buffers = MemoryMeasure::buffers(1000, 400, 200, 100);
    ASSERT_TRUE(buffers.has_value());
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
    ASSERT_TRUE(shares.has_value());
    ASSERT_EQ(shares->size(), 3U);
    EXPECT_DOUBLE_EQ(shares->at(0), 0.25);
    EXPECT_DOUBLE_EQ(shares->at(1), 0.75);
    EXPECT_DOUBLE_EQ(shares->at(2), 0.0);
    const std::array zero_times{0ns, 0ns};
    EXPECT_FALSE(measured_work_share(zero_times).has_value());
    const std::array negative_times{1ns, -1ns};
    EXPECT_THROW(static_cast<void>(measured_work_share(negative_times)), std::invalid_argument);
}

}  // namespace swarm::measure
