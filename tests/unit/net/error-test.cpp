#include "net/error.hpp"

#include <gtest/gtest.h>

#include <array>
#include <boost/asio/error.hpp>
#include <boost/beast/core/error.hpp>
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

TEST(NetError, AllNetErrcValuesAreTruthy) {
    const std::array<NetErrc, 18> codes{
        NetErrc::timeout,
        NetErrc::closed,
        NetErrc::cancelled,
        NetErrc::resolve_failed,
        NetErrc::connect_failed,
        NetErrc::address_in_use,
        NetErrc::permission_denied,
        NetErrc::invalid_argument,
        NetErrc::body_too_large,
        NetErrc::header_too_large,
        NetErrc::malformed_message,
        NetErrc::unsupported_version,
        NetErrc::unsupported_encoding,
        NetErrc::too_many_connections,
        NetErrc::rate_limited,
        NetErrc::stream_closed,
        NetErrc::sse_too_large,
        NetErrc::backpressure_overflow,
    };

    for (const auto code : codes) {
        const auto ec = make_error_code(code);
        EXPECT_TRUE(static_cast<bool>(ec)) << "error code with numeric value " << ec.value();
        EXPECT_NE(ec.value(), 0) << "error code with numeric value " << ec.value();
    }
}

TEST(NetError, FromBoostMapsTimeoutToTruthyCode) {
    const auto asio_timeout = swarm::net::from_boost(boost::asio::error::timed_out);
    EXPECT_TRUE(static_cast<bool>(asio_timeout));
    EXPECT_EQ(asio_timeout, make_error_code(NetErrc::timeout));

    const auto beast_timeout = swarm::net::from_boost(boost::beast::error::timeout);
    EXPECT_TRUE(static_cast<bool>(beast_timeout));
    EXPECT_EQ(beast_timeout, make_error_code(NetErrc::timeout));
}

}  // namespace
