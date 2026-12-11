#include "net/endpoint.hpp"

#include <gtest/gtest.h>

#include <array>
#include <string>

namespace {

using swarm::net::Endpoint;
using swarm::net::is_valid_port;
using swarm::net::parse_endpoint;
using swarm::net::to_string;

TEST(Endpoint, ParsesIpv4AndPort) {
    const auto endpoint = parse_endpoint("192.168.1.51:1042");
    ASSERT_TRUE(endpoint.has_value());
    EXPECT_EQ(endpoint->host, "192.168.1.51");
    EXPECT_EQ(endpoint->port, 1042);
    EXPECT_EQ(to_string(*endpoint), "192.168.1.51:1042");
}

TEST(Endpoint, AcceptsEphemeralAndBoundaryPorts) {
    const auto ephemeral = parse_endpoint("127.0.0.1:0");
    ASSERT_TRUE(ephemeral.has_value());
    EXPECT_EQ(ephemeral->port, 0);

    const auto maximum = parse_endpoint("255.255.255.255:65535");
    ASSERT_TRUE(maximum.has_value());
    EXPECT_EQ(maximum->host, "255.255.255.255");
    EXPECT_EQ(maximum->port, 65535);
}

TEST(Endpoint, RejectsMalformedText) {
    const std::array invalid{
        "",
        "1.2.3.4",
        "1.2.3:80",
        "1.2.3.4.5:80",
        "1.2.3.256:80",
        "01.2.3.4:80",
        "1.2.3.4:65536",
        "1.2.3.4:-1",
        "1.2.3.4:80:90",
        "::1:80",
        "1.2.3.4:080",
        "1.2.3.4: 80",
        "1.2.3.4:80 ",
        "1.2.3.4:abc",
        "1.2.3.4:",
        ":80",
        "1111.2.3.4:80",
        "255.255.255.255:65535 ",
    };
    for (const char* text : invalid) {
        EXPECT_FALSE(parse_endpoint(text).has_value()) << text;
    }
}

TEST(Endpoint, ListenPortRangeStartsAt1024) {
    EXPECT_FALSE(is_valid_port(0));
    EXPECT_FALSE(is_valid_port(1023));
    EXPECT_TRUE(is_valid_port(1024));
    EXPECT_TRUE(is_valid_port(65535));
}

TEST(Endpoint, EqualityComparesHostAndPort) {
    EXPECT_EQ((Endpoint{"10.0.0.1", 1042}), (Endpoint{"10.0.0.1", 1042}));
    EXPECT_NE((Endpoint{"10.0.0.1", 1042}), (Endpoint{"10.0.0.2", 1042}));
    EXPECT_NE((Endpoint{"10.0.0.1", 1042}), (Endpoint{"10.0.0.1", 1043}));
}

}  // namespace
