#include "locator.h"
#include "../../shared/locate.h"
#include "../../shared/net_health.h"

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

// 只在直连有线口广播和组播，已知地址另外单播询问。
static std::wstring FindController(const std::string& token, uint16_t expectedPort,
                                   const std::vector<std::wstring>& known, const std::wstring& failed,
                                   const std::atomic<bool>& running) {
    uint8_t nonce[16]{};
    const auto request = locate::Request(token, nonce);
    if (request.empty()) return {};
    IN6_ADDR groupIPv6{};
    const bool hasGroupIPv6 = InetPtonW(AF_INET6, locate::kMulticastIPv6, &groupIPv6) == 1;
    std::vector<SOCKET> sockets;
    for (const auto& link : net::DirectLinks()) {
        for (const auto& ip : link.ipv4) {
            SOCKET socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (socket == INVALID_SOCKET) continue;
            BOOL on = TRUE;
            sockaddr_in bound{};
            bound.sin_family = AF_INET;
            bound.sin_addr = ip.address;
            if (setsockopt(socket, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&on), sizeof on) != 0 ||
                bind(socket, reinterpret_cast<const sockaddr*>(&bound), sizeof bound) != 0) {
                closesocket(socket);
                continue;
            }
            ProbeIPv4(socket, ip.Broadcast(), request);
            ProbeIPv4(socket, INADDR_BROADCAST, request);
            sockets.push_back(socket);
        }
        if (!hasGroupIPv6 || link.ipv6.sin6_family != AF_INET6) continue;
        SOCKET socket = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        if (socket == INVALID_SOCKET) continue;
        if (bind(socket, reinterpret_cast<const sockaddr*>(&link.ipv6), sizeof link.ipv6) != 0) {
            closesocket(socket);
            continue;
        }
        const DWORD index = link.ipv6.sin6_scope_id;
        const DWORD hops = 1;
        setsockopt(socket, IPPROTO_IPV6, IPV6_MULTICAST_IF, reinterpret_cast<const char*>(&index), sizeof index);
        setsockopt(socket, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, reinterpret_cast<const char*>(&hops), sizeof hops);
        sockaddr_in6 target{};
        target.sin6_family = AF_INET6;
        target.sin6_port = htons(locate::kPort);
        target.sin6_addr = groupIPv6;
        target.sin6_scope_id = index;
        ProbeEndpoint(socket, reinterpret_cast<const sockaddr*>(&target), sizeof target, request);
        sockets.push_back(socket);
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
    std::wstring fallback;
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
            if (received <= 0 || !locate::CheckAnswer(token, nonce, answer, static_cast<size_t>(received), port) ||
                port != expectedPort) continue;
            const auto text = net::FormatAddress(reinterpret_cast<const sockaddr*>(&from), fromLength);
            if (text.empty()) continue;
            // 优先尝试新的 IPv4 地址。刚失败的地址仍能应答时，给另一协议的应答留出时间。
            if (text != failed && from.ss_family == AF_INET) {
                found = text;
                break;
            }
            if (fallback.empty() || (fallback == failed && text != failed)) {
                fallback = text;
                deadline = std::min(deadline, GetTickCount64() + 150);
            }
        }
    }
    for (SOCKET socket : sockets) closesocket(socket);
    return !found.empty() ? found : fallback;
}

ControllerLocator& Locator() {
    static ControllerLocator locator;
    return locator;
}

void ControllerLocator::Init(const HostConfig& config) {
    std::lock_guard lock(mutex_);
    ini_ = PortableDir() + L"\\host.ini";
    token_ = config.token;
    port_ = config.port;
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
    std::wstring failed;
    {
        std::lock_guard lock(mutex_);
        if (token_.empty() || GetTickCount64() < nextFind_) return;
        failed = current_;
        if (!configured_.empty()) known.push_back(configured_);
        if (!saved_.empty() && saved_ != configured_) known.push_back(saved_);
    }
    const auto found = FindController(token_, port_, known, failed, running);
    std::lock_guard lock(mutex_);
    // 连续找不到时逐步拉长间隔，最多 30 秒一次。
    misses_ = found.empty() ? std::min(misses_ + 1, 6u) : 0;
    nextFind_ = GetTickCount64() + 5000ull * (misses_ ? misses_ : 1);
    std::wstring next = found;
    if (next.empty()) {
        if (!configured_.empty() && current_ != configured_) next = configured_;
        else if (!saved_.empty()) next = saved_;
    }
    if (next.empty() || next == current_) return;
    LogLine(found.empty() ? "未收到控制端应答，改试地址 %s" : "自动发现控制端：%s", WideToUtf8(next).c_str());
    current_ = next;
}
