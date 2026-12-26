#include "channel.h"
#include "../shared/crypto.h"
#include "../shared/net_health.h"
#include <bcrypt.h>
#include <ws2tcpip.h>

std::atomic<SOCKET> HostChannel::listener_{INVALID_SOCKET};

void HostChannel::CloseListener() {
    const SOCKET s = listener_.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET) closesocket(s);
}

namespace {
void SetTimeout(SOCKET socket, DWORD milliseconds) {
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&milliseconds), sizeof milliseconds);
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&milliseconds), sizeof milliseconds);
}
}

HostChannel::~HostChannel() {
    const SOCKET s = socket_.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET) closesocket(s);
}

std::wstring HostChannel::LocalAddress() const {
    const SOCKET s = socket_.load();
    if (s == INVALID_SOCKET) return {};
    sockaddr_storage address{};
    int length = sizeof address;
    if (getsockname(s, reinterpret_cast<sockaddr*>(&address), &length) != 0) return {};
    return net::FormatAddress(reinterpret_cast<const sockaddr*>(&address), length);
}

bool HostChannel::Open(const HostConfig& config, const std::wstring& controller, std::atomic<bool>& running,
                       std::atomic<unsigned>& progress) {
    SOCKET opened = INVALID_SOCKET;
    if (config.reverse) {
        if (controller.empty()) return false;
        sockaddr_storage address{};
        int addressLength = 0;
        if (!net::ParseEndpoint(controller, config.port, address, addressLength)) {
            LogLine("连接地址无效：%s", WideToUtf8(controller).c_str());
            return false;
        }
        SOCKET socket = ::socket(address.ss_family, SOCK_STREAM, IPPROTO_TCP);
        if (socket == INVALID_SOCKET) return false;
        u_long nonBlocking = 1;
        ioctlsocket(socket, FIONBIO, &nonBlocking);
        int result = connect(socket, reinterpret_cast<const sockaddr*>(&address), addressLength);
        if (result == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) {
            closesocket(socket);
            return false;
        }
        fd_set writable, failed;
        FD_ZERO(&writable); FD_ZERO(&failed);
        FD_SET(socket, &writable); FD_SET(socket, &failed);
        timeval wait{1, 0};
        int error = 0;
        int length = sizeof error;
        if (!running || select(0, nullptr, &writable, &failed, &wait) <= 0 ||
            FD_ISSET(socket, &failed) || getsockopt(socket, SOL_SOCKET, SO_ERROR,
            reinterpret_cast<char*>(&error), &length) != 0 || error != 0) {
            closesocket(socket);
            return false;
        }
        nonBlocking = 0;
        ioctlsocket(socket, FIONBIO, &nonBlocking);
        opened = socket;
    } else {
        SOCKET listener = listener_.load();
        if (listener == INVALID_SOCKET) {
            int code = 0;
            listener = net::CreateTcpListener(config.bindHost, config.port, 1, &code);
            if (listener == INVALID_SOCKET) {
                LogLine("监听端口失败：%d", code);
                return false;
            }
            listener_.store(listener);
        }
        net::AddressWatch addressWatch(config.bindHost);
        while (running) {
            progress.fetch_add(1, std::memory_order_relaxed);
            if (addressWatch.Lost()) {
                LogLine("被控端监听地址 %s 已丢失，等待网卡恢复后重新监听", WideToUtf8(config.bindHost).c_str());
                CloseListener();
                break;
            }
            fd_set readable;
            FD_ZERO(&readable); FD_SET(listener, &readable);
            timeval wait{0, 250000};
            const int selected = select(0, &readable, nullptr, nullptr, &wait);
            if (selected == SOCKET_ERROR) { CloseListener(); break; }
            if (selected > 0) {
                opened = accept(listener, nullptr, nullptr);
                break;
            }
        }
    }
    if (opened == INVALID_SOCKET) return false;
    BOOL noDelay = TRUE;
    setsockopt(opened, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof noDelay);
    net::KeepAlive(opened);
    SetTimeout(opened, 5000);
    socket_.store(opened);
    return true;
}

bool HostChannel::Authenticate(const std::string& token, int width, int height, int fps, bool consent) {
    uint8_t nonce[kConsentNonceSize]{};
    if (!RandomBytes(nonce, sizeof nonce)) return false;

    EcdhKeyPair ecdh;
    uint8_t hostPublic[kEcdhPublicKeySize]{};
    const auto version = consent ? kConsentProtocolVersion : kStreamEncryptedVersion;

    Writer hello;
    hello.u32(version);
    hello.append(nonce, sizeof nonce);
    uint8_t serverProof[32]{};
    if (consent) {
        const std::string context = kConsentHostProof;
        Writer proof;
        proof.append(context.data(), context.size());
        proof.append(nonce, sizeof nonce);
        if (!HmacSha256(token, proof.bytes.data(), proof.bytes.size(), serverProof)) return false;
    } else {
        if (!ecdh.Generate() || !ecdh.ExportPublic(hostPublic) ||
            !StreamHostProofV4(token, nonce, hostPublic, serverProof)) return false;
        hello.append(hostPublic, sizeof hostPublic);
    }
    hello.append(serverProof, sizeof serverProof);
    if (!Send(MsgServerHello, hello)) return false;

    uint8_t type = 0;
    std::vector<uint8_t> payload;
    uint8_t expected[32]{};
    constexpr size_t authSize = 47;
    const size_t expectedSize = consent
        ? authSize + kConsentNonceSize
        : authSize + kConsentNonceSize + kEcdhPublicKeySize;
    bool ok = Read(type, payload) && type == MsgClientAuth && payload.size() == expectedSize &&
              ReadU32(payload.data() + 32) == version;
    if (ok && consent) {
        const auto* viewerNonce = payload.data() + authSize;
        ok = ConsentViewerProof(token, nonce, viewerNonce, expected) &&
             SecureEqual(expected, payload.data(), 32) &&
             consent_.Initialize(token, nonce, viewerNonce, true);
    } else if (ok) {
        const auto* viewerNonce = payload.data() + authSize;
        const auto* viewerPublic = payload.data() + authSize + kConsentNonceSize;
        uint8_t sharedSecret[32]{};
        ok = StreamViewerProofV4(token, nonce, hostPublic, viewerNonce, viewerPublic, expected) &&
             SecureEqual(expected, payload.data(), 32) &&
             ecdh.DeriveSharedSecret(viewerPublic, sharedSecret) &&
             consent_.InitializeWithSecret(token, nonce, viewerNonce, sharedSecret, sizeof sharedSecret,
                 "windowsstream-host-write-v4", "windowsstream-viewer-write-v4", true);
        SecureZeroMemory(sharedSecret, sizeof sharedSecret);
    }

    Writer result;
    result.u8(ok ? 1 : 0);
    result.u16(static_cast<uint16_t>(width));
    result.u16(static_cast<uint16_t>(height));
    result.u16(static_cast<uint16_t>(fps));
    if (!Send(MsgAuthResult, result) || !ok) {
        LogLine("连接认证失败");
        return false;
    }
    SetTimeout(socket_.load(), 5000);
    return true;
}

bool HostChannel::ReadExact(void* data, size_t size) {
    const SOCKET s = socket_.load();
    if (s == INVALID_SOCKET) return false;
    auto* cursor = static_cast<char*>(data);
    while (size) {
        int received = recv(s, cursor, static_cast<int>(size), 0);
        if (received <= 0) return false;
        cursor += received;
        size -= received;
    }
    return true;
}

bool HostChannel::Read(uint8_t& type, std::vector<uint8_t>& payload) {
    uint8_t header[5]{};
    if (!ReadExact(header, sizeof header)) return false;
    const uint32_t length = ReadU32(header);
    if (length > 4 * 1024 * 1024 + (consent_.Active() ? kConsentRecordOverhead : 0)) {
        LogLine("拒绝过大的控制消息：%u 字节", length);
        return false;
    }
    type = header[4];
    payload.resize(length);
    if (length && !ReadExact(payload.data(), length)) return false;
    return !consent_.Active() || (type == MsgConsentRecord && consent_.Open(type, payload));
}

bool HostChannel::Send(uint8_t type, const Writer& payload) {
    if (payload.bytes.size() > 32 * 1024 * 1024) return false;
    std::lock_guard lock(sendMutex_);
    const SOCKET s = socket_.load();
    if (s == INVALID_SOCKET) return false;
    const auto* data = &payload.bytes;
    std::vector<uint8_t> sealed;
    if (consent_.Active()) {
        if (!consent_.Seal(type, data->data(), data->size(), sealed)) return false;
        type = MsgConsentRecord;
        data = &sealed;
    }
    Writer frame;
    frame.u32(static_cast<uint32_t>(data->size()));
    frame.u8(type);
    frame.append(data->data(), data->size());
    const char* cursor = reinterpret_cast<const char*>(frame.bytes.data());
    size_t remaining = frame.bytes.size();
    while (remaining) {
        int sent = send(s, cursor, static_cast<int>(remaining), 0);
        if (sent <= 0) return false;
        cursor += sent;
        remaining -= sent;
    }
    return true;
}

void HostChannel::Shutdown() {
    const SOCKET s = socket_.load();
    if (s != INVALID_SOCKET) shutdown(s, SD_BOTH);
}
