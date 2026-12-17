#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace swarm::net {

struct RateLimitRule {
    std::size_t burst = 1;
    std::chrono::milliseconds refill_interval{1000};
    bool enabled = true;
};

// Single-threaded token bucket. Keys are caller-defined (client IP, node id).
class RateLimiter {
   public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;

    explicit RateLimiter(RateLimitRule rule, Clock clock = {});
    ~RateLimiter() = default;
    RateLimiter(const RateLimiter&) = delete;
    RateLimiter& operator=(const RateLimiter&) = delete;
    RateLimiter(RateLimiter&& other) = delete;
    RateLimiter& operator=(RateLimiter&& other) = delete;

    [[nodiscard]] bool try_acquire(std::string_view key);
    void forget(std::string_view key);
    [[nodiscard]] std::size_t size() const { return buckets_.size(); }

   private:
    struct Bucket {
        double tokens = 0.0;
        std::chrono::steady_clock::time_point last_refill{};
    };

    void cleanup_if_needed(std::chrono::steady_clock::time_point now);

    RateLimitRule rule_;
    Clock clock_;
    std::unordered_map<std::string, Bucket> buckets_;
    std::chrono::steady_clock::time_point last_cleanup_{};
};

}  // namespace swarm::net
