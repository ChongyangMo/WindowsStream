#pragma once
#include "common.h"

// 网线拔插、重启或地址被移除后，监听和长连接需要自行发现并恢复。
namespace net {
// 0.0.0.0 和回环地址总是可用；其他地址须当前存在于本机网卡且已完成冲突检测。
bool LocalAddressReady(const std::wstring& address);
std::wstring SourceIPv4Address(const std::wstring& peer);
// 从本机已启用的网卡选择指定网段的内网 IPv4（默认 10.18.0.0/16），优先使用物理网卡。
std::wstring PreferredIntranetIPv4Address(uint32_t networkHostOrder = 0x0a120000u, uint32_t maskHostOrder = 0xffff0000u);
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
// 自动发现、连接准入和状态提示共用网卡快照。IPv4 地址、掩码和广播地址均使用网络字节序。
struct DirectIPv4 {
    IN_ADDR address;
    ULONG mask;
    UCHAR prefix;
    ULONG Broadcast() const { return address.s_addr | ~mask; }
};
struct DirectLink {
    ULONG index = 0;
    std::vector<DirectIPv4> ipv4;
    sockaddr_in6 ipv6{};
};
std::vector<DirectLink> DirectLinks();
// bind_host=auto：双栈监听，允许链路本地地址及无网关物理有线口的同子网私有地址。
bool AutoBind(const std::wstring& bind);
std::wstring ListenAddress(const std::wstring& bind);
bool ParseEndpoint(const std::wstring& host, uint16_t port, sockaddr_storage& address, int& length);
bool IsNumericAddress(const std::wstring& host);
std::wstring FormatAddress(const sockaddr* address, int length);
SOCKET CreateTcpListener(const std::wstring& bindHost, uint16_t port, int backlog, int* errorCode = nullptr);
bool PeerAllowed(const std::wstring& bind, const sockaddr* peer, int length, SOCKET accepted = INVALID_SOCKET);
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
