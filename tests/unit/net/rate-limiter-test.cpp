#include <gtest/gtest.h>

#include <chrono>

#include "net/rate_limiter.hpp"

namespace {

using namespace std::chrono_literals;
using swarm::net::RateLimiter;
using swarm::net::RateLimitRule;

TEST(RateLimiter, RefillsTokensOverTime) {
    auto now = std::chrono::steady_clock::time_point{};
    RateLimiter limiter{RateLimitRule{2, 1s, true}, [&now] { return now; }};

    EXPECT_TRUE(limiter.try_acquire("client-a"));
    EXPECT_TRUE(limiter.try_acquire("client-a"));
    EXPECT_FALSE(limiter.try_acquire("client-a"));

    now += 500ms;
    EXPECT_FALSE(limiter.try_acquire("client-a"));

    now += 500ms;
    EXPECT_TRUE(limiter.try_acquire("client-a"));
}

TEST(RateLimiter, KeysAreIndependent) {
    auto now = std::chrono::steady_clock::time_point{};
    RateLimiter limiter{RateLimitRule{1, 1s, true}, [&now] { return now; }};

    EXPECT_TRUE(limiter.try_acquire("a"));
    EXPECT_FALSE(limiter.try_acquire("a"));
    EXPECT_TRUE(limiter.try_acquire("b"));
    EXPECT_EQ(limiter.size(), 2U);

    limiter.forget("a");
    EXPECT_TRUE(limiter.try_acquire("a"));
}

TEST(RateLimiter, DisabledRuleAlwaysAllows) {
    RateLimiter limiter{RateLimitRule{1, 1s, false}};
    for (int index = 0; index < 10; ++index) {
        EXPECT_TRUE(limiter.try_acquire("a"));
    }
    EXPECT_TRUE(limiter.size() == 0U);
}

}  // namespace
