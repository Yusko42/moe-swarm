#include "net/rate_limiter.hpp"

#include <algorithm>
#include <cstdint>
#include <utility>

namespace swarm::net {
namespace {

constexpr std::size_t kMaxKeys = 1024;
constexpr std::chrono::seconds kCleanupInterval{60};

}  // namespace

RateLimiter::RateLimiter(RateLimitRule rule, Clock clock)
    : rule_(rule), clock_(clock ? std::move(clock) : Clock{[] { return std::chrono::steady_clock::now(); }}) {
    last_cleanup_ = clock_();
}

bool RateLimiter::try_acquire(std::string_view key) {
    if (!rule_.enabled || rule_.burst == 0) {
        return true;
    }
    if (rule_.refill_interval.count() <= 0) {
        return false;
    }

    const auto now = clock_();
    cleanup_if_needed(now);

    auto [iterator, inserted] = buckets_.try_emplace(std::string{key});
    auto& bucket = iterator->second;
    if (inserted) {
        bucket.tokens = static_cast<double>(rule_.burst);
        bucket.last_refill = now;
    } else if (now > bucket.last_refill) {
        const auto elapsed = std::chrono::duration<double>(now - bucket.last_refill);
        const auto refill = elapsed.count() / std::chrono::duration<double>(rule_.refill_interval).count();
        bucket.tokens = std::min(static_cast<double>(rule_.burst), bucket.tokens + refill);
        bucket.last_refill = now;
    }

    if (bucket.tokens < 1.0) {
        return false;
    }
    bucket.tokens -= 1.0;
    return true;
}

void RateLimiter::forget(std::string_view key) { buckets_.erase(std::string{key}); }

void RateLimiter::cleanup_if_needed(std::chrono::steady_clock::time_point now) {
    if (buckets_.size() < kMaxKeys || now - last_cleanup_ < kCleanupInterval) {
        return;
    }
    const auto stale_after = rule_.refill_interval * static_cast<std::int64_t>(rule_.burst + 1);
    std::erase_if(buckets_,
                  [now, stale_after](const auto& item) { return now - item.second.last_refill > stale_after; });
    last_cleanup_ = now;
}

}  // namespace swarm::net
