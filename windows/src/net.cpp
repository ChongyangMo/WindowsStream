#include "net.h"
#include "diagnostics/freeze_trace.h"
#include "../shared/crypto.h"
#include "../shared/net_health.h"

#include <bcrypt.h>
#include <iphlpapi.h>
#include <netioapi.h>

SOCKET Connection::reverseListener_ = INVALID_SOCKET;

void Connection::CloseReverseListener() {
    if (reverseListener_ != INVALID_SOCKET) closesocket(reverseListener_);
    reverseListener_ = INVALID_SOCKET;
}

bool RouteIsWireless(const sockaddr* address) {
    if (!address) return false;
    DWORD index = 0;
    if (address->sa_family == AF_INET6) {
        const auto* v6 = reinterpret_cast<const sockaddr_in6*>(address);
        if (IN6_IS_ADDR_V4MAPPED(&v6->sin6_addr)) {
            sockaddr_in v4{};
            v4.sin_family = AF_INET;
            memcpy(&v4.sin_addr, v6->sin6_addr.u.Byte + 12, sizeof v4.sin_addr);
            if (GetBestInterfaceEx(reinterpret_cast<sockaddr*>(&v4), &index) != NO_ERROR) return false;
        } else if (IN6_IS_ADDR_LINKLOCAL(&v6->sin6_addr) && v6->sin6_scope_id != 0) {
            index = v6->sin6_scope_id;
        } else if (GetBestInterfaceEx(const_cast<sockaddr*>(address), &index) != NO_ERROR) {
            return false;
        }
    } else if (GetBestInterfaceEx(const_cast<sockaddr*>(address), &index) != NO_ERROR) {
        return false;
    }
    MIB_IF_ROW2 row{};
    row.InterfaceIndex = index;
    return GetIfEntry2(&row) == NO_ERROR && row.Type == IF_TYPE_IEEE80211;
}

Connection::~Connection() {
    if (socket_ != INVALID_SOCKET) {
        closesocket(socket_);
    }
}

bool Connection::Connect(const std::wstring& host, uint16_t port, const std::string& token, const ClientDisplay& display,
                         ServerInfo& info, std::wstring& error) {
    ADDRINFOW hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    ADDRINFOW* result = nullptr;
    if (GetAddrInfoW(host.c_str(), std::to_wstring(port).c_str(), &hints, &result) != 0 || result == nullptr) {
        error = L"无法解析地址 " + host;
        return false;
    }
    wireless_ = RouteIsWireless(result->ai_addr);
    socket_ = socket(result->ai_family, result->ai_socktype, result->ai_protocol);
    if (socket_ == INVALID_SOCKET) {
        FreeAddrInfoW(result);
        error = L"创建套接字失败";
        return false;
    }

    // 非阻塞连接 + 3 秒超时，之后切回阻塞模式。
    u_long nonBlocking = 1;
    ioctlsocket(socket_, FIONBIO, &nonBlocking);
    connect(socket_, result->ai_addr, static_cast<int>(result->ai_addrlen));
    FreeAddrInfoW(result);
    fd_set writable, failed;
    FD_ZERO(&writable);
    FD_ZERO(&failed);
    FD_SET(socket_, &writable);
    FD_SET(socket_, &failed);
    timeval timeout{3, 0};
    if (select(0, nullptr, &writable, &failed, &timeout) <= 0 || FD_ISSET(socket_, &failed)) {
        error = L"连接 " + host + L":" + std::to_wstring(port) + L" 失败（Windows 端 WindowsStream 是否在运行？）";
        return false;
    }
    nonBlocking = 0;
    ioctlsocket(socket_, FIONBIO, &nonBlocking);
    net::KeepAlive(socket_);

    int socketError = 0;
    int errorLength = sizeof socketError;
    if (getsockopt(socket_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&socketError), &errorLength) != 0 || socketError) {
        error = L"连接被控端失败";
        return false;
    }
    return Handshake(token, display, info, error);
}

bool Connection::AcceptReverse(const std::wstring& bindHost, uint16_t port, const std::string& token,
                                const ClientDisplay& display, ServerInfo& info, std::wstring& error) {
    if (!net::AutoBind(bindHost) && !net::IsNumericAddress(bindHost)) {
        error = L"监听地址必须是 IP 地址或 auto";
        return false;
    }
    if (net::AutoBind(bindHost)) {
        // 自动模式下网线链路或链路本地地址（IPv4 169.254 / IPv6 fe80::）缺失时状态变化提示一次。
        static ULONGLONG nextCheck = 0;
        static int linkState = -1, lastSeen = -1;
        if (GetTickCount64() >= nextCheck) {
            nextCheck = GetTickCount64() + 5000;
            const bool v4 = net::HasIPv4LinkLocalAddress();
            const bool v6 = net::HasIPv6LinkLocalAddress();
            const int state = (v4 || v6) ? (v4 && v6 ? 4 : v6 ? 3 : 2) : net::WiredLinkUp() ? 1 : 0;
            // 链路刚恢复时地址还在冲突检测，连续两次相同才提示，避免短暂误报缺地址。
            const bool stable = state == lastSeen;
            lastSeen = state;
            if (stable && state != linkState) {
                static const char* const text[] = {
                    "本机有线网卡没有链路：被控端可能已断电、睡眠，或网线/扩展坞未供电；链路恢复后被控端会自动连入",
                    "网线已接通但本机没有链路本地地址（169.254 / fe80::），请检查网卡设置或选择「网络配置 > 配置网线直连」",
                    "本机已有 169.254 链路地址，被控端可以通过网线连入",
                    "本机已有 IPv6 链路本地地址，新版被控端可免配 IP 直接连入",
                    "本机已有 IPv4/IPv6 链路本地地址，被控端可以通过网线连入"};
                uint64_t mbps = 0;
                if (state >= 2 && net::WiredLinkUp(&mbps) && mbps) LogLine("%s，链路 %llu Mbps", text[state], mbps);
                else LogLine("%s", text[state]);
                linkState = state;
            }
        }
    }
    // 网线拔插或重启后监听地址可能消失；绑定在旧地址上的监听器不再可靠，地址恢复后重新绑定。
    static net::AddressWatch watch(bindHost);
    if (reverseListener_ != INVALID_SOCKET && watch.Lost()) {
        LogLine("监听地址 %s 已从本机网卡移除，关闭监听等待恢复", WideToUtf8(bindHost).c_str());
        CloseReverseListener();
    }
    if (reverseListener_ == INVALID_SOCKET) {
        if (!net::LocalAddressReady(bindHost)) {
            error = Utf8ToWide(net::BindError(bindHost, port, WSAEADDRNOTAVAIL));
            Sleep(1000);
            return false;
        }
        int code = 0;
        reverseListener_ = net::CreateTcpListener(bindHost, port, 1, &code);
        if (reverseListener_ == INVALID_SOCKET) {
            error = Utf8ToWide(net::BindError(bindHost, port, code));
            Sleep(1000);
            return false;
        }
        LogLine("已在 %s:%u 等待被控端连接", WideToUtf8(bindHost).c_str(), port);
    }
    fd_set readable;
    FD_ZERO(&readable); FD_SET(reverseListener_, &readable);
    timeval wait{1, 0};
    const int selected = select(0, &readable, nullptr, nullptr, &wait);
    if (selected == SOCKET_ERROR) {
        error = L"监听连接失败";
        CloseReverseListener();
        return false;
    }
    if (selected == 0) {
        error.clear();
        return false;
    }
    sockaddr_storage peer{};
    int length = sizeof peer;
    socket_ = accept(reverseListener_, reinterpret_cast<sockaddr*>(&peer), &length);
    if (socket_ == INVALID_SOCKET) { error = L"接收连接失败"; return false; }
    if (!net::PeerAllowed(bindHost, reinterpret_cast<const sockaddr*>(&peer), length)) {
        closesocket(socket_);
        socket_ = INVALID_SOCKET;
        error.clear();
        return false;
    }
    net::KeepAlive(socket_);
    wireless_ = RouteIsWireless(reinterpret_cast<const sockaddr*>(&peer));
    return Handshake(token, display, info, error);
}

bool Connection::Handshake(const std::string& token, const ClientDisplay& display,
                            ServerInfo& info, std::wstring& error) {

    BOOL noDelay = TRUE;
    setsockopt(socket_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof noDelay);
    int bufferSize = 8 * 1024 * 1024;
    setsockopt(socket_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bufferSize), sizeof bufferSize);
    DWORD handshakeTimeout = 5000;
    setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&handshakeTimeout), sizeof handshakeTimeout);
    setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&handshakeTimeout), sizeof handshakeTimeout);

    uint8_t type = 0;
    std::vector<uint8_t> payload;
    if (!Read(type, payload) || type != MsgServerHello || payload.size() != 68) {
        error = L"握手失败：服务端没有正确响应";
        return false;
    }
    const uint32_t version = ReadU32(payload.data());
    const bool consent = version == kConsentProtocolVersion;
    if (version != kProtocolVersion && !consent) {
        error = L"协议版本不一致（Windows 端 " + std::to_wstring(version) + L"）";
        return false;
    }
    const std::string context = consent ? kConsentHostProof : "windowsstream-host-v2";
    const auto* hostNonce = payload.data() + 4;
    Writer proof;
    proof.append(context.data(), context.size());
    proof.append(hostNonce, kConsentNonceSize);
    uint8_t expected[32]{};
    if (!HmacSha256(token, proof.bytes.data(), proof.bytes.size(), expected) ||
        !SecureEqual(expected, payload.data() + 36, 32)) {
        error = L"被控端身份验证失败";
        return false;
    }
    uint8_t mac[32]{}, viewerNonce[kConsentNonceSize]{};
    const bool proved = consent
        ? BCryptGenRandom(nullptr, viewerNonce, sizeof viewerNonce, BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0 &&
          ConsentViewerProof(token, hostNonce, viewerNonce, mac)
        : HmacSha256(token, hostNonce, kConsentNonceSize, mac);
    if (!proved) {
        error = L"计算认证码失败";
        return false;
    }
    Writer auth;
    auth.append(mac, sizeof mac);
    auth.u32(version);
    auth.u16(display.viewWidth);
    auth.u16(display.viewHeight);
    auth.u16(display.monitorWidth);
    auth.u16(display.monitorHeight);
    auth.u16(display.refresh);
    auth.u8(wireless_ ? 1 : 0);
    if (consent) auth.append(viewerNonce, sizeof viewerNonce);
    if (!Send(MsgClientAuth, auth.bytes.data(), auth.bytes.size())) {
        error = L"发送连接认证失败";
        return false;
    }
    if (consent && !consent_.Initialize(token, hostNonce, viewerNonce, false)) {
        error = L"无法建立 UAC 加密连接";
        return false;
    }

    if (!Read(type, payload) || type != MsgAuthResult || payload.empty() || payload[0] != 1 || payload.size() < 7) {
        error = consent ? L"UAC 加密连接认证失败" : L"认证失败：token 不匹配";
        return false;
    }
    info.width = ReadU16(payload.data() + 1);
    info.height = ReadU16(payload.data() + 3);
    info.fps = ReadU16(payload.data() + 5);

    DWORD receiveTimeout = 10000;
    setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&receiveTimeout), sizeof receiveTimeout);
    return true;
}

bool Connection::ReadExact(void* buffer, size_t size) {
    auto p = static_cast<char*>(buffer);
    while (size > 0) {
        int n = recv(socket_, p, static_cast<int>(std::min<size_t>(size, 1 << 20)), 0);
        if (n <= 0) {
            ControllerTrace().Event("套接字读结束（错误码/待收字节）", n ? WSAGetLastError() : 0, size);
            return false;
        }
        p += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

bool Connection::Read(uint8_t& type, std::vector<uint8_t>& payload) {
    uint8_t header[5];
    if (!ReadExact(header, sizeof header)) {
        return false;
    }
    uint32_t length = ReadU32(header);
    if (length > 32 * 1024 * 1024 + (consent_.Active() ? kConsentRecordOverhead : 0)) {
        LogLine("消息过大：%u 字节", length);
        return false;
    }
    type = header[4];
    payload.resize(length);
    if (length && !ReadExact(payload.data(), length)) return false;
    return !consent_.Active() || (type == MsgConsentRecord && consent_.Open(type, payload));
}

bool Connection::Send(uint8_t type, const void* data, size_t size) {
    std::lock_guard lock(sendMutex_);
    std::vector<uint8_t> sealed;
    if (consent_.Active()) {
        if (!consent_.Seal(type, data, size, sealed)) return false;
        type = MsgConsentRecord;
        data = sealed.data();
        size = sealed.size();
    }
    std::vector<uint8_t> frame(5 + size);
    frame[0] = static_cast<uint8_t>(size);
    frame[1] = static_cast<uint8_t>(size >> 8);
    frame[2] = static_cast<uint8_t>(size >> 16);
    frame[3] = static_cast<uint8_t>(size >> 24);
    frame[4] = type;
    if (size > 0) {
        memcpy(frame.data() + 5, data, size);
    }
    const char* p = reinterpret_cast<const char*>(frame.data());
    size_t remaining = frame.size();
    while (remaining > 0) {
        int n = send(socket_, p, static_cast<int>(remaining), 0);
        if (n <= 0) {
            ControllerTrace().Event("套接字发送失败（类型/错误码/待发字节）", type, n ? WSAGetLastError() : 0, remaining);
            return false;
        }
        p += n;
        remaining -= static_cast<size_t>(n);
    }
    return true;
}

void Connection::Shutdown() {
    if (socket_ != INVALID_SOCKET) {
        shutdown(socket_, SD_BOTH);
    }
}
