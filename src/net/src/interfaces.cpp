#include "net/interfaces.hpp"

#include <algorithm>
#include <array>
#include <boost/algorithm/string/predicate.hpp>
#include <cstdint>
#include <string_view>
#include <utility>

#ifdef _WIN32
#include <iphlpapi.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace swarm::net {
namespace {

[[nodiscard]] bool is_virtual_interface(std::string_view name) {
    constexpr std::array<std::string_view, 10> kPrefixes{
        "docker", "br-", "veth", "virbr", "tun", "tap", "tailscale", "vmnet", "vethernet", "hyper-v",
    };
    return std::ranges::any_of(
        kPrefixes, [name](std::string_view prefix) { return boost::algorithm::istarts_with(name, prefix); });
}

[[nodiscard]] boost::asio::ip::address_v4 make_address(std::uint32_t host_order) {
    boost::asio::ip::address_v4::bytes_type bytes{};
    bytes[0] = static_cast<std::uint8_t>((host_order >> 24U) & 0xffU);
    bytes[1] = static_cast<std::uint8_t>((host_order >> 16U) & 0xffU);
    bytes[2] = static_cast<std::uint8_t>((host_order >> 8U) & 0xffU);
    bytes[3] = static_cast<std::uint8_t>(host_order & 0xffU);
    return boost::asio::ip::address_v4{bytes};
}

#ifdef _WIN32

[[nodiscard]] std::vector<InterfaceInfo> list_windows_interfaces() {
    ULONG size = 0;
    constexpr ULONG kFlags =
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_PREFIX;
    if (::GetAdaptersAddresses(AF_INET, kFlags, nullptr, nullptr, &size) != ERROR_BUFFER_OVERFLOW) {
        return {};
    }
    std::vector<std::uint64_t> buffer((size + sizeof(std::uint64_t) - 1U) / sizeof(std::uint64_t));
    auto* addresses = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    if (::GetAdaptersAddresses(AF_INET, kFlags, nullptr, addresses, &size) != NO_ERROR) {
        return {};
    }

    std::vector<InterfaceInfo> result;
    for (auto* adapter = addresses; adapter != nullptr; adapter = adapter->Next) {
        const bool loopback = adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK;
        const bool up = adapter->OperStatus == IfOperStatusUp;
        const bool point_to_point = adapter->IfType == IF_TYPE_PPP;
        const std::string name = adapter->AdapterName != nullptr ? adapter->AdapterName : "";
        const std::wstring friendly_wide = adapter->FriendlyName != nullptr ? adapter->FriendlyName : L"";
        const std::string friendly(friendly_wide.begin(), friendly_wide.end());
        const bool virtual_interface = is_virtual_interface(name) || is_virtual_interface(friendly);

        for (auto* unicast = adapter->FirstUnicastAddress; unicast != nullptr; unicast = unicast->Next) {
            if (unicast->Address.lpSockaddr == nullptr || unicast->Address.lpSockaddr->sa_family != AF_INET) {
                continue;
            }
            const auto* address = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
            const std::uint32_t host = ntohl(address->sin_addr.s_addr);
            const std::uint8_t prefix = unicast->OnLinkPrefixLength;
            const std::uint32_t mask =
                prefix == 0 ? 0U : (prefix >= 32 ? 0xffffffffU : (0xffffffffU << (32U - prefix)));

            InterfaceInfo info;
            info.name = name;
            info.address = make_address(host);
            info.netmask = make_address(mask);
            info.loopback = loopback;
            info.up = up;
            info.point_to_point = point_to_point;
            info.virtual_interface = virtual_interface;
            result.push_back(std::move(info));
        }
    }
    return result;
}

#else

[[nodiscard]] std::vector<InterfaceInfo> list_posix_interfaces() {
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) {
        return {};
    }

    std::vector<InterfaceInfo> result;
    for (const ifaddrs* item = list; item != nullptr; item = item->ifa_next) {
        if (item->ifa_addr == nullptr || item->ifa_addr->sa_family != AF_INET || item->ifa_netmask == nullptr) {
            continue;
        }
        if ((item->ifa_flags & IFF_LOOPBACK) != 0) {
            continue;
        }

        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        const auto* address = reinterpret_cast<const sockaddr_in*>(item->ifa_addr);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        const auto* netmask = reinterpret_cast<const sockaddr_in*>(item->ifa_netmask);

        InterfaceInfo info;
        info.name = item->ifa_name != nullptr ? item->ifa_name : "";
        info.address = make_address(ntohl(address->sin_addr.s_addr));
        info.netmask = make_address(ntohl(netmask->sin_addr.s_addr));
        info.loopback = false;
        info.up = (item->ifa_flags & IFF_UP) != 0;
        info.point_to_point = (item->ifa_flags & IFF_POINTOPOINT) != 0;
        info.virtual_interface = is_virtual_interface(info.name);
        result.push_back(std::move(info));
    }
    ::freeifaddrs(list);
    return result;
}

#endif

}  // namespace

std::vector<InterfaceInfo> list_ipv4_interfaces() {
#ifdef _WIN32
    return list_windows_interfaces();
#else
    return list_posix_interfaces();
#endif
}

std::optional<boost::asio::ip::address_v4> detect_lan_address() {
    for (const auto& info : list_ipv4_interfaces()) {
        if (info.up && !info.loopback && !info.point_to_point && !info.virtual_interface &&
            !info.address.is_unspecified()) {
            return info.address;
        }
    }
    return std::nullopt;
}

bool same_subnet(const boost::asio::ip::address_v4& lhs, const boost::asio::ip::address_v4& rhs,
                 const boost::asio::ip::address_v4& netmask) {
    const auto mask = netmask.to_uint();
    return (lhs.to_uint() & mask) == (rhs.to_uint() & mask);
}

}  // namespace swarm::net
