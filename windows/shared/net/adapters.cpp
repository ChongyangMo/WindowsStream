#include "internal.h"
#include <cstring>

namespace net {
namespace detail {
std::vector<uint8_t> ReadAdapters(ULONG family, ULONG extraFlags) {
    ULONG size = 16384;
    std::vector<uint8_t> buffer;
    ULONG status = ERROR_BUFFER_OVERFLOW;
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | extraFlags;
    for (int attempt = 0; attempt < 3 && status == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.resize(size);
        status = GetAdaptersAddresses(family, flags, nullptr,
                                      reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    }
    if (status != NO_ERROR) return {};
    return buffer;
}

bool UsableAdapter(const IP_ADAPTER_ADDRESSES& adapter) {
    return adapter.OperStatus == IfOperStatusUp && adapter.IfType != IF_TYPE_SOFTWARE_LOOPBACK;
}

bool HardwareInterface(const IP_ADAPTER_ADDRESSES& adapter) {
    MIB_IF_ROW2 row{};
    row.InterfaceLuid = adapter.Luid;
    return GetIfEntry2(&row) == NO_ERROR && row.InterfaceAndOperStatusFlags.HardwareInterface;
}

const IN_ADDR* PreferredUnicastIPv4(const IP_ADAPTER_UNICAST_ADDRESS& entry) {
    const auto* socketAddress = entry.Address.lpSockaddr;
    if (!socketAddress || socketAddress->sa_family != AF_INET || entry.DadState != IpDadStatePreferred) return nullptr;
    return &reinterpret_cast<const sockaddr_in*>(socketAddress)->sin_addr;
}
}

namespace {
std::vector<DirectLink> ReadDirectLinks() {
    std::vector<DirectLink> links;
    const auto buffer = detail::ReadAdapters(AF_UNSPEC, GAA_FLAG_INCLUDE_GATEWAYS);
    if (buffer.empty()) return links;
    for (auto* adapter = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data()); adapter; adapter = adapter->Next) {
        if (!detail::UsableAdapter(*adapter) || adapter->IfType != IF_TYPE_ETHERNET_CSMACD || !detail::HardwareInterface(*adapter)) continue;
        const bool isolated = !adapter->FirstGatewayAddress;
        DirectLink link;
        link.index = adapter->IfIndex;
        for (auto* entry = adapter->FirstUnicastAddress; entry; entry = entry->Next) {
            const auto* sa = entry->Address.lpSockaddr;
            if (!sa || entry->DadState != IpDadStatePreferred) continue;
            if (sa->sa_family == AF_INET6 && adapter->Ipv6IfIndex) {
                const auto& v6 = *reinterpret_cast<const sockaddr_in6*>(sa);
                if (IN6_IS_ADDR_LINKLOCAL(&v6.sin6_addr)) {
                    link.ipv6 = v6;
                    link.ipv6.sin6_scope_id = adapter->Ipv6IfIndex;
                }
                continue;
            }
            const auto* ip = detail::PreferredUnicastIPv4(*entry);
            const auto prefix = entry->OnLinkPrefixLength;
            if (!ip || !prefix || prefix > 30) continue;
            if (!detail::LinkLocal(*ip) && !(isolated && detail::PrivateIPv4(*ip, prefix))) continue;
            link.ipv4.push_back({*ip, htonl(0xffffffffu << (32 - prefix)), prefix});
        }
        if (!isolated && link.ipv4.empty()) continue;
        if (!link.ipv4.empty() || link.ipv6.sin6_family == AF_INET6) links.push_back(std::move(link));
    }
    return links;
}

template <typename Match>
bool AnyPreferred(Match match, bool defaultOnError) {
    PMIB_UNICASTIPADDRESS_TABLE table = nullptr;
    if (GetUnicastIpAddressTable(AF_INET, &table) != NO_ERROR) return defaultOnError;
    bool found = false;
    for (ULONG i = 0; i < table->NumEntries && !found; ++i) {
        const auto& row = table->Table[i];
        found = row.DadState == IpDadStatePreferred && match(row.Address.Ipv4.sin_addr);
    }
    FreeMibTable(table);
    return found;
}
}

std::vector<DirectLink> DirectLinks() {
    static std::mutex mutex;
    static std::vector<DirectLink> links;
    static ULONGLONG refresh = 0;
    std::lock_guard lock(mutex);
    const auto now = GetTickCount64();
    if (now >= refresh) {
        links = ReadDirectLinks();
        refresh = now + 1000;
    }
    return links;
}

bool PeerAllowed(const std::wstring& bind, const sockaddr* peer, int length, SOCKET accepted) {
    if (!AutoBind(bind)) return true;
    IN_ADDR v4{};
    if (detail::ExtractIPv4(peer, length, v4)) {
        if (detail::LinkLocal(v4)) return true;
        if (!detail::PrivateIPv4(v4, 32)) return false;
        IN_ADDR local{};
        if (accepted != INVALID_SOCKET) {
            sockaddr_storage endpoint{};
            int size = sizeof endpoint;
            auto* sa = reinterpret_cast<sockaddr*>(&endpoint);
            if (getsockname(accepted, sa, &size) != 0 || !detail::ExtractIPv4(sa, size, local)) return false;
        }
        sockaddr_in target{};
        target.sin_family = AF_INET;
        target.sin_addr = v4;
        DWORD index = 0;
        if (GetBestInterfaceEx(reinterpret_cast<sockaddr*>(&target), &index) != NO_ERROR) return false;
        for (const auto& link : DirectLinks()) {
            if (link.index != index) continue;
            for (const auto& ip : link.ipv4) {
                if (accepted != INVALID_SOCKET && local.s_addr != ip.address.s_addr) continue;
                const auto network = ip.address.s_addr & ip.mask;
                if ((v4.s_addr & ip.mask) == network && v4.s_addr != network &&
                    v4.s_addr != ip.Broadcast() && v4.s_addr != ip.address.s_addr) return true;
            }
        }
        return false;
    }
    if (peer && peer->sa_family == AF_INET6 && length >= static_cast<int>(sizeof(sockaddr_in6))) {
        const auto* v6 = reinterpret_cast<const sockaddr_in6*>(peer);
        if (!IN6_IS_ADDR_LINKLOCAL(&v6->sin6_addr)) return false;
        // 校验 IPv6 链路本地连接确实来自已启用的物理有线直连口，避免无线局域网混入。
        ULONG scopeId = v6->sin6_scope_id;
        if (!scopeId && accepted != INVALID_SOCKET) {
            sockaddr_storage endpoint{};
            int size = sizeof endpoint;
            if (getsockname(accepted, reinterpret_cast<sockaddr*>(&endpoint), &size) == 0 &&
                endpoint.ss_family == AF_INET6) {
                scopeId = reinterpret_cast<const sockaddr_in6*>(&endpoint)->sin6_scope_id;
            }
        }
        if (!scopeId) return true;
        const auto links = DirectLinks();
        if (links.empty()) return false;
        for (const auto& link : links) {
            if (link.ipv6.sin6_family == AF_INET6 && link.ipv6.sin6_scope_id == scopeId) return true;
        }
        return false;
    }
    return false;
}

bool PeerAllowed(const std::wstring& bind, const sockaddr_in& peer) {
    return PeerAllowed(bind, reinterpret_cast<const sockaddr*>(&peer), sizeof peer);
}

bool HasIPv4LinkLocalAddress() {
    return AnyPreferred([](const IN_ADDR& address) { return detail::LinkLocal(address); }, false);
}

bool HasIPv6LinkLocalAddress() {
    const auto buffer = detail::ReadAdapters(AF_INET6, 0);
    if (buffer.empty()) return false;
    for (auto* adapter = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data()); adapter; adapter = adapter->Next) {
        if (!detail::UsableAdapter(*adapter) || adapter->IfType != IF_TYPE_ETHERNET_CSMACD || !detail::HardwareInterface(*adapter)) continue;
        for (auto* entry = adapter->FirstUnicastAddress; entry; entry = entry->Next) {
            const auto* sa = entry->Address.lpSockaddr;
            if (!sa || sa->sa_family != AF_INET6 || entry->DadState != IpDadStatePreferred) continue;
            const auto* v6 = reinterpret_cast<const sockaddr_in6*>(sa);
            if (IN6_IS_ADDR_LINKLOCAL(&v6->sin6_addr)) return true;
        }
    }
    return false;
}

bool HasLinkLocalAddress() {
    return HasIPv4LinkLocalAddress() || HasIPv6LinkLocalAddress();
}

bool WiredLinkUp(uint64_t* mbps) {
    if (mbps) *mbps = 0;
    PMIB_IF_TABLE2 table = nullptr;
    if (GetIfTable2(&table) != NO_ERROR) return true;
    bool up = false;
    for (ULONG i = 0; i < table->NumEntries && !up; ++i) {
        const auto& row = table->Table[i];
        up = row.Type == IF_TYPE_ETHERNET_CSMACD && row.InterfaceAndOperStatusFlags.HardwareInterface &&
             row.MediaConnectState == MediaConnectStateConnected;
        if (up && mbps) *mbps = row.ReceiveLinkSpeed / 1000000;
    }
    FreeMibTable(table);
    return up;
}

bool LocalAddressReady(const std::wstring& address) {
    if (AutoBind(address)) return true;
    sockaddr_storage parsed{};
    int length = 0;
    if (!ParseEndpoint(address, 0, parsed, length)) return false;
    if (parsed.ss_family == AF_INET) {
        const auto wanted = reinterpret_cast<const sockaddr_in*>(&parsed)->sin_addr;
        if (wanted.s_addr == INADDR_ANY || wanted.S_un.S_un_b.s_b1 == 127) return true;
        return AnyPreferred([&](const IN_ADDR& local) { return local.s_addr == wanted.s_addr; }, true);
    }
    if (parsed.ss_family == AF_INET6) {
        const auto* wanted = reinterpret_cast<const sockaddr_in6*>(&parsed);
        if (IN6_IS_ADDR_UNSPECIFIED(&wanted->sin6_addr) || IN6_IS_ADDR_LOOPBACK(&wanted->sin6_addr)) return true;
        PMIB_UNICASTIPADDRESS_TABLE table = nullptr;
        if (GetUnicastIpAddressTable(AF_INET6, &table) != NO_ERROR) return true;
        bool found = false;
        for (ULONG i = 0; i < table->NumEntries && !found; ++i) {
            const auto& row = table->Table[i];
            if (row.DadState != IpDadStatePreferred) continue;
            if (std::memcmp(&row.Address.Ipv6.sin6_addr, &wanted->sin6_addr, sizeof(IN_ADDR)) != 0) continue;
            if (wanted->sin6_scope_id != 0 && row.InterfaceIndex != wanted->sin6_scope_id) continue;
            found = true;
        }
        FreeMibTable(table);
        return found;
    }
    return false;
}

bool AddressWatch::Lost() {
    const auto now = GetTickCount64();
    if (now < next_) return false;
    next_ = now + 2000;
    return !LocalAddressReady(address_);
}
}
