#include "responder.h"
#include "../../shared/locate.h"
#include "../../shared/net_health.h"
#include <iphlpapi.h>
#include <set>

namespace {
SOCKET BindDiscoverySocket(bool& dualStack) {
    dualStack = false;
    SOCKET socket = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (socket != INVALID_SOCKET) {
        DWORD v6only = 0;
        setsockopt(socket, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof v6only);
        sockaddr_in6 local{};
        local.sin6_family = AF_INET6;
        local.sin6_port = htons(locate::kPort);
        local.sin6_addr = in6addr_any;
        if (::bind(socket, reinterpret_cast<const sockaddr*>(&local), sizeof local) == 0) {
            dualStack = true;
            return socket;
        }
        const int error = WSAGetLastError();
        closesocket(socket);
        if (error != WSAEAFNOSUPPORT && error != WSAEPROTONOSUPPORT && error != WSAEINVAL) {
            WSASetLastError(error);
            return INVALID_SOCKET;
        }
    }
    socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socket == INVALID_SOCKET) return INVALID_SOCKET;
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = htons(locate::kPort);
    local.sin_addr.s_addr = INADDR_ANY;  // 广播只能在全部地址上收到，来源由口令签名和网段检查约束
    if (::bind(socket, reinterpret_cast<const sockaddr*>(&local), sizeof local) != 0) {
        const int error = WSAGetLastError();
        closesocket(socket);
        WSASetLastError(error);
        return INVALID_SOCKET;
    }
    return socket;
}

void RefreshIPv6Multicast(SOCKET socket, const IN6_ADDR& group, std::set<ULONG>& joined) {
    ULONG size = 16384;
    std::vector<uint8_t> buffer;
    ULONG status = ERROR_BUFFER_OVERFLOW;
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    for (int attempt = 0; attempt < 3 && status == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.resize(size);
        status = GetAdaptersAddresses(AF_INET6, flags, nullptr,
                                      reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    }
    if (status != NO_ERROR) return;

    std::set<ULONG> active;
    for (auto* adapter = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data()); adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK || !adapter->Ipv6IfIndex) continue;
        bool hasLinkLocal = false;
        for (auto* entry = adapter->FirstUnicastAddress; entry; entry = entry->Next) {
            const auto* sa = entry->Address.lpSockaddr;
            if (!sa || sa->sa_family != AF_INET6 || entry->DadState != IpDadStatePreferred) continue;
            if (IN6_IS_ADDR_LINKLOCAL(&reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr)) {
                hasLinkLocal = true;
                break;
            }
        }
        if (hasLinkLocal) active.insert(adapter->Ipv6IfIndex);
    }

    for (auto it = joined.begin(); it != joined.end(); ) {
        if (active.count(*it)) { ++it; continue; }
        ipv6_mreq drop{};
        drop.ipv6mr_multiaddr = group;
        drop.ipv6mr_interface = *it;
        setsockopt(socket, IPPROTO_IPV6, IPV6_DROP_MEMBERSHIP, reinterpret_cast<const char*>(&drop), sizeof drop);
        it = joined.erase(it);
    }
    for (ULONG index : active) {
        if (joined.count(index)) continue;
        ipv6_mreq join{};
        join.ipv6mr_multiaddr = group;
        join.ipv6mr_interface = index;
        if (setsockopt(socket, IPPROTO_IPV6, IPV6_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&join), sizeof join) == 0 ||
            WSAGetLastError() == WSAEADDRINUSE) {
            joined.insert(index);
        }
    }
}
}

void LocateResponder::Stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
}

void LocateResponder::Start(const std::wstring& bind, uint16_t port, const std::string& token) {
    if (token.size() < 32) return;
    running_ = true;
    thread_ = std::thread([this, bind, port, token] {
        bool reported = false;
        std::wstring lastPeer;
        ULONGLONG lastLogged = 0;
        IN6_ADDR group{};
        const bool hasGroup = InetPtonW(AF_INET6, locate::kMulticastIPv6, &group) == 1;
        while (running_) {
            bool dualStack = false;
            SOCKET socket = BindDiscoverySocket(dualStack);
            if (socket == INVALID_SOCKET) {
                if (!reported) LogLine("自动发现应答暂不可用：%d，稍后自动重试", WSAGetLastError());
                reported = true;
                for (int i = 0; i < 25 && running_; ++i) Sleep(200);
                continue;
            }
            LogLine("自动发现应答已启动，UDP %u（%s）", locate::kPort, dualStack ? "IPv4/IPv6 双栈" : "IPv4");
            reported = false;
            std::set<ULONG> joined;
            ULONGLONG nextRefresh = 0;
            while (running_) {
                const auto now = GetTickCount64();
                if (dualStack && hasGroup && now >= nextRefresh) {
                    RefreshIPv6Multicast(socket, group, joined);
                    nextRefresh = now + 5000;
                }
                fd_set readable;
                FD_ZERO(&readable); FD_SET(socket, &readable);
                timeval wait{0, 250000};
                const int selected = select(0, &readable, nullptr, nullptr, &wait);
                if (selected == SOCKET_ERROR) break;
                if (!selected) continue;
                uint8_t request[128]{};
                sockaddr_storage from{};
                int fromLength = sizeof from;
                const int received = recvfrom(socket, reinterpret_cast<char*>(request), sizeof request, 0,
                                              reinterpret_cast<sockaddr*>(&from), &fromLength);
                if (received <= 0 || !net::PeerAllowed(bind, reinterpret_cast<const sockaddr*>(&from), fromLength)) continue;
                const auto answer = locate::Answer(token, request, static_cast<size_t>(received), port);
                if (answer.empty()) continue;
                const auto sent = sendto(socket, reinterpret_cast<const char*>(answer.data()), static_cast<int>(answer.size()), 0,
                                         reinterpret_cast<const sockaddr*>(&from), fromLength);
                const int sendError = sent == SOCKET_ERROR ? WSAGetLastError() : 0;
                // 同一来源一分钟内只记录一次，避免被控端反复寻找时刷屏。
                const auto peerText = net::FormatAddress(reinterpret_cast<const sockaddr*>(&from), fromLength);
                const auto loggedNow = GetTickCount64();
                if (peerText != lastPeer || loggedNow >= lastLogged + 60000) {
                    if (net::AutoBind(bind) && net::IsIPv4LinkLocalPeer(reinterpret_cast<const sockaddr*>(&from), fromLength) &&
                        !net::HasIPv4LinkLocalAddress()) {
                        LogLine("收到 IPv4 链路发现（%s），但本机暂无 169.254 地址；更新被控端后可自动改用 IPv6 链路直连",
                                WideToUtf8(peerText).c_str());
                    } else if (sendError) {
                        LogLine("发送自动发现应答失败，目标 %s，错误码 %d", WideToUtf8(peerText).c_str(), sendError);
                    } else {
                        LogLine("已应答被控端自动发现：%s", WideToUtf8(peerText).c_str());
                    }
                    lastPeer = peerText;
                    lastLogged = loggedNow;
                }
            }
            closesocket(socket);
        }
    });
}
