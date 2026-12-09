#pragma once

#include <boost/asio/ip/tcp.hpp>
#include <system_error>

namespace swarm::net {

std::error_code set_tcp_nodelay(boost::asio::ip::tcp::socket& socket);
std::error_code set_dscp(boost::asio::ip::tcp::socket& socket, int dscp);
std::error_code set_reuse_address(boost::asio::ip::tcp::acceptor& acceptor, bool enabled);
std::error_code set_exclusive_address_use(boost::asio::ip::tcp::acceptor& acceptor, bool enabled);

}  // namespace swarm::net
