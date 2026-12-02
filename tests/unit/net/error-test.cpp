#include "net/error.hpp"

#include <gtest/gtest.h>

#include <string>

namespace {

using swarm::net::make_error_code;
using swarm::net::net_category;
using swarm::net::NetErrc;

TEST(NetError, CategoryAndMessages) {
    EXPECT_EQ(net_category().name(), std::string{"swarm.net"});
    EXPECT_EQ(make_error_code(NetErrc::timeout).message(), "operation timed out");
    EXPECT_EQ(make_error_code(NetErrc::sse_too_large).message(), "SSE line or event too large");
}

TEST(NetError, ImplicitErrorCodeConversion) {
    const std::error_code ec = NetErrc::address_in_use;
    EXPECT_TRUE(ec);
    EXPECT_EQ(ec.category(), net_category());
    EXPECT_EQ(ec.value(), static_cast<int>(NetErrc::address_in_use));
}

TEST(NetError, CodesAreDistinct) {
    const std::error_code first = NetErrc::timeout;
    const std::error_code second = NetErrc::closed;
    EXPECT_NE(first, second);
    EXPECT_NE(first.value(), second.value());
}

}  // namespace
