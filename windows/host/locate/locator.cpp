#include "locator.h"
#include "../../shared/locate.h"
#include "../../shared/net_health.h"
#include <iphlpapi.h>

namespace {
void ProbeIPv4(SOCKET socket, ULONG address, const std::vector<uint8_t>& request) {
    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_port = htons(locate::kPort);
    target.sin_addr.s_addr = address;
    sendto(socket, reinterpret_cast<const char*>(request.data()), static_cast<int>(request.size()), 0,
           reinterpret_cast<const sockaddr*>(&target), sizeof target);
}

void ProbeEndpoint(SOCKET socket, const sockaddr* target, int length, const std::vector<uint8_t>& request) {
    sendto(socket, reinterpret_cast<const char*>(request.data()), static_cast<int>(request.size()), 0,
           target, length);
}
}

// 只在链路本地/无网关隔离的有线网卡上发送广播与 IPv6 链路组播，不向公司网络等其他网段发送；已知地址另外单播询问。
std::wstring FindController(const std::string& token, const std::vector<std::wstring>& known, const std::atomic<bool>& running) {
    uint8_t nonce[16]{};
    const auto request = locate::Request(token, nonce);
    if (request.empty()) return {};
    ULONG size = 32 * 1024;
    std::vector<uint8_t> buffer(size);
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    ULONG status = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    if (status == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(size);
        status = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    }
    IN6_ADDR groupIPv6{};
    const bool hasGroupIPv6 = InetPtonW(AF_INET6, locate::kMulticastIPv6, &groupIPv6) == 1;
    std::vector<SOCKET> sockets;
    for (auto* adapter = status == NO_ERROR ? reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()) : nullptr; adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        bool hasLinkLocalV4 = false;
        bool hasCorporate10 = false;
        const bool hasGateway = adapter->FirstGatewayAddress != nullptr;
        const bool isWired = adapter->IfType == IF_TYPE_ETHERNET_CSMACD;
        const sockaddr_in6* linkLocalV6 = nullptr;
        for (auto* unicast = adapter->FirstUnicastAddress; unicast; unicast = unicast->Next) {
            const auto* sa = unicast->Address.lpSockaddr;
            if (!sa || unicast->DadState != IpDadStatePreferred) continue;
            if (sa->sa_family == AF_INET) {
                const auto* local = reinterpret_cast<const sockaddr_in*>(sa);
                if (local->sin_addr.S_un.S_un_b.s_b1 == 10) hasCorporate10 = true;
                if (local->sin_addr.S_un.S_un_b.s_b1 == 169 && local->sin_addr.S_un.S_un_b.s_b2 == 254) {
                    hasLinkLocalV4 = true;
                    SOCKET socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                    if (socket == INVALID_SOCKET) continue;
                    BOOL on = TRUE;
                    setsockopt(socket, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&on), sizeof on);
                    sockaddr_in bound = *local;
                    bound.sin_port = 0;
                    if (bind(socket, reinterpret_cast<const sockaddr*>(&bound), sizeof bound) != 0) { closesocket(socket); continue; }
                    ProbeIPv4(socket, htonl(0xA9FEFFFFu), request);  // 169.254.255.255
                    ProbeIPv4(socket, INADDR_BROADCAST, request);
                    sockets.push_back(socket);
                }
            } else if (sa->sa_family == AF_INET6 && !linkLocalV6) {
                const auto* local6 = reinterpret_cast<const sockaddr_in6*>(sa);
                if (IN6_IS_ADDR_LINKLOCAL(&local6->sin6_addr)) linkLocalV6 = local6;
            }
        }
        // 有线隔离口（有 169.254，或无网关且非 10.x 公司网段）自动发 IPv6 链路组播，免配 IPv4 直连地址。
        if (hasGroupIPv6 && isWired && linkLocalV6 && adapter->Ipv6IfIndex &&
            (hasLinkLocalV4 || (!hasGateway && !hasCorporate10))) {
            SOCKET socket = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
            if (socket != INVALID_SOCKET) {
                sockaddr_in6 bound = *linkLocalV6;
                bound.sin6_port = 0;
                if (!bound.sin6_scope_id) bound.sin6_scope_id = adapter->Ipv6IfIndex;
                if (bind(socket, reinterpret_cast<const sockaddr*>(&bound), sizeof bound) == 0) {
                    DWORD ifIndex = adapter->Ipv6IfIndex;
                    DWORD hops = 1;
                    setsockopt(socket, IPPROTO_IPV6, IPV6_MULTICAST_IF, reinterpret_cast<const char*>(&ifIndex), sizeof ifIndex);
                    setsockopt(socket, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, reinterpret_cast<const char*>(&hops), sizeof hops);
                    sockaddr_in6 target{};
                    target.sin6_family = AF_INET6;
                    target.sin6_port = htons(locate::kPort);
                    target.sin6_addr = groupIPv6;
                    target.sin6_scope_id = adapter->Ipv6IfIndex;
                    ProbeEndpoint(socket, reinterpret_cast<const sockaddr*>(&target), sizeof target, request);
                    sockets.push_back(socket);
                } else {
                    closesocket(socket);
                }
            }
        }
    }
    SOCKET unicastV4 = INVALID_SOCKET;
    SOCKET unicastV6 = INVALID_SOCKET;
    for (const auto& host : known) {
        sockaddr_storage target{};
        int targetLength = 0;
        if (!net::ParseEndpoint(host, locate::kPort, target, targetLength)) continue;
        if (target.ss_family == AF_INET) {
            if (unicastV4 == INVALID_SOCKET) unicastV4 = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (unicastV4 != INVALID_SOCKET) ProbeEndpoint(unicastV4, reinterpret_cast<const sockaddr*>(&target), targetLength, request);
        } else if (target.ss_family == AF_INET6) {
            if (unicastV6 == INVALID_SOCKET) unicastV6 = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
            if (unicastV6 != INVALID_SOCKET) ProbeEndpoint(unicastV6, reinterpret_cast<const sockaddr*>(&target), targetLength, request);
        }
    }
    if (unicastV4 != INVALID_SOCKET) sockets.push_back(unicastV4);
    if (unicastV6 != INVALID_SOCKET) sockets.push_back(unicastV6);

    std::wstring found;
    std::wstring fallbackV4;
    auto deadline = GetTickCount64() + 1500;
    while (found.empty() && !sockets.empty() && running && GetTickCount64() < deadline) {
        fd_set readable;
        FD_ZERO(&readable);
        for (SOCKET socket : sockets) FD_SET(socket, &readable);
        const auto now = GetTickCount64();
        const auto remaining = deadline > now ? deadline - now : 0;
        timeval wait{0, static_cast<long>(std::min<ULONGLONG>(remaining, 200) * 1000)};
        if (select(0, &readable, nullptr, nullptr, &wait) <= 0) continue;
        for (SOCKET socket : sockets) {
            if (!FD_ISSET(socket, &readable)) continue;
            uint8_t answer[128]{};
            sockaddr_storage from{};
            int fromLength = sizeof from;
            const int received = recvfrom(socket, reinterpret_cast<char*>(answer), sizeof answer, 0,
                                          reinterpret_cast<sockaddr*>(&from), &fromLength);
            uint16_t port = 0;
            if (received <= 0 || !locate::CheckAnswer(token, nonce, answer, static_cast<size_t>(received), port)) continue;
            const auto text = net::FormatAddress(reinterpret_cast<const sockaddr*>(&from), fromLength);
            if (text.empty()) continue;
            const bool isIPv6LinkLocal = from.ss_family == AF_INET6 &&
                IN6_IS_ADDR_LINKLOCAL(&reinterpret_cast<const sockaddr_in6*>(&from)->sin6_addr);
            if (isIPv6LinkLocal) {
                found = text;
                break;
            }
            if (fallbackV4.empty()) {
                fallbackV4 = text;
                // 收到 IPv4 应答时短暂等待 150ms，若 IPv6 链路同时可达则优先使用 IPv6。
                deadline = std::min(deadline, GetTickCount64() + 150);
            }
        }
    }
    for (SOCKET socket : sockets) closesocket(socket);
    return !found.empty() ? found : fallbackV4;
}

ControllerLocator& Locator() {
    static ControllerLocator locator;
    return locator;
}

void ControllerLocator::Init(const HostConfig& config) {
    std::lock_guard lock(mutex_);
    ini_ = PortableDir() + L"\\host.ini";
    token_ = config.token;
    configured_ = config.controllerHost;
    wchar_t buffer[128]{};
    GetPrivateProfileStringW(L"connection", L"discovered_host", L"", buffer, _countof(buffer), ini_.c_str());
    if (net::IsNumericAddress(buffer)) saved_ = buffer;
    current_ = !saved_.empty() ? saved_ : configured_;
}

std::wstring ControllerLocator::Current() {
    std::lock_guard lock(mutex_);
    return current_;
}

void ControllerLocator::Succeeded() {
    std::lock_guard lock(mutex_);
    nextFind_ = 0;
    misses_ = 0;
    if (current_ == saved_ || current_.empty()) return;
    saved_ = current_;
    if (WritePrivateProfileStringW(L"connection", L"discovered_host", saved_.c_str(), ini_.c_str()))
        LogLine("已记录控制端地址 %s", WideToUtf8(saved_).c_str());
}

void ControllerLocator::Find(const std::atomic<bool>& running) {
    std::vector<std::wstring> known;
    {
        std::lock_guard lock(mutex_);
        if (token_.empty() || GetTickCount64() < nextFind_) return;
        known = {configured_};
        if (!saved_.empty() && saved_ != configured_) known.push_back(saved_);
    }
    const auto found = FindController(token_, known, running);
    std::lock_guard lock(mutex_);
    // 连续找不到时逐步拉长间隔，最多 30 秒一次。
    misses_ = found.empty() ? std::min(misses_ + 1, 6u) : 0;
    nextFind_ = GetTickCount64() + 5000ull * (misses_ ? misses_ : 1);
    std::wstring next = found;
    if (next.empty() && !saved_.empty() && saved_ != configured_) next = current_ == saved_ ? configured_ : saved_;
    if (next.empty() || next == current_) return;
    LogLine(found.empty() ? "未收到控制端应答，改试地址 %s" : "自动发现控制端：%s", WideToUtf8(next).c_str());
    current_ = next;
}
