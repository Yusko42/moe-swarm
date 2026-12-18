#pragma once

#include <cstdint>
#include <optional>

#include "engine/launch_config.hpp"
#include "registry/states.hpp"

namespace swarm::initiator::autopilot::detail {

// mmap is permitted for the one-node baseline only when the model weights do
// not fit into the initiator's configured memory budget (§1.6).
[[nodiscard]] constexpr engine::LoadMode baseline_load_mode(std::optional<std::uint64_t> model_size_bytes,
                                                            std::uint64_t memory_limit_bytes) noexcept {
    if (!model_size_bytes.has_value() || memory_limit_bytes == 0U || *model_size_bytes > memory_limit_bytes) {
        return engine::LoadMode::Mmap;
    }
    return engine::LoadMode::None;
}

[[nodiscard]] constexpr BaseMeasurementMode baseline_measurement_mode(engine::LoadMode mode) noexcept {
    return mode == engine::LoadMode::Mmap ? BaseMeasurementMode::RamAndSsd : BaseMeasurementMode::RamOnly;
}

}  // namespace swarm::initiator::autopilot::detail
