#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "autopilot/detail/planner_bridge.hpp"
#include "registry/node_registry.hpp"

namespace swarm::initiator::autopilot::detail {

inline constexpr std::uint64_t kDefaultBandwidthBytesPerSecond = 100'000'000ULL;
inline constexpr std::chrono::milliseconds kLoadingTimeoutOverhead{30'000};
inline constexpr double kLoadingTimeoutSafetyFactor = 1.5;

// Estimates the transfer deadline from the model size and each remote node's
// assigned layer share. Missing passive bandwidth measurements use the
// conservative default from architecture §7.4 / §8.
[[nodiscard]] inline std::optional<std::chrono::milliseconds> estimate_loading_timeout(
    std::uint64_t model_size_bytes, std::uint32_t total_layers, const std::vector<PlannedRange>& ranges,
    const std::vector<NodeRecord>& records, const std::string& initiator_node_id) {
    if (model_size_bytes == 0U || total_layers == 0U) {
        return std::nullopt;
    }

    long double transfer_seconds = 0.0L;
    for (const auto& range : ranges) {
        if (range.node_id == initiator_node_id || range.range.count() == 0U) {
            continue;
        }

        const auto record = std::find_if(records.begin(), records.end(),
                                         [&range](const NodeRecord& item) { return item.node_id == range.node_id; });
        if (record == records.end()) {
            return std::nullopt;
        }

        const auto measured_bandwidth = record->observed.measurements.bandwidth_bps;
        const auto bandwidth = measured_bandwidth > 0U ? measured_bandwidth : kDefaultBandwidthBytesPerSecond;
        const auto assigned_bytes = static_cast<long double>(model_size_bytes) *
                                    static_cast<long double>(range.range.count()) /
                                    static_cast<long double>(total_layers);
        transfer_seconds += assigned_bytes / static_cast<long double>(bandwidth);
    }

    const auto total_milliseconds = static_cast<long double>(kLoadingTimeoutOverhead.count()) +
                                    transfer_seconds * kLoadingTimeoutSafetyFactor * 1000.0L;
    const auto max_milliseconds = static_cast<long double>(std::chrono::milliseconds::max().count());
    if (!std::isfinite(total_milliseconds) || total_milliseconds > max_milliseconds) {
        return std::chrono::milliseconds::max();
    }
    return std::chrono::milliseconds{static_cast<std::chrono::milliseconds::rep>(std::ceil(total_milliseconds))};
}

}  // namespace swarm::initiator::autopilot::detail
