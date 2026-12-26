#pragma once
#include "../common.h"
#include "../consent_cipher.h"
#include <deque>
#include <functional>
#include <memory>
#include <thread>

namespace proxy {
struct Socket {
    explicit Socket(SOCKET value) : value(value) {}
    ~Socket() { if (value != INVALID_SOCKET) closesocket(value); }
    Socket(const Socket&) = delete;
    SOCKET value;
};
using Peer = std::shared_ptr<Socket>;

// 代理隧道连接封装：WSPXY2 时携带 ECDH+AES-256-GCM 加密会话与解密读缓冲，WSPXY1 时透明兼容明文。
struct Channel {
    Peer peer;
    std::shared_ptr<ConsentCipher> cipher;
    std::vector<uint8_t> readBuf;
    size_t readPos = 0;

    bool Valid() const { return peer && peer->value != INVALID_SOCKET; }
    bool Encrypted() const { return cipher && cipher->Active(); }
    SOCKET Raw() const { return peer ? peer->value : INVALID_SOCKET; }
};

// 目标地址过滤回调（返回 true 允许连接；用于被控端出口 SSRF 防护与白名单限制）。
using AddressFilter = std::function<bool(const sockaddr* addr, int addrLen)>;

// 统一管理线程和套接字；退出时先 shutdown，再等待任务结束，避免句柄复用竞态。
class Tasks {
public:
    ~Tasks() { Stop(); }
    void Start() { running = true; }
    void Stop();
    Peer Track(SOCKET socket);
    // 借用其他任务组的套接字；停止时一并 shutdown，不重复拥有或关闭句柄。
    bool Watch(const Peer& peer);
    bool Run(std::function<void()> work);
    std::atomic<bool> running{false};
private:
    struct Task { std::thread thread; std::shared_ptr<std::atomic<bool>> done; };
    std::mutex mutex_;
    std::vector<std::weak_ptr<Socket>> sockets_;
    std::vector<Task> tasks_;
};

void Timeout(SOCKET socket, DWORD milliseconds);
bool Read(SOCKET socket, void* data, size_t size);
bool Send(SOCKET socket, const void* data, size_t size);
bool Text(SOCKET socket, const std::string& text);
// 批量读取直到 "\r\n\r\n"（使用 MSG_PEEK 精确消费，不吞掉后续请求体）。
bool ReadHttpHeader(SOCKET socket, std::string& header, size_t maxBytes, ULONGLONG deadline);
bool Ready(SOCKET socket, bool write, unsigned milliseconds);
Peer Listen(Tasks& tasks, const std::wstring& address, uint16_t port, int* error = nullptr);
Peer Connect(Tasks& tasks, const std::wstring& host, uint16_t port, uint8_t& error, const AddressFilter& filter = {});
void Relay(Tasks& tasks, SOCKET left, SOCKET right);

// 隧道抽象读写与中继（自动适配 WSPXY2 加密与 WSPXY1 明文）。
bool Authenticate(Channel& channel, const std::string& token, bool controller);
bool TunnelSend(Channel& channel, const void* data, size_t size);
bool TunnelSendEof(Channel& channel);
bool TunnelRead(Channel& channel, void* data, size_t size);
bool TunnelReadChunk(Channel& channel, std::vector<uint8_t>& out, bool& eof);
void RelayTunnel(Tasks& tasks, SOCKET plain, Channel& tunnel);
}
