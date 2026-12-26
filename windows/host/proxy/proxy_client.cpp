#include "client.h"
#include "packet_relay.h"
#include "../locate/locator.h"
#include "../../shared/net_health.h"
#include <cstring>

namespace {
bool ParseIPv4Cidr(const std::string& text, uint32_t& network, uint32_t& mask) {
    const auto slash = text.find('/');
    const std::string ipText = slash == std::string::npos ? text : text.substr(0, slash);
    unsigned prefix = 32;
    if (slash != std::string::npos) {
        const std::string p = text.substr(slash + 1);
        if (p.empty() || p.size() > 2 || p.find_first_not_of("0123456789") != std::string::npos) return false;
        prefix = static_cast<unsigned>(strtoul(p.c_str(), nullptr, 10));
        if (prefix > 32) return false;
    }
    IN_ADDR addr{};
    if (inet_pton(AF_INET, ipText.c_str(), &addr) != 1) return false;
    mask = prefix == 0 ? 0u : (0xffffffffu << (32 - prefix));
    network = ntohl(addr.s_addr) & mask;
    return true;
}

bool ExtractIPv4HostOrder(const sockaddr* addr, int addrLen, uint32_t& outIp) {
    if (!addr) return false;
    if (addr->sa_family == AF_INET && addrLen >= static_cast<int>(sizeof(sockaddr_in))) {
        outIp = ntohl(reinterpret_cast<const sockaddr_in*>(addr)->sin_addr.s_addr);
        return true;
    }
    if (addr->sa_family == AF_INET6 && addrLen >= static_cast<int>(sizeof(sockaddr_in6))) {
        const auto& v6 = reinterpret_cast<const sockaddr_in6*>(addr)->sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(&v6)) {
            IN_ADDR v4{};
            std::memcpy(&v4, v6.u.Byte + 12, sizeof v4);
            outIp = ntohl(v4.s_addr);
            return true;
        }
    }
    return false;
}
}

void HostProxyClient::Start(const HostConfig& config) {
    const auto ini = PortableDir() + L"\\host.ini";
    if (!GetPrivateProfileIntW(L"proxy", L"enabled", 1, ini.c_str())) return;
    wchar_t host[512]{};
    GetPrivateProfileStringW(L"proxy", L"controller_host", L"", host, _countof(host), ini.c_str());
    const UINT port = GetPrivateProfileIntW(L"proxy", L"tunnel_port", 7403, ini.c_str());
    const UINT connections = GetPrivateProfileIntW(L"proxy", L"connections", 64, ini.c_str());
    if ((!*host && !config.reverse && config.controllerHost.empty()) || !port || port > 65535 || !connections || connections > 64 || config.token.size() < 32) {
        LogLine("内网代理配置无效，请检查控制端地址、端口和连接数量"); return;
    }
    allowLoopback_ = GetPrivateProfileIntW(L"proxy", L"allow_loopback", 0, ini.c_str()) != 0;
    allowedNetworks_.clear();
    wchar_t allowBuf[2048]{};
    GetPrivateProfileStringW(L"proxy", L"allowed_networks", L"", allowBuf, _countof(allowBuf), ini.c_str());
    if (*allowBuf) {
        std::string list = WideToUtf8(allowBuf);
        size_t pos = 0;
        while (pos < list.size()) {
            size_t next = list.find(',', pos);
            std::string item = list.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
            while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) item.erase(item.begin());
            while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) item.pop_back();
            uint32_t net = 0, mask = 0;
            if (!item.empty() && ParseIPv4Cidr(item, net, mask)) allowedNetworks_.push_back({net, mask});
            if (next == std::string::npos) break;
            pos = next + 1;
        }
    }
    host_ = host; token_ = config.token; port_ = static_cast<uint16_t>(port);
    tasks_.Start();
    for (UINT i = 0; i < connections; ++i) tasks_.Run([this] { Worker(); });
    const auto target = Host();
    if (target.empty()) LogLine("内网代理已启动，等待发现控制端");
    else LogLine("内网代理已启动，主动连接控制端 %s:%u，连接数量 %u", WideToUtf8(target).c_str(), port_, connections);
}

std::wstring HostProxyClient::Host() const { return host_.empty() ? Locator().Current() : host_; }

bool HostProxyClient::TargetAddressAllowed(const sockaddr* addr, int addrLen) const {
    if (!addr) return false;
    uint32_t ip = 0;
    if (ExtractIPv4HostOrder(addr, addrLen, ip)) {
        const uint8_t first = static_cast<uint8_t>(ip >> 24);
        const uint16_t first16 = static_cast<uint16_t>(ip >> 16);
        // 禁止未指定地址(0.0.0.0/8)、链路本地/云元数据(169.254.0.0/16)、组播(224/4)和广播(240/4)。
        if (first == 0 || first16 == 0xa9fe || first >= 224) return false;
        // 默认禁止访问被控端回环地址 127.0.0.0/8（防 SSRF 打穿被控端本机服务）。
        if (first == 127 && !allowLoopback_) return false;
        if (!allowedNetworks_.empty()) {
            for (const auto& rule : allowedNetworks_) {
                if ((ip & rule.mask) == rule.network) return true;
            }
            return false;
        }
        return true;
    }
    if (addr->sa_family == AF_INET6 && addrLen >= static_cast<int>(sizeof(sockaddr_in6))) {
        const auto& v6 = reinterpret_cast<const sockaddr_in6*>(addr)->sin6_addr;
        if (IN6_IS_ADDR_UNSPECIFIED(&v6) || IN6_IS_ADDR_MULTICAST(&v6) || IN6_IS_ADDR_LINKLOCAL(&v6)) return false;
        if (IN6_IS_ADDR_LOOPBACK(&v6) && !allowLoopback_) return false;
        if (!allowedNetworks_.empty()) return false;
        return true;
    }
    return false;
}

void HostProxyClient::Worker() {
    bool failed = false;
    while (tasks_.running) {
        uint8_t result = 1;
        const auto controller = Host();
        if (controller.empty()) { Sleep(500); continue; }
        auto peer = proxy::Connect(tasks_, controller, port_, result);
        proxy::Channel tunnel{peer, {}};
        if (!tunnel.Valid() || !proxy::Authenticate(tunnel, token_, false)) {
            if (!failed && tasks_.running) LogLine("内网代理连接或认证失败，稍后重试");
            failed = true;
            for (int i = 0; i < 25 && tasks_.running; ++i) Sleep(200);
            continue;
        }
        if (failed) LogLine("内网代理连接已恢复");
        failed = false;
        uint8_t command = 0;
        while (tasks_.running && tunnel.readPos == tunnel.readBuf.size() && !proxy::Ready(tunnel.Raw(), false, 200)) {}
        if (!tasks_.running || !proxy::TunnelRead(tunnel, &command, 1)) continue;
        if (command == 4) {
            Writer capabilities; capabilities.u8(0); capabilities.u32(proxy::PacketCapabilities());
            proxy::TunnelSend(tunnel, capabilities.bytes.data(), capabilities.bytes.size()); continue;
        }
        if (command < 1 || command > 3) continue;
        uint8_t header[4]{};
        if (!proxy::TunnelRead(tunnel, header, sizeof header)) continue;
        const uint16_t port = ReadU16(header), length = ReadU16(header + 2);
        if ((!port && command != 3) || !length || length > 253) continue;
        std::string host(length, '\0');
        if (!proxy::TunnelRead(tunnel, host.data(), length) ||
            std::any_of(host.begin(), host.end(), [](unsigned char c) { return c <= 32 || c >= 127; })) continue;
        if (command != 1) {
            if (!proxy::IntranetIPv4(host)) { const uint8_t denied = 2; proxy::TunnelSend(tunnel, &denied, 1); continue; }
            if (command == 2) proxy::RelayDatagrams(tasks_, tunnel, host, port);
            else proxy::RelayEcho(tunnel, host);
            continue;
        }
        auto target = proxy::Connect(tasks_, Utf8ToWide(host), port, result,
            [this](const sockaddr* addr, int addrLen) { return TargetAddressAllowed(addr, addrLen); });
        if (!target) {
            LogLine("内网代理目标连接被拒绝或失败：%s:%u，状态 %u", host.c_str(), port, result);
        }
        if (!proxy::TunnelSend(tunnel, &result, 1) || !target) continue;
        proxy::RelayTunnel(tasks_, target->value, tunnel);
    }
}
