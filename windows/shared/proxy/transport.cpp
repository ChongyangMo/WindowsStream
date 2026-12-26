#include "transport.h"
#include "../net_health.h"
#include <array>
#include <cstring>

namespace proxy {
namespace {
constexpr uint32_t kMaxTunnelRecord = 256 * 1024;
}

Peer Tasks::Track(SOCKET socket) {
    if (socket == INVALID_SOCKET) return {};
    auto peer = std::make_shared<Socket>(socket);
    std::lock_guard lock(mutex_);
    if (!running) return {};
    std::erase_if(sockets_, [](const auto& item) { return item.expired(); });
    sockets_.push_back(peer);
    return peer;
}

bool Tasks::Watch(const Peer& peer) {
    std::lock_guard lock(mutex_);
    if (!running || !peer) return false;
    std::erase_if(sockets_, [](const auto& item) { return item.expired(); });
    sockets_.push_back(peer);
    return true;
}

bool Tasks::Run(std::function<void()> work) {
    std::lock_guard lock(mutex_);
    if (!running) return false;
    std::erase_if(tasks_, [](Task& task) {
        if (!task.done->load()) return false;
        task.thread.join(); return true;
    });
    if (tasks_.size() >= 256) return false;
    auto done = std::make_shared<std::atomic<bool>>(false);
    tasks_.push_back({std::thread([work = std::move(work), done] {
        try { work(); } catch (...) { LogLine("代理任务异常结束"); }
        *done = true;
    }), done});
    return true;
}

void Tasks::Stop() {
    std::vector<Task> tasks;
    {
        std::lock_guard lock(mutex_);
        running = false;
        for (const auto& item : sockets_) if (auto socket = item.lock()) shutdown(socket->value, SD_BOTH);
        tasks.swap(tasks_);
    }
    for (auto& task : tasks) if (task.thread.joinable()) task.thread.join();
    std::lock_guard lock(mutex_);
    sockets_.clear();
}

void Timeout(SOCKET socket, DWORD milliseconds) {
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&milliseconds), sizeof milliseconds);
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&milliseconds), sizeof milliseconds);
    net::KeepAlive(socket);
    BOOL enabled = TRUE;
    setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&enabled), sizeof enabled);
}

bool Read(SOCKET socket, void* data, size_t size) {
    auto cursor = static_cast<char*>(data);
    while (size) {
        int count = recv(socket, cursor, static_cast<int>(std::min<size_t>(size, 65536)), 0);
        if (count <= 0) return false;
        cursor += count; size -= count;
    }
    return true;
}

bool Send(SOCKET socket, const void* data, size_t size) {
    auto cursor = static_cast<const char*>(data);
    while (size) {
        int count = send(socket, cursor, static_cast<int>(std::min<size_t>(size, 65536)), 0);
        if (count <= 0) return false;
        cursor += count; size -= count;
    }
    return true;
}

bool Text(SOCKET socket, const std::string& text) { return Send(socket, text.data(), text.size()); }

bool ReadHttpHeader(SOCKET socket, std::string& header, size_t maxBytes, ULONGLONG deadline) {
    char buffer[2048];
    while (header.size() < maxBytes && GetTickCount64() < deadline) {
        const size_t remaining = maxBytes - header.size();
        const int want = static_cast<int>(std::min(remaining, sizeof buffer));
        const int peeked = recv(socket, buffer, want, MSG_PEEK);
        if (peeked <= 0) return false;
        const size_t previousSize = header.size();
        header.append(buffer, static_cast<size_t>(peeked));
        const size_t searchFrom = previousSize >= 3 ? previousSize - 3 : 0;
        const size_t end = header.find("\r\n\r\n", searchFrom);
        if (end != std::string::npos) {
            const size_t consume = (end + 4) - previousSize;
            header.resize(end + 4);
            // 仅校验请求头内部是否含空字节，避免误拦截紧随 \r\n\r\n 后的二进制请求体。
            if (std::memchr(buffer, '\0', consume)) return false;
            return Read(socket, buffer, consume);
        }
        if (std::memchr(buffer, '\0', static_cast<size_t>(peeked))) return false;
        if (!Read(socket, buffer, static_cast<size_t>(peeked))) return false;
    }
    return false;
}

bool Ready(SOCKET socket, bool write, unsigned milliseconds) {
    fd_set ready; FD_ZERO(&ready); FD_SET(socket, &ready);
    timeval wait{static_cast<long>(milliseconds / 1000), static_cast<long>(milliseconds % 1000 * 1000)};
    return select(0, write ? nullptr : &ready, write ? &ready : nullptr, nullptr, &wait) > 0;
}

Peer Listen(Tasks& tasks, const std::wstring& host, uint16_t port, int* error) {
    SOCKET listener = net::CreateTcpListener(host, port, 64, error);
    if (listener == INVALID_SOCKET) return {};
    return tasks.Track(listener);
}

Peer Connect(Tasks& tasks, const std::wstring& host, uint16_t port, uint8_t& error, const AddressFilter& filter) {
    error = 4;
    const auto deadline = GetTickCount64() + 6000;
    const auto tryConnect = [&](int family, const sockaddr* target, int targetLength) -> Peer {
        if (filter && !filter(target, targetLength)) {
            error = 2;  // 规则禁止连接
            return {};
        }
        auto peer = tasks.Track(socket(family, SOCK_STREAM, IPPROTO_TCP));
        if (!peer) return {};
        u_long nonblocking = 1; ioctlsocket(peer->value, FIONBIO, &nonblocking);
        int result = connect(peer->value, target, targetLength);
        if (result && WSAGetLastError() != WSAEWOULDBLOCK) return {};
        while (result && tasks.running && GetTickCount64() < deadline) {
            fd_set writable, failed; FD_ZERO(&writable); FD_ZERO(&failed);
            FD_SET(peer->value, &writable); FD_SET(peer->value, &failed);
            timeval wait{0, 200000};
            int selected = select(0, nullptr, &writable, &failed, &wait);
            if (selected == SOCKET_ERROR) break;
            if (!selected) continue;
            int code = 0, length = sizeof code;
            if (!getsockopt(peer->value, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&code), &length) && !code) result = 0;
            else error = code == WSAECONNREFUSED ? 5 : code == WSAENETUNREACH ? 3 : 4;
            break;
        }
        if (!result && tasks.running) {
            nonblocking = 0; ioctlsocket(peer->value, FIONBIO, &nonblocking);
            Timeout(peer->value, 10000); error = 0;
            return peer;
        }
        return {};
    };
    sockaddr_storage numeric{};
    int numericLength = 0;
    if (net::ParseEndpoint(host, port, numeric, numericLength)) {
        return tryConnect(numeric.ss_family, reinterpret_cast<const sockaddr*>(&numeric), numericLength);
    }
    ADDRINFOEXW hints{}; hints.ai_socktype = SOCK_STREAM; hints.ai_protocol = IPPROTO_TCP;
    ADDRINFOEXW* addresses = nullptr;
    OVERLAPPED lookup{}; lookup.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!lookup.hEvent) return {};
    HANDLE cancel = nullptr;
    const auto service = std::to_wstring(port);
    int resolved = GetAddrInfoExW(host.c_str(), service.c_str(), NS_ALL, nullptr, &hints, &addresses, nullptr, &lookup, nullptr, &cancel);
    if (resolved == WSA_IO_PENDING) {
        while (WaitForSingleObject(lookup.hEvent, 200) == WAIT_TIMEOUT) {
            if (!tasks.running || GetTickCount64() >= deadline) { GetAddrInfoExCancel(&cancel); break; }
        }
        WaitForSingleObject(lookup.hEvent, INFINITE);
        resolved = GetAddrInfoExOverlappedResult(&lookup);
    }
    CloseHandle(lookup.hEvent);
    if (resolved) { if (addresses) FreeAddrInfoExW(addresses); return {}; }
    Peer connected;
    bool anyDenied = false;
    for (auto address = addresses; address && tasks.running && GetTickCount64() < deadline; address = address->ai_next) {
        if (filter && !filter(address->ai_addr, static_cast<int>(address->ai_addrlen))) {
            anyDenied = true;
            continue;
        }
        connected = tryConnect(address->ai_family, address->ai_addr, static_cast<int>(address->ai_addrlen));
        if (connected) break;
    }
    if (!connected && anyDenied && error == 4) error = 2;
    FreeAddrInfoExW(addresses);
    return connected;
}

void Relay(Tasks& tasks, SOCKET left, SOCKET right) {
    struct Direction {
        SOCKET from, to;
        std::array<char, 65536> bytes{};
        size_t begin = 0, end = 0;
        bool eof = false, closed = false;
    };
    Direction directions[2]{{left, right}, {right, left}};
    u_long nonblocking = 1;
    ioctlsocket(left, FIONBIO, &nonblocking); ioctlsocket(right, FIONBIO, &nonblocking);
    while (tasks.running) {
        fd_set readable, writable; FD_ZERO(&readable); FD_ZERO(&writable);
        bool finished = true;
        for (auto& d : directions) {
            if (d.eof && d.begin == d.end && !d.closed) { shutdown(d.to, SD_SEND); d.closed = true; }
            if (!d.closed) finished = false;
            if (!d.eof && d.end == 0) FD_SET(d.from, &readable);
            if (d.begin != d.end) FD_SET(d.to, &writable);
        }
        if (finished) break;
        timeval wait{0, 200000};
        int selected = select(0, &readable, &writable, nullptr, &wait);
        if (selected == SOCKET_ERROR) break;
        for (auto& d : directions) {
            if (FD_ISSET(d.from, &readable)) {
                int count = recv(d.from, d.bytes.data(), static_cast<int>(d.bytes.size()), 0);
                if (count > 0) d.end = count;
                else if (!count) d.eof = true;
                else if (WSAGetLastError() != WSAEWOULDBLOCK) return;
            }
            if (FD_ISSET(d.to, &writable)) {
                int count = send(d.to, d.bytes.data() + d.begin, static_cast<int>(d.end - d.begin), 0);
                if (count > 0) { d.begin += count; if (d.begin == d.end) d.begin = d.end = 0; }
                else if (count == 0 || WSAGetLastError() != WSAEWOULDBLOCK) return;
            }
        }
    }
}

bool TunnelSend(Channel& channel, const void* data, size_t size) {
    if (!channel.Valid()) return false;
    if (!channel.Encrypted()) return Send(channel.Raw(), data, size);
    const auto* cursor = static_cast<const uint8_t*>(data);
    while (size > 0) {
        const size_t chunk = std::min<size_t>(size, 65536);
        std::vector<uint8_t> sealed;
        if (!channel.cipher->SealChunk(cursor, chunk, sealed)) return false;
        uint8_t hdr[4]{};
        const uint32_t len = static_cast<uint32_t>(sealed.size());
        hdr[0] = static_cast<uint8_t>(len);
        hdr[1] = static_cast<uint8_t>(len >> 8);
        hdr[2] = static_cast<uint8_t>(len >> 16);
        hdr[3] = static_cast<uint8_t>(len >> 24);
        if (!Send(channel.Raw(), hdr, sizeof hdr) || !Send(channel.Raw(), sealed.data(), sealed.size())) return false;
        cursor += chunk;
        size -= chunk;
    }
    return true;
}

bool TunnelSendEof(Channel& channel) {
    if (!channel.Valid()) return false;
    if (!channel.Encrypted()) return shutdown(channel.Raw(), SD_SEND) == 0;
    const uint8_t zero[4]{};
    return Send(channel.Raw(), zero, sizeof zero);
}

bool TunnelReadChunk(Channel& channel, std::vector<uint8_t>& out, bool& eof) {
    eof = false;
    out.clear();
    if (!channel.Valid()) return false;
    if (!channel.Encrypted()) {
        out.resize(65536);
        const int n = recv(channel.Raw(), reinterpret_cast<char*>(out.data()), static_cast<int>(out.size()), 0);
        if (n == 0) { eof = true; out.clear(); return true; }
        if (n < 0) { out.clear(); return false; }
        out.resize(static_cast<size_t>(n));
        return true;
    }
    uint8_t hdr[4]{};
    if (!Read(channel.Raw(), hdr, sizeof hdr)) return false;
    const uint32_t len = ReadU32(hdr);
    if (len == 0) { eof = true; return true; }
    if (len < kGcmTagSize || len > kMaxTunnelRecord + kGcmTagSize) return false;
    std::vector<uint8_t> sealed(len);
    if (!Read(channel.Raw(), sealed.data(), len)) return false;
    return channel.cipher->OpenChunk(sealed.data(), sealed.size(), out);
}

bool TunnelRead(Channel& channel, void* data, size_t size) {
    if (!channel.Valid()) return false;
    if (!channel.Encrypted()) return Read(channel.Raw(), data, size);
    auto* out = static_cast<uint8_t*>(data);
    while (size > 0) {
        if (channel.readPos < channel.readBuf.size()) {
            const size_t avail = channel.readBuf.size() - channel.readPos;
            const size_t take = std::min(avail, size);
            std::memcpy(out, channel.readBuf.data() + channel.readPos, take);
            channel.readPos += take;
            out += take;
            size -= take;
            if (channel.readPos == channel.readBuf.size()) {
                channel.readBuf.clear();
                channel.readPos = 0;
            }
            continue;
        }
        bool eof = false;
        if (!TunnelReadChunk(channel, channel.readBuf, eof) || eof) return false;
        channel.readPos = 0;
    }
    return true;
}

void RelayTunnel(Tasks& tasks, SOCKET plain, Channel& tunnel) {
    if (!tunnel.Encrypted()) {
        Relay(tasks, plain, tunnel.Raw());
        return;
    }
    // 加密隧道流采用双向阻塞转发（先刷出已解密的缓冲），支持精确半关闭与零死锁背压。
    Timeout(plain, 60000);
    Timeout(tunnel.Raw(), 60000);
    if (tunnel.readPos < tunnel.readBuf.size()) {
        if (!Send(plain, tunnel.readBuf.data() + tunnel.readPos, tunnel.readBuf.size() - tunnel.readPos)) return;
        tunnel.readBuf.clear();
        tunnel.readPos = 0;
    }

    std::atomic<bool> failed{false};
    std::thread plainToTunnel([&] {
        std::array<uint8_t, 32768> buf{};
        while (tasks.running && !failed) {
            const int n = recv(plain, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0);
            if (n > 0) {
                if (!TunnelSend(tunnel, buf.data(), static_cast<size_t>(n))) { failed = true; break; }
            } else if (n == 0) {
                TunnelSendEof(tunnel);
                break;
            } else {
                const int err = WSAGetLastError();
                if (err == WSAETIMEDOUT && tasks.running && !failed) continue;
                failed = true;
                break;
            }
        }
        if (failed) {
            shutdown(tunnel.Raw(), SD_BOTH);
            shutdown(plain, SD_BOTH);
        }
    });

    std::vector<uint8_t> chunk;
    while (tasks.running && !failed) {
        bool eof = false;
        if (!TunnelReadChunk(tunnel, chunk, eof)) {
            const int err = WSAGetLastError();
            if (err == WSAETIMEDOUT && tasks.running && !failed) continue;
            failed = true;
            break;
        }
        if (eof) {
            shutdown(plain, SD_SEND);
            break;
        }
        if (!chunk.empty() && !Send(plain, chunk.data(), chunk.size())) {
            failed = true;
            break;
        }
    }
    if (failed) {
        shutdown(tunnel.Raw(), SD_BOTH);
        shutdown(plain, SD_BOTH);
    }
    if (plainToTunnel.joinable()) plainToTunnel.join();
}
}
