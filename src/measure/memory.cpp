#include <algorithm>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include "measure.hpp"

namespace swarm::measure {

MemoryMeasure::MemoryMeasure(swarm::process::Cgroup group) : group_(std::move(group)) {}

HostMemory MemoryMeasure::host_memory() {
    std::ifstream input("/proc/meminfo");
    if (!input) {
        throw std::runtime_error("Не удалось открыть /proc/meminfo");
    }
    std::optional<std::uint64_t> total;
    std::optional<std::uint64_t> available;
    std::string line;
    while (std::getline(input, line)) {
        std::istringstream fields(line);
        std::string key;
        fields >> key;
        if (key != "MemTotal:" && key != "MemAvailable:") {
            continue;
        }
        std::string text;
        std::string unit;
        fields >> text >> unit;
        std::uint64_t kib = 0;
        const auto result = std::from_chars(text.data(), text.data() + text.size(), kib);
        if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || unit != "kB" ||
            kib > std::numeric_limits<std::uint64_t>::max() / 1024) {
            throw std::runtime_error("Некорректный показатель памяти в /proc/meminfo");
        }
        (key == "MemTotal:" ? total : available) = kib * 1024;
    }
    if (input.bad() || !total || !available || *total == 0 || *available > *total) {
        throw std::runtime_error("Не удалось прочитать показатели памяти из /proc/meminfo");
    }
    return {.ram_bytes = *total, .mem_available_bytes = *available};
}

swarm::types::Bytes MemoryMeasurement::available_bytes() const {
    const auto limit = cgroup.limits.memory_max;
    if (!limit) return host.mem_available_bytes;
    if (cgroup.memory_current >= *limit) return 0;
    return std::min(host.mem_available_bytes, *limit - cgroup.memory_current);
}

MemoryMeasurement MemoryMeasure::read() const { return {.host = host_memory(), .cgroup = group_.read_metrics()}; }

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): Параметры следуют формуле used − weights − KV − base.
std::optional<swarm::types::Bytes> MemoryMeasure::buffers(swarm::types::Bytes used, swarm::types::Bytes weights,
                                                          swarm::types::Bytes kv, swarm::types::Bytes base) {
    for (const auto part : {weights, kv, base}) {
        if (part > used) {
            return std::nullopt;
        }
        used -= part;
    }
    return used;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): Порядок соответствует (current − base) / expected_weights.
std::optional<double> MemoryMeasure::loading_progress(swarm::types::Bytes current, swarm::types::Bytes base,
                                                      swarm::types::Bytes expected_weights) {
    if (expected_weights == 0) {
        return std::nullopt;
    }
    const auto loaded = current > base ? current - base : 0;
    return static_cast<double>(std::min(1.0L, static_cast<long double>(loaded) / expected_weights) * 100);
}

}  // namespace swarm::measure
