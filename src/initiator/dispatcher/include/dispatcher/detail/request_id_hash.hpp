#pragma once

#include <cstddef>
#include <cstdint>

#include "types/types.hpp"

namespace swarm::initiator::dispatcher::detail {

struct RequestIdHash {
    [[nodiscard]] std::size_t operator()(const types::RequestId& id) const noexcept {
        std::uint64_t hash = 1469598103934665603ULL;
        for (const auto byte : id) {
            hash ^= byte;
            hash *= 1099511628211ULL;
        }
        return static_cast<std::size_t>(hash);
    }
};

}  // namespace swarm::initiator::dispatcher::detail
