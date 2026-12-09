#pragma once

#include <boost/asio/ip/address_v4.hpp>
#include <optional>
#include <string>
#include <vector>

namespace swarm::net {

struct InterfaceInfo {
    std::string name;
    boost::asio::ip::address_v4 address;
    boost::asio::ip::address_v4 netmask;
    bool loopback = false;
    bool up = false;
    bool point_to_point = false;
    bool virtual_interface = false;
};

[[nodiscard]] std::vector<InterfaceInfo> list_ipv4_interfaces();
[[nodiscard]] std::optional<boost::asio::ip::address_v4> detect_lan_address();
[[nodiscard]] bool same_subnet(const boost::asio::ip::address_v4& lhs, const boost::asio::ip::address_v4& rhs,
                               const boost::asio::ip::address_v4& netmask);

}  // namespace swarm::net
