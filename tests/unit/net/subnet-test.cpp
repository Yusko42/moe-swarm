#include <gtest/gtest.h>

#include "net/interfaces.hpp"

namespace {

using boost::asio::ip::make_address_v4;
using swarm::net::same_subnet;

TEST(Subnet, ComparesWithIpv4Mask) {
    EXPECT_TRUE(same_subnet(make_address_v4("192.168.1.10"), make_address_v4("192.168.1.200"),
                            make_address_v4("255.255.255.0")));
    EXPECT_FALSE(same_subnet(make_address_v4("192.168.1.10"), make_address_v4("192.168.2.10"),
                             make_address_v4("255.255.255.0")));
    EXPECT_TRUE(same_subnet(make_address_v4("10.1.2.3"), make_address_v4("10.2.3.4"), make_address_v4("255.0.0.0")));
    EXPECT_FALSE(same_subnet(make_address_v4("10.1.2.3"), make_address_v4("11.2.3.4"), make_address_v4("255.0.0.0")));
}

TEST(Subnet, ZeroMaskMatchesEverything) {
    EXPECT_TRUE(
        same_subnet(make_address_v4("1.2.3.4"), make_address_v4("250.251.252.253"), make_address_v4("0.0.0.0")));
}

TEST(Subnet, FullMaskMatchesOnlyExactAddress) {
    EXPECT_TRUE(same_subnet(make_address_v4("192.168.1.1"), make_address_v4("192.168.1.1"),
                            make_address_v4("255.255.255.255")));
    EXPECT_FALSE(same_subnet(make_address_v4("192.168.1.1"), make_address_v4("192.168.1.2"),
                             make_address_v4("255.255.255.255")));
}

}  // namespace
