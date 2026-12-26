#include "internal.h"
#include <utility>

namespace net {
namespace {
std::wstring RouteSource(const SOCKADDR_INET& destination, ULONG interfaceIndex) {
    MIB_IPFORWARD_ROW2 route{};
    SOCKADDR_INET source{};
    if (GetBestRoute2(nullptr, interfaceIndex, nullptr, &destination, 0, &route, &source) != NO_ERROR ||
        source.si_family != AF_INET) return {};
    return detail::IPv4Text(source.Ipv4.sin_addr);
}

struct LanAddress {
    std::wstring first, gatewaySource;
    bool multiple = false;
    ULONG gatewayMetric = 0;
};
}

std::wstring SourceIPv4Address(const std::wstring& peer) {
    SOCKADDR_INET destination{};
    destination.Ipv4.sin_family = AF_INET;
    if (InetPtonW(AF_INET, peer.c_str(), &destination.Ipv4.sin_addr) != 1 ||
        destination.Ipv4.sin_addr.s_addr == INADDR_ANY) return {};
    ULONG interfaceIndex = 0;
    if (GetBestInterfaceEx(reinterpret_cast<sockaddr*>(&destination.Ipv4), &interfaceIndex) != NO_ERROR) return {};
    return RouteSource(destination, interfaceIndex);
}

std::wstring PreferredIntranetIPv4Address(uint32_t networkHostOrder, uint32_t maskHostOrder) {
    const auto buffer = detail::ReadAdapters(AF_INET, 0);
    if (buffer.empty()) return {};

    std::wstring preferred;
    std::pair<bool, ULONG> bestRank{};
    const uint32_t expected = networkHostOrder & maskHostOrder;
    for (auto* adapter = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data()); adapter; adapter = adapter->Next) {
        if (!detail::UsableAdapter(*adapter)) continue;
        for (auto* entry = adapter->FirstUnicastAddress; entry; entry = entry->Next) {
            const auto* ip = detail::PreferredUnicastIPv4(*entry);
            if (!ip || (ntohl(ip->s_addr) & maskHostOrder) != expected) continue;
            const auto rank = std::pair{!detail::HardwareInterface(*adapter), adapter->Ipv4Metric};
            if (preferred.empty() || rank < bestRank) {
                preferred = detail::IPv4Text(*ip);
                bestRank = rank;
            }
            break;
        }
    }
    return preferred;
}

std::wstring PreferredLanIPv4Address() {
    const auto buffer = detail::ReadAdapters(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS);
    if (buffer.empty()) return {};

    LanAddress physical, other;
    for (auto* adapter = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data()); adapter; adapter = adapter->Next) {
        if (!detail::UsableAdapter(*adapter)) continue;
        auto& candidate = detail::HardwareInterface(*adapter) ? physical : other;
        for (auto* entry = adapter->FirstUnicastAddress; entry; entry = entry->Next) {
            const auto* ip = detail::PreferredUnicastIPv4(*entry);
            if (!ip || ip->S_un.S_un_b.s_b1 == 127) continue;
            const auto address = detail::IPv4Text(*ip);
            if (address.empty()) continue;
            if (candidate.first.empty()) candidate.first = address;
            else if (candidate.first != address) candidate.multiple = true;
        }
        if (!candidate.gatewaySource.empty() && adapter->Ipv4Metric >= candidate.gatewayMetric) continue;
        for (auto* gateway = adapter->FirstGatewayAddress; gateway; gateway = gateway->Next) {
            const auto* address = gateway->Address.lpSockaddr;
            if (!address || address->sa_family != AF_INET) continue;
            SOCKADDR_INET destination{};
            destination.Ipv4 = *reinterpret_cast<const sockaddr_in*>(address);
            auto source = RouteSource(destination, adapter->IfIndex);
            if (source.empty()) continue;
            candidate.gatewaySource = std::move(source);
            candidate.gatewayMetric = adapter->Ipv4Metric;
            break;
        }
    }
    const auto& preferred = physical.first.empty() && physical.gatewaySource.empty() ? other : physical;
    if (!preferred.gatewaySource.empty()) return preferred.gatewaySource;
    return preferred.multiple ? L"" : preferred.first;
}
}
