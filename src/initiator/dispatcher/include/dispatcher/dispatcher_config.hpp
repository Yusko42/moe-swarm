#pragma once

#include <chrono>
#include <cstddef>

namespace swarm::initiator::dispatcher {

inline constexpr std::size_t kMaxWaiting = 16;
inline constexpr std::size_t kMaxActive = 1;
inline constexpr std::chrono::minutes kIdempotencyTtl{10};
inline constexpr std::chrono::seconds kCancelGrace{2};
inline constexpr std::size_t kPreAttachMaxEvents = 1024;
inline constexpr std::size_t kPreAttachMaxBytes = std::size_t{128} * 1024;
inline constexpr int kQueueFullRetryAfterSeconds = 1;
inline constexpr std::size_t kMaxPageIdLength = 64;

}  // namespace swarm::initiator::dispatcher
