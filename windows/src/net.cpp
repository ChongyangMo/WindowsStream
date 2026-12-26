#include "net.h"
#include "diagnostics/freeze_trace.h"
#include "../shared/crypto.h"
#include "../shared/net_health.h"

#include <bcrypt.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <memory>

std::atomic<SOCKET> Connection::reverseListener_{INVALID_SOCKET};

void Connection::CloseReverseListener() {
    const SOCKET s = reverseListener_.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET) closesocket(s);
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
    const SOCKET s = socket_.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET) {
        closesocket(s);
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
    SOCKET opened = socket(result->ai_family, result->ai_socktype, result->ai_protocol);
    if (opened == INVALID_SOCKET) {
        FreeAddrInfoW(result);
        error = L"创建套接字失败";
        return false;
    }

    // 非阻塞连接 + 3 秒超时，之后切回阻塞模式。
    u_long nonBlocking = 1;
    ioctlsocket(opened, FIONBIO, &nonBlocking);
    connect(opened, result->ai_addr, static_cast<int>(result->ai_addrlen));
    FreeAddrInfoW(result);
    fd_set writable, failed;
    FD_ZERO(&writable);
    FD_ZERO(&failed);
    FD_SET(opened, &writable);
    FD_SET(opened, &failed);
    timeval timeout{3, 0};
    if (select(0, nullptr, &writable, &failed, &timeout) <= 0 || FD_ISSET(opened, &failed)) {
        closesocket(opened);
        error = L"连接 " + host + L":" + std::to_wstring(port) + L" 失败（Windows 端 WindowsStream 是否在运行？）";
        return false;
    }
    nonBlocking = 0;
    ioctlsocket(opened, FIONBIO, &nonBlocking);
    net::KeepAlive(opened);

    int socketError = 0;
    int errorLength = sizeof socketError;
    if (getsockopt(opened, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&socketError), &errorLength) != 0 || socketError) {
        closesocket(opened);
        error = L"连接被控端失败";
        return false;
    }
    socket_.store(opened);
    return Handshake(token, display, info, error);
}

bool Connection::AcceptReverse(const std::wstring& bindHost, uint16_t port, const std::string& token,
                               const ClientDisplay& display, ServerInfo& info, std::wstring& error) {
    if (!net::AutoBind(bindHost) && !net::IsNumericAddress(bindHost)) {
        error = L"监听地址必须是 IP 地址或 auto";
        return false;
    }
    if (net::AutoBind(bindHost)) {
        static ULONGLONG nextCheck = 0;
        static std::wstring previous;
        if (GetTickCount64() >= nextCheck) {
            nextCheck = GetTickCount64() + 5000;
            std::wstring addresses;
            for (const auto& link : net::DirectLinks()) {
                for (const auto& ip : link.ipv4) {
                    wchar_t text[INET_ADDRSTRLEN]{};
                    if (!InetNtopW(AF_INET, &ip.address, text, INET_ADDRSTRLEN)) continue;
                    if (!addresses.empty()) addresses += L"，";
                    addresses += std::wstring(text) + L"/" + std::to_wstring(ip.prefix);
                }
                if (link.ipv6.sin6_family == AF_INET6) {
                    if (!addresses.empty()) addresses += L"，";
                    addresses += net::FormatAddress(reinterpret_cast<const sockaddr*>(&link.ipv6), sizeof link.ipv6);
                }
            }
            const auto state = !addresses.empty() ? L"有线直连地址：" + addresses :
                net::WiredLinkUp() ? L"网线已接通，等待可用的直连地址" : L"等待有线网卡恢复连接";
            if (state != previous) {
                LogLine("%s", WideToUtf8(state).c_str());
                previous = state;
            }
        }
    }
    // 网线拔插或配置地址变更时重建 AddressWatch 与监听器。
    static std::wstring watchedBind;
    static std::unique_ptr<net::AddressWatch> watch;
    if (!watch || watchedBind != bindHost) {
        CloseReverseListener();
        watchedBind = bindHost;
        watch = std::make_unique<net::AddressWatch>(bindHost);
    }
    SOCKET listener = reverseListener_.load();
    if (listener != INVALID_SOCKET && watch->Lost()) {
        LogLine("监听地址 %s 已从本机网卡移除，关闭监听等待恢复", WideToUtf8(bindHost).c_str());
        CloseReverseListener();
        listener = INVALID_SOCKET;
    }
    if (listener == INVALID_SOCKET) {
        if (!net::LocalAddressReady(bindHost)) {
            error = Utf8ToWide(net::BindError(bindHost, port, WSAEADDRNOTAVAIL));
            Sleep(1000);
            return false;
        }
        int code = 0;
        listener = net::CreateTcpListener(bindHost, port, 1, &code);
        if (listener == INVALID_SOCKET) {
            error = Utf8ToWide(net::BindError(bindHost, port, code));
            Sleep(1000);
            return false;
        }
        reverseListener_.store(listener);
        LogLine("已在 %s:%u 等待被控端连接", WideToUtf8(bindHost).c_str(), port);
    }
    fd_set readable;
    FD_ZERO(&readable); FD_SET(listener, &readable);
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
    SOCKET accepted = accept(listener, reinterpret_cast<sockaddr*>(&peer), &length);
    if (accepted == INVALID_SOCKET) { error = L"接收连接失败"; return false; }
    if (!net::PeerAllowed(bindHost, reinterpret_cast<const sockaddr*>(&peer), length, accepted)) {
        closesocket(accepted);
        error.clear();
        return false;
    }
    net::KeepAlive(accepted);
    socket_.store(accepted);
    wireless_ = RouteIsWireless(reinterpret_cast<const sockaddr*>(&peer));
    if (!Handshake(token, display, info, error)) return false;
    const auto address = net::FormatAddress(reinterpret_cast<const sockaddr*>(&peer), length);
    LogLine("被控端已通过认证，来源地址：%s（%s）", WideToUtf8(address).c_str(),
            consentSession_ ? "UAC 加密会话" : consent_.Active() ? "全链路加密 v4" : "兼容模式 v2");
    return true;
}

bool Connection::Handshake(const std::string& token, const ClientDisplay& display,
                           ServerInfo& info, std::wstring& error) {
    const SOCKET s = socket_.load();
    if (s == INVALID_SOCKET) {
        error = L"套接字未打开";
        return false;
    }
    BOOL noDelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof noDelay);
    int bufferSize = 8 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bufferSize), sizeof bufferSize);
    DWORD handshakeTimeout = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&handshakeTimeout), sizeof handshakeTimeout);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&handshakeTimeout), sizeof handshakeTimeout);

    uint8_t type = 0;
    std::vector<uint8_t> payload;
    if (!Read(type, payload) || type != MsgServerHello || payload.size() < 4) {
        error = L"握手失败：服务端没有正确响应";
        return false;
    }
    const uint32_t version = ReadU32(payload.data());
    const bool consent = version == kConsentProtocolVersion;
    const bool streamV4 = version == kStreamEncryptedVersion;
    if (version != kProtocolVersion && !consent && !streamV4) {
        error = L"协议版本不一致（Windows 端 " + std::to_wstring(version) + L"）";
        return false;
    }
    const size_t expectedHello = streamV4 ? (4 + kConsentNonceSize + kEcdhPublicKeySize + 32) : 68;
    if (payload.size() != expectedHello) {
        error = L"握手失败：服务端握手长度异常";
        return false;
    }

    const auto* hostNonce = payload.data() + 4;
    uint8_t expected[32]{};
    if (streamV4) {
        const auto* hostPublic = payload.data() + 4 + kConsentNonceSize;
        const auto* hostProof = hostPublic + kEcdhPublicKeySize;
        if (!StreamHostProofV4(token, hostNonce, hostPublic, expected) || !SecureEqual(expected, hostProof, 32)) {
            error = L"被控端身份验证失败";
            return false;
        }
        EcdhKeyPair ecdh;
        uint8_t viewerNonce[kConsentNonceSize]{};
        uint8_t viewerPublic[kEcdhPublicKeySize]{};
        uint8_t mac[32]{};
        uint8_t sharedSecret[32]{};
        if (!RandomBytes(viewerNonce, sizeof viewerNonce) || !ecdh.Generate() || !ecdh.ExportPublic(viewerPublic) ||
            !StreamViewerProofV4(token, hostNonce, hostPublic, viewerNonce, viewerPublic, mac) ||
            !ecdh.DeriveSharedSecret(hostPublic, sharedSecret)) {
            SecureZeroMemory(sharedSecret, sizeof sharedSecret);
            error = L"协商全链路加密密钥失败";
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
        auth.append(viewerNonce, sizeof viewerNonce);
        auth.append(viewerPublic, sizeof viewerPublic);
        if (!Send(MsgClientAuth, auth.bytes.data(), auth.bytes.size())) {
            SecureZeroMemory(sharedSecret, sizeof sharedSecret);
            error = L"发送连接认证失败";
            return false;
        }
        const bool cipherReady = consent_.InitializeWithSecret(token, hostNonce, viewerNonce, sharedSecret, sizeof sharedSecret,
            "windowsstream-host-write-v4", "windowsstream-viewer-write-v4", false);
        SecureZeroMemory(sharedSecret, sizeof sharedSecret);
        if (!cipherReady) {
            error = L"无法建立全链路加密连接";
            return false;
        }
        consentSession_ = false;
    } else {
        const std::string context = consent ? kConsentHostProof : "windowsstream-host-v2";
        Writer proof;
        proof.append(context.data(), context.size());
        proof.append(hostNonce, kConsentNonceSize);
        if (!HmacSha256(token, proof.bytes.data(), proof.bytes.size(), expected) ||
            !SecureEqual(expected, payload.data() + 36, 32)) {
            error = L"被控端身份验证失败";
            return false;
        }
        uint8_t mac[32]{}, viewerNonce[kConsentNonceSize]{};
        const bool proved = consent
            ? RandomBytes(viewerNonce, sizeof viewerNonce) && ConsentViewerProof(token, hostNonce, viewerNonce, mac)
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
        consentSession_ = consent;
    }

    if (!Read(type, payload) || type != MsgAuthResult || payload.empty() || payload[0] != 1 || payload.size() < 7) {
        error = consent ? L"UAC 加密连接认证失败" : L"认证失败：token 不匹配";
        return false;
    }
    info.width = ReadU16(payload.data() + 1);
    info.height = ReadU16(payload.data() + 3);
    info.fps = ReadU16(payload.data() + 5);

    DWORD receiveTimeout = 10000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&receiveTimeout), sizeof receiveTimeout);
    return true;
}

bool Connection::ReadExact(void* buffer, size_t size) {
    const SOCKET s = socket_.load();
    if (s == INVALID_SOCKET) return false;
    auto p = static_cast<char*>(buffer);
    while (size > 0) {
        int n = recv(s, p, static_cast<int>(std::min<size_t>(size, 1 << 20)), 0);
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
    const SOCKET s = socket_.load();
    if (s == INVALID_SOCKET) return false;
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
        int n = send(s, p, static_cast<int>(remaining), 0);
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
    const SOCKET s = socket_.load();
    if (s != INVALID_SOCKET) {
        shutdown(s, SD_BOTH);
    }
}
