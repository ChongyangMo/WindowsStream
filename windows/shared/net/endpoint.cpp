#include "internal.h"
#include <mstcpip.h>
#include <cstring>

namespace net {
namespace {
std::wstring StripBrackets(const std::wstring& host) {
    if (host.size() >= 2 && host.front() == L'[' && host.back() == L']') return host.substr(1, host.size() - 2);
    return host;
}
}

namespace detail {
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

bool ExtractIPv4(const sockaddr* peer, int length, IN_ADDR& out) {
    if (!peer) return false;
    if (peer->sa_family == AF_INET && length >= static_cast<int>(sizeof(sockaddr_in))) {
        out = reinterpret_cast<const sockaddr_in*>(peer)->sin_addr;
        return true;
    }
    if (peer->sa_family == AF_INET6 && length >= static_cast<int>(sizeof(sockaddr_in6))) {
        const auto& v6 = reinterpret_cast<const sockaddr_in6*>(peer)->sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(&v6)) {
            std::memcpy(&out, v6.u.Byte + 12, sizeof out);
            return true;
        }
    }
    return false;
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
        std::memcpy(&address, resolved->ai_addr, resolved->ai_addrlen);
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
    if (detail::ExtractIPv4(address, length, v4)) return detail::IPv4Text(v4);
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
    return detail::ExtractIPv4(peer, length, v4) && detail::LinkLocal(v4);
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
