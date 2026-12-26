#include "server.h"

void ProxyServer::StartConfigured(const std::wstring& ini, const std::wstring& bind, const std::string& token) {
    if (!GetPrivateProfileIntW(L"proxy", L"enabled", 1, ini.c_str()) || token.size() < 32) return;
    const UINT localPort = GetPrivateProfileIntW(L"proxy", L"local_port", 1080, ini.c_str());
    const UINT tunnelPort = GetPrivateProfileIntW(L"proxy", L"tunnel_port", 7403, ini.c_str());
    if (!localPort || localPort > 65535 || !tunnelPort || tunnelPort > 65535 || localPort == tunnelPort) {
        LogLine("内网代理端口配置无效"); return;
    }
    token_ = token; tunnelBind_ = bind; ini_ = ini; tasks_.Start();
    int code = 0;
    auto local = proxy::Listen(tasks_, L"127.0.0.1", static_cast<uint16_t>(localPort), &code);
    if (!local) {
        LogLine("内网代理未能启动：%s", net::BindError(L"127.0.0.1", static_cast<uint16_t>(localPort), code).c_str());
        Stop(); return;
    }
    tasks_.Run([this, local] { AcceptLoop(local, nullptr); });
    tasks_.Run([this, bind, tunnelPort] { TunnelLoop(bind, static_cast<uint16_t>(tunnelPort)); });
    vmAccess_.Start(static_cast<uint16_t>(localPort),
        GetPrivateProfileIntW(L"proxy", L"allow_virtual_machines", 1, ini.c_str()) != 0,
        [this](const proxy::Peer& peer, proxy::Tasks& requests) { Serve(peer, requests, true); });
    tcpForwards_.Start(ini, [this](const proxy::Peer& peer, proxy::Tasks& requests, const std::string& host, uint16_t port) {
        proxy::Request request; request.raw = true; request.host = host; request.port = port;
        Forward(peer, requests, request);
    });
    LogLine("内网代理已启动：本机 127.0.0.1:%u，等待被控端加密反向连接端口 %u", localPort, tunnelPort);
}

void ProxyServer::TunnelLoop(const std::wstring& bind, uint16_t port) {
    std::string lastError;
    while (tasks_.running) {
        int code = 0;
        auto listener = net::LocalAddressReady(bind) ? proxy::Listen(tasks_, bind, port, &code) : proxy::Peer{};
        if (!listener) {
            const auto error = net::BindError(bind, port, code ? code : WSAEADDRNOTAVAIL);
            if (error != lastError) LogLine("内网代理被控端通道暂不可用：%s，稍后自动重试", error.c_str());
            lastError = error;
            for (int i = 0; i < 10 && tasks_.running; ++i) Sleep(200);
            continue;
        }
        if (!lastError.empty()) LogLine("内网代理被控端通道恢复监听：%s:%u", WideToUtf8(bind).c_str(), port);
        lastError.clear();
        net::AddressWatch watch(bind);
        AcceptLoop(listener, &watch);
        listener.reset();
        if (!tasks_.running) break;
        LogLine("内网代理监听地址已移除，等待网卡恢复");
        lastError = "地址已移除";
        std::lock_guard lock(mutex_);
        for (const auto& channel : idle_) if (channel.Valid()) shutdown(channel.Raw(), SD_BOTH);
        idle_.clear();
    }
}

void ProxyServer::Stop() {
    tasks_.running = false; ready_.notify_all();
    tcpForwards_.Stop();
    vmAccess_.Stop();
    tasks_.running = false; ready_.notify_all(); tasks_.Stop();
    std::lock_guard lock(mutex_); idle_.clear(); authenticated_.clear();
}

bool ProxyServer::Available() {
    std::lock_guard lock(mutex_);
    std::erase_if(idle_, [](const auto& channel) { return !channel.Valid() || proxy::Ready(channel.Raw(), false, 0); });
    std::erase_if(authenticated_, [](const auto& peer) { return peer.expired(); });
    return tasks_.running && !authenticated_.empty();
}

void ProxyServer::AcceptLoop(const proxy::Peer& listener, net::AddressWatch* watch) {
    const bool tunnel = watch != nullptr;
    while (tasks_.running) {
        if (watch && watch->Lost()) return;
        if (!proxy::Ready(listener->value, false, 200)) continue;
        sockaddr_storage from{};
        int fromLength = sizeof from;
        auto peer = tasks_.Track(accept(listener->value, reinterpret_cast<sockaddr*>(&from), &fromLength));
        if (!peer) continue;
        if (tunnel && !net::PeerAllowed(tunnelBind_, reinterpret_cast<const sockaddr*>(&from), fromLength, peer->value)) continue;
        proxy::Timeout(peer->value, 5000);
        if (!tasks_.Run([this, peer, tunnel] {
            if (!tunnel) { Serve(peer, tasks_); return; }
            proxy::Channel channel{peer, {}};
            if (!proxy::Authenticate(channel, token_, true)) { LogLine("内网代理被控端认证失败"); return; }
            std::lock_guard lock(mutex_);
            std::erase_if(idle_, [](const auto& item) { return !item.Valid() || proxy::Ready(item.Raw(), false, 0); });
            if (idle_.size() >= 64 || !tasks_.running) return;
            const bool first = idle_.empty();
            authenticated_.push_back(peer);
            idle_.push_back(std::move(channel));
            ready_.notify_one();
            if (first) LogLine("内网代理被控端加密通道已就绪");
        })) {
            LogLine("内网代理并发任务已达上限，拒绝新连接");
        }
    }
}

proxy::Channel ProxyServer::TakeTunnel(const std::atomic<bool>& requesting) {
    std::unique_lock lock(mutex_);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (tasks_.running && requesting) {
        while (!idle_.empty()) {
            auto channel = std::move(idle_.front()); idle_.pop_front();
            if (channel.Valid() && !proxy::Ready(channel.Raw(), false, 0)) return channel;
        }
        if (std::chrono::steady_clock::now() >= deadline) break;
        ready_.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(200)));
    }
    return {};
}

void ProxyServer::Serve(const proxy::Peer& local, proxy::Tasks& requests, bool virtualMachine) {
    proxy::Request request;
    if (!proxy::Parse(local->value, request)) return;
    if (!requests.running) return;
    if (request.pac) {
        if (virtualMachine) ServeVmPac(local);
        else proxy::Text(local->value, "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
    if (virtualMachine && request.native) { proxy::Reply(local->value, request, 2); return; }
    Forward(local, requests, request);
}

void ProxyServer::Forward(const proxy::Peer& local, proxy::Tasks& requests, const proxy::Request& request) {
    if (!requests.running) return;
    auto tunnel = TakeTunnel(requests.running);
    if (!tunnel.Valid()) { LogLine("内网代理请求失败：被控端通道不可用"); proxy::Reply(local->value, request, 3); return; }
    if (!requests.Watch(tunnel.peer)) return;
    proxy::Timeout(tunnel.Raw(), 15000);
    Writer command; command.u8(request.command);
    if (request.command != 4) {
        command.u16(request.port); command.u16(static_cast<uint16_t>(request.host.size()));
        command.append(request.host.data(), request.host.size());
    }
    uint8_t result = 1;
    if (!proxy::TunnelSend(tunnel, command.bytes.data(), command.bytes.size()) || !proxy::TunnelRead(tunnel, &result, 1)) result = 1;
    if (!proxy::Reply(local->value, request, result) || result) {
        LogLine("内网代理连接失败：%s:%u，状态 %u", request.host.c_str(), request.port, result); return;
    }
    if (!request.initial.empty() && !proxy::TunnelSend(tunnel, request.initial.data(), request.initial.size())) return;
    if (request.command == 4) LogLine("IP 隧道能力检测已转发");
    else LogLine("内网转发通道：%s:%u，类型 %u", request.host.c_str(), request.port, request.command);
    proxy::RelayTunnel(requests, local->value, tunnel);
}
