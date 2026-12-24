#include "net_health.h"
#include <iphlpapi.h>
#include <mstcpip.h>
#include <utility>

namespace net {
namespace {
bool LinkLocal(const IN_ADDR& address) {
    return address.S_un.S_un_b.s_b1 == 169 && address.S_un.S_un_b.s_b2 == 254;
}

bool PrivateIPv4(const IN_ADDR& address, unsigned prefix) {
    const auto ip = ntohl(address.s_addr);
    return (prefix >= 8 && (ip >> 24) == 10) ||
           (prefix >= 12 && (ip >> 20) == 0xac1) ||
           (prefix >= 16 && (ip >> 16) == 0xc0a8);
}

std::wstring IPv4Text(const IN_ADDR& address) {
    if (address.s_addr == INADDR_ANY) return {};
    wchar_t text[INET_ADDRSTRLEN]{};
    return InetNtopW(AF_INET, &address, text, INET_ADDRSTRLEN) ? text : L"";
}

std::wstring RouteSource(const SOCKADDR_INET& destination, ULONG interfaceIndex) {
    MIB_IPFORWARD_ROW2 route{};
    SOCKADDR_INET source{};
    if (GetBestRoute2(nullptr, interfaceIndex, nullptr, &destination, 0, &route, &source) != NO_ERROR ||
        source.si_family != AF_INET) return {};
    return IPv4Text(source.Ipv4.sin_addr);
}

struct LanAddress {
    std::wstring first, gatewaySource;
    bool multiple = false;
    ULONG gatewayMetric = 0;
};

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

std::vector<uint8_t> ReadIPv4Adapters(ULONG extraFlags) {
    return ReadAdapters(AF_INET, extraFlags);
}

std::wstring StripBrackets(const std::wstring& host) {
    if (host.size() >= 2 && host.front() == L'[' && host.back() == L']') return host.substr(1, host.size() - 2);
    return host;
}

bool ExtractIPv4(const sockaddr* peer, int length, IN_ADDR& out) {
    if (!peer) return false;
    if (peer->sa_family == AF_INET && length >= static_cast<int>(sizeof(sockaddr_in))) {
        out = reinterpret_cast<const sockaddr_in*>(peer)->sin_addr;
        return true;
    }
    if (peer->sa_family == AF_INET6 && length >= static_cast<int>(sizeof(sockaddr_in6))) {
        const auto& v6 = reinterpret_cast<const sockaddr_in6*>(peer)->sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(&v6)) {
            memcpy(&out, v6.u.Byte + 12, sizeof out);
            return true;
        }
    }
    return false;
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

std::vector<DirectLink> ReadDirectLinks() {
    std::vector<DirectLink> links;
    const auto buffer = ReadAdapters(AF_UNSPEC, GAA_FLAG_INCLUDE_GATEWAYS);
    if (buffer.empty()) return links;
    for (auto* adapter = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data()); adapter; adapter = adapter->Next) {
        if (!UsableAdapter(*adapter) || adapter->IfType != IF_TYPE_ETHERNET_CSMACD || !HardwareInterface(*adapter)) continue;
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
            const auto* ip = PreferredUnicastIPv4(*entry);
            const auto prefix = entry->OnLinkPrefixLength;
            if (!ip || !prefix || prefix > 30) continue;
            if (!LinkLocal(*ip) && !(isolated && PrivateIPv4(*ip, prefix))) continue;
            link.ipv4.push_back({*ip, htonl(0xffffffffu << (32 - prefix)), prefix});
        }
        if (!isolated && link.ipv4.empty()) continue;
        if (!link.ipv4.empty() || link.ipv6.sin6_family == AF_INET6) links.push_back(std::move(link));
    }
    return links;
}

// 无法枚举时返回 true，交给 bind 判断。
template <typename Match>
bool AnyPreferred(Match match) {
    PMIB_UNICASTIPADDRESS_TABLE table = nullptr;
    if (GetUnicastIpAddressTable(AF_INET, &table) != NO_ERROR) return true;
    bool found = false;
    for (ULONG i = 0; i < table->NumEntries && !found; ++i) {
        const auto& row = table->Table[i];
        found = row.DadState == IpDadStatePreferred && match(row.Address.Ipv4.sin_addr);
    }
    FreeMibTable(table);
    return found;
}
}

bool AutoBind(const std::wstring& bind) { return _wcsicmp(bind.c_str(), L"auto") == 0; }
std::wstring ListenAddress(const std::wstring& bind) { return AutoBind(bind) ? L"0.0.0.0" : bind; }

bool ParseEndpoint(const std::wstring& host, uint16_t port, sockaddr_storage& address, int& length) {
    address = {};
    length = 0;
    const auto clean = StripBrackets(host);
    if (clean.empty()) return false;
    ADDRINFOW hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICHOST;
    ADDRINFOW* resolved = nullptr;
    const auto service = std::to_wstring(port);
    if (GetAddrInfoW(clean.c_str(), service.c_str(), &hints, &resolved) != 0 || !resolved) return false;
    bool ok = false;
    if ((resolved->ai_family == AF_INET || resolved->ai_family == AF_INET6) &&
        resolved->ai_addrlen <= sizeof address) {
        memcpy(&address, resolved->ai_addr, resolved->ai_addrlen);
        length = static_cast<int>(resolved->ai_addrlen);
        ok = true;
    }
    FreeAddrInfoW(resolved);
    return ok;
}

bool IsNumericAddress(const std::wstring& host) {
    sockaddr_storage address{};
    int length = 0;
    return ParseEndpoint(host, 0, address, length);
}

std::wstring FormatAddress(const sockaddr* address, int length) {
    IN_ADDR v4{};
    if (ExtractIPv4(address, length, v4)) return IPv4Text(v4);
    if (address && address->sa_family == AF_INET6 && length >= static_cast<int>(sizeof(sockaddr_in6))) {
        const auto* v6 = reinterpret_cast<const sockaddr_in6*>(address);
        wchar_t text[INET6_ADDRSTRLEN]{};
        if (!InetNtopW(AF_INET6, &v6->sin6_addr, text, INET6_ADDRSTRLEN)) return {};
        std::wstring result = text;
        if (IN6_IS_ADDR_LINKLOCAL(&v6->sin6_addr) && v6->sin6_scope_id != 0)
            result += L"%" + std::to_wstring(v6->sin6_scope_id);
        return result;
    }
    return {};
}

SOCKET CreateTcpListener(const std::wstring& bindHost, uint16_t port, int backlog, int* errorCode) {
    if (errorCode) *errorCode = 0;
    const auto bindAndListen = [&](int family, const sockaddr* addr, int addrLen, bool dualStack, int& code) -> SOCKET {
        code = 0;
        SOCKET s = ::socket(family, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) { code = WSAGetLastError(); return INVALID_SOCKET; }
        if (family == AF_INET6) {
            DWORD v6only = dualStack ? 0 : 1;
            setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof v6only);
        }
        BOOL exclusive = TRUE;
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof exclusive);
        if (bind(s, addr, addrLen) == 0 && listen(s, backlog) == 0) return s;
        code = WSAGetLastError();
        closesocket(s);
        return INVALID_SOCKET;
    };
    if (AutoBind(bindHost)) {
        sockaddr_in6 v6{};
        v6.sin6_family = AF_INET6;
        v6.sin6_port = htons(port);
        v6.sin6_addr = in6addr_any;
        int code = 0;
        SOCKET s = bindAndListen(AF_INET6, reinterpret_cast<const sockaddr*>(&v6), sizeof v6, true, code);
        if (s != INVALID_SOCKET) return s;
        if (code != WSAEAFNOSUPPORT && code != WSAEPROTONOSUPPORT && code != WSAEINVAL) {
            if (errorCode) *errorCode = code;
            return INVALID_SOCKET;
        }
        sockaddr_in v4{};
        v4.sin_family = AF_INET;
        v4.sin_port = htons(port);
        v4.sin_addr.s_addr = INADDR_ANY;
        s = bindAndListen(AF_INET, reinterpret_cast<const sockaddr*>(&v4), sizeof v4, false, code);
        if (errorCode) *errorCode = code;
        return s;
    }
    sockaddr_storage addr{};
    int addrLen = 0;
    if (!ParseEndpoint(bindHost, port, addr, addrLen)) {
        if (errorCode) *errorCode = WSAEINVAL;
        return INVALID_SOCKET;
    }
    bool dualStack = false;
    if (addr.ss_family == AF_INET6) {
        const auto* v6 = reinterpret_cast<const sockaddr_in6*>(&addr);
        dualStack = IN6_IS_ADDR_UNSPECIFIED(&v6->sin6_addr) != 0;
    }
    int code = 0;
    SOCKET s = bindAndListen(addr.ss_family, reinterpret_cast<const sockaddr*>(&addr), addrLen, dualStack, code);
    if (errorCode) *errorCode = code;
    return s;
}

bool IsIPv4LinkLocalPeer(const sockaddr* peer, int length) {
    IN_ADDR v4{};
    return ExtractIPv4(peer, length, v4) && LinkLocal(v4);
}

std::vector<DirectLink> DirectLinks() {
    // 代理并发建立多条连接时，避免为每个套接字重复枚举全部网卡。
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
    if (ExtractIPv4(peer, length, v4)) {
        if (LinkLocal(v4)) return true;
        if (!PrivateIPv4(v4, 32)) return false;
        IN_ADDR local{};
        if (accepted != INVALID_SOCKET) {
            sockaddr_storage endpoint{};
            int size = sizeof endpoint;
            auto* sa = reinterpret_cast<sockaddr*>(&endpoint);
            if (getsockname(accepted, sa, &size) != 0 || !ExtractIPv4(sa, size, local)) return false;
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
        const auto& v6 = reinterpret_cast<const sockaddr_in6*>(peer)->sin6_addr;
        return IN6_IS_ADDR_LINKLOCAL(&v6) != 0;
    }
    return false;
}

bool PeerAllowed(const std::wstring& bind, const sockaddr_in& peer) {
    return PeerAllowed(bind, reinterpret_cast<const sockaddr*>(&peer), sizeof peer);
}

bool HasIPv4LinkLocalAddress() {
    return AnyPreferred([](const IN_ADDR& address) { return LinkLocal(address); });
}

bool HasIPv6LinkLocalAddress() {
    const auto buffer = ReadAdapters(AF_INET6, 0);
    if (buffer.empty()) return false;
    for (auto* adapter = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data()); adapter; adapter = adapter->Next) {
        if (!UsableAdapter(*adapter) || adapter->IfType != IF_TYPE_ETHERNET_CSMACD || !HardwareInterface(*adapter)) continue;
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
        return AnyPreferred([&](const IN_ADDR& local) { return local.s_addr == wanted.s_addr; });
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
            if (memcmp(&row.Address.Ipv6.sin6_addr, &wanted->sin6_addr, sizeof(IN6_ADDR)) != 0) continue;
            if (wanted->sin6_scope_id != 0 && row.InterfaceIndex != wanted->sin6_scope_id) continue;
            found = true;
        }
        FreeMibTable(table);
        return found;
    }
    return false;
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

std::wstring PreferredIntranetIPv4Address() {
    const auto buffer = ReadIPv4Adapters(0);
    if (buffer.empty()) return {};

    std::wstring preferred;
    std::pair<bool, ULONG> bestRank{};
    for (auto* adapter = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data()); adapter; adapter = adapter->Next) {
        if (!UsableAdapter(*adapter)) continue;
        for (auto* entry = adapter->FirstUnicastAddress; entry; entry = entry->Next) {
            const auto* ip = PreferredUnicastIPv4(*entry);
            if (!ip || (ntohl(ip->s_addr) & 0xffff0000u) != 0x0a120000u) continue;
            const auto rank = std::pair{!HardwareInterface(*adapter), adapter->Ipv4Metric};
            if (preferred.empty() || rank < bestRank) {
                preferred = IPv4Text(*ip);
                bestRank = rank;
            }
            break;
        }
    }
    return preferred;
}

std::wstring PreferredLanIPv4Address() {
    const auto buffer = ReadIPv4Adapters(GAA_FLAG_INCLUDE_GATEWAYS);
    if (buffer.empty()) return {};

    LanAddress physical, other;
    for (auto* adapter = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data()); adapter; adapter = adapter->Next) {
        if (!UsableAdapter(*adapter)) continue;
        auto& candidate = HardwareInterface(*adapter) ? physical : other;
        for (auto* entry = adapter->FirstUnicastAddress; entry; entry = entry->Next) {
            const auto* ip = PreferredUnicastIPv4(*entry);
            if (!ip || ip->S_un.S_un_b.s_b1 == 127) continue;
            const auto address = IPv4Text(*ip);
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

bool AddressWatch::Lost() {
    const auto now = GetTickCount64();
    if (now < next_) return false;
    next_ = now + 2000;
    return !LocalAddressReady(address_);
}

std::string BindError(const std::wstring& address, uint16_t port, int code) {
    const auto text = WideToUtf8(address) + ":" + std::to_string(port);
    if (code == WSAEADDRNOTAVAIL || !LocalAddressReady(address)) return "本机网卡没有地址 " + text + "，等待网卡恢复";
    if (code == WSAEADDRINUSE || code == WSAEACCES) return "端口被占用 " + text;
    return "监听 " + text + " 失败：" + std::to_string(code);
}

void KeepAlive(SOCKET socket) {
    BOOL enabled = TRUE;
    setsockopt(socket, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&enabled), sizeof enabled);
    tcp_keepalive values{1, 10000, 2000};
    DWORD returned = 0;
    WSAIoctl(socket, SIO_KEEPALIVE_VALS, &values, sizeof values, nullptr, 0, &returned, nullptr, nullptr);
}
}
