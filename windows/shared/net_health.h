#pragma once
#include "../src/common.h"

// 网线拔插、重启或地址被移除后，监听和长连接需要自行发现并恢复。
namespace net {
// 0.0.0.0 和回环地址总是可用；其他地址须当前存在于本机网卡且已完成冲突检测。
bool LocalAddressReady(const std::wstring& address);
std::wstring SourceIPv4Address(const std::wstring& peer);
// 从本机已启用的网卡选择 10.18 内网 IPv4，优先使用物理网卡。
std::wstring PreferredIntranetIPv4Address();
// 优先选择有网关的物理网卡；无网关时只使用明确的单一地址。
std::wstring PreferredLanIPv4Address();
// 已打开的监听器按间隔复查地址，避免每次轮询都枚举网卡。
class AddressWatch {
public:
    explicit AddressWatch(std::wstring address) : address_(std::move(address)) {}
    bool Lost();
private:
    std::wstring address_;
    ULONGLONG next_ = 0;
};
// 绑定失败原因，地址缺失与端口占用分开提示。
std::string BindError(const std::wstring& address, uint16_t port, int code);
// bind_host=auto：监听全部地址（IPv4/IPv6 双栈），只接受链路本地网段（169.254.0.0/16 与 fe80::/10）的对端，本机地址变化不影响监听。
bool AutoBind(const std::wstring& bind);
std::wstring ListenAddress(const std::wstring& bind);
bool ParseEndpoint(const std::wstring& host, uint16_t port, sockaddr_storage& address, int& length);
bool IsNumericAddress(const std::wstring& host);
std::wstring FormatAddress(const sockaddr* address, int length);
SOCKET CreateTcpListener(const std::wstring& bindHost, uint16_t port, int backlog, int* errorCode = nullptr);
bool PeerAllowed(const std::wstring& bind, const sockaddr* peer, int length);
bool PeerAllowed(const std::wstring& bind, const sockaddr_in& peer);
bool IsIPv4LinkLocalPeer(const sockaddr* peer, int length);
// 本机是否有已生效的 169.254 或有线 fe80:: 链路本地地址。
bool HasIPv4LinkLocalAddress();
bool HasIPv6LinkLocalAddress();
bool HasLinkLocalAddress();
// 本机物理有线网卡是否有链路，可选返回协商速率；对端断电、睡眠、扩展坞失电或网卡节能重协商时为 false。
bool WiredLinkUp(uint64_t* mbps = nullptr);
// 空闲约 10 秒开始探测，2 秒间隔，对端掉线后约半分钟内结束连接。
void KeepAlive(SOCKET socket);
}
