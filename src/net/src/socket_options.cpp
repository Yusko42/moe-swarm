#include "net/socket_options.hpp"

#include <cerrno>
#include <cstddef>

#include "net/error.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

namespace swarm::net {

std::error_code set_tcp_nodelay(boost::asio::ip::tcp::socket& socket) {
    boost::system::error_code ec;
    socket.set_option(boost::asio::ip::tcp::no_delay{true}, ec);
    return from_boost(ec);
}

std::error_code set_dscp(boost::asio::ip::tcp::socket& socket, int dscp) {
    const int tos = static_cast<int>((static_cast<unsigned int>(dscp) & 0x3fU) << 2U);
#ifdef _WIN32
    const auto result = ::setsockopt(socket.native_handle(), IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&tos),
                                     static_cast<int>(sizeof(tos)));
#else
    const auto result = ::setsockopt(socket.native_handle(), IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
#endif
    if (result != 0) {
#ifdef _WIN32
        return {::WSAGetLastError(), std::system_category()};
#else
        return {errno, std::system_category()};
#endif
    }
    return {};
}

std::error_code set_reuse_address(boost::asio::ip::tcp::acceptor& acceptor, bool enabled) {
    boost::system::error_code ec;
    acceptor.set_option(boost::asio::socket_base::reuse_address{enabled}, ec);
    return from_boost(ec);
}

std::error_code set_exclusive_address_use(boost::asio::ip::tcp::acceptor& acceptor, bool enabled) {
#ifdef _WIN32
    const int value = enabled ? 1 : 0;
    const auto result = ::setsockopt(acceptor.native_handle(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                                     reinterpret_cast<const char*>(&value), static_cast<int>(sizeof(value)));
    if (result != 0) {
#ifdef _WIN32
        return {::WSAGetLastError(), std::system_category()};
#else
        return {errno, std::system_category()};
#endif
    }
    return {};
#else
    (void)acceptor;
    (void)enabled;
    return {};
#endif
}

}  // namespace swarm::net
