#include "client.h"
#include "apply.h"
#include "../../shared/crypto.h"
#include "../../shared/net_health.h"
#include "../locate/locator.h"
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace {
SOCKET ConnectTarget(const std::wstring& host, uint16_t port) {
    const auto connectOne = [](int family, const sockaddr* addr, int addrLen) -> SOCKET {
        SOCKET s = ::socket(family, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return INVALID_SOCKET;
        u_long nonBlocking = 1;
        ioctlsocket(s, FIONBIO, &nonBlocking);
        int result = connect(s, addr, addrLen);
        if (result == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) { closesocket(s); return INVALID_SOCKET; }
        fd_set writable, failed;
        FD_ZERO(&writable); FD_ZERO(&failed);
        FD_SET(s, &writable); FD_SET(s, &failed);
        timeval wait{2, 0};
        int error = 0, length = sizeof error;
        if (select(0, nullptr, &writable, &failed, &wait) <= 0 || FD_ISSET(s, &failed) ||
            getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length) != 0 || error != 0) {
            closesocket(s);
            return INVALID_SOCKET;
        }
        nonBlocking = 0;
        ioctlsocket(s, FIONBIO, &nonBlocking);
        DWORD sendTimeout = 3000, recvTimeout = 5000;
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sendTimeout), sizeof sendTimeout);
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recvTimeout), sizeof recvTimeout);
        return s;
    };
    sockaddr_storage numeric{};
    int numericLength = 0;
    if (net::ParseEndpoint(host, port, numeric, numericLength))
        return connectOne(numeric.ss_family, reinterpret_cast<const sockaddr*>(&numeric), numericLength);
    ADDRINFOW hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    ADDRINFOW* resolved = nullptr;
    if (GetAddrInfoW(host.c_str(), std::to_wstring(port).c_str(), &hints, &resolved) != 0 || !resolved) return INVALID_SOCKET;
    SOCKET connected = INVALID_SOCKET;
    for (auto* entry = resolved; entry && connected == INVALID_SOCKET; entry = entry->ai_next)
        connected = connectOne(entry->ai_family, entry->ai_addr, static_cast<int>(entry->ai_addrlen));
    FreeAddrInfoW(resolved);
    return connected;
}

bool SendAll(SOCKET socket, const void* data, size_t size) {
    auto* cursor = static_cast<const char*>(data);
    while (size) {
        const int sent = send(socket, cursor, static_cast<int>(std::min<size_t>(size, 65536)), 0);
        if (sent <= 0) return false;
        cursor += sent;
        size -= sent;
    }
    return true;
}

std::string FormatHttpHost(const std::wstring& host, uint16_t port) {
    auto utf8 = WideToUtf8(host);
    const auto percent = utf8.find('%');
    if (percent != std::string::npos) utf8.erase(percent);
    if (utf8.find(':') != std::string::npos && (utf8.empty() || utf8.front() != '['))
        return "[" + utf8 + "]:" + std::to_string(port);
    return utf8 + ":" + std::to_string(port);
}

bool Request(const HostConfig& config, const std::string& method, const std::string& path,
             const std::vector<uint8_t>& body, std::vector<uint8_t>& output, size_t limit) {
    output.clear();
    const auto host = config.updateHost.empty() ? Locator().Current() : config.updateHost;
    const auto nonce = updates::Nonce();
    const auto proof = updates::RequestProof(config.token, method, path, nonce, body);
    if (host.empty() || nonce.empty() || proof.empty()) return false;
    SOCKET socket = ConnectTarget(host, config.updatePort);
    if (socket == INVALID_SOCKET) return false;

    std::string header = method + " " + path + " HTTP/1.1\r\nHost: " + FormatHttpHost(host, config.updatePort) +
        "\r\nUser-Agent: WindowsStreamUpdate/1\r\nX-WS-Nonce: " + nonce +
        "\r\nX-WS-Proof: " + proof + "\r\nContent-Length: " + std::to_string(body.size()) +
        "\r\nConnection: close\r\n\r\n";
    bool ok = SendAll(socket, header.data(), header.size()) &&
              (body.empty() || SendAll(socket, body.data(), body.size()));
    std::string raw;
    size_t boundary = std::string::npos;
    while (ok && (boundary = raw.find("\r\n\r\n")) == std::string::npos) {
        char chunk[4096];
        const int count = recv(socket, chunk, sizeof chunk, 0);
        if (count <= 0) { ok = false; break; }
        raw.append(chunk, count);
        if (raw.size() > 8192) { ok = false; break; }
    }
    bool hasLength = false;
    size_t contentLength = 0;
    if (ok) {
        std::istringstream lines(raw.substr(0, boundary));
        std::string protocol;
        int status = 0;
        lines >> protocol >> status;
        ok = status == 200;
        std::string line;
        std::getline(lines, line);
        while (ok && std::getline(lines, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            auto name = line.substr(0, colon);
            for (auto& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (name != "content-length") continue;
            auto value = line.substr(colon + 1);
            const auto first = value.find_first_not_of(" \t");
            value = first == std::string::npos ? "" : value.substr(first);
            if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos) { ok = false; break; }
            contentLength = static_cast<size_t>(strtoull(value.c_str(), nullptr, 10));
            if (contentLength > limit) { ok = false; break; }
            hasLength = true;
        }
    }
    if (ok) {
        const size_t bodyStart = boundary + 4;
        if (raw.size() - bodyStart > limit) ok = false;
        else output.assign(raw.begin() + static_cast<std::ptrdiff_t>(bodyStart), raw.end());
        while (ok && (!hasLength || output.size() < contentLength)) {
            uint8_t chunk[16384];
            const size_t want = hasLength ? std::min<size_t>(sizeof chunk, contentLength - output.size()) : sizeof chunk;
            const int count = recv(socket, reinterpret_cast<char*>(chunk), static_cast<int>(want), 0);
            if (count < 0) { ok = false; break; }
            if (count == 0) break;
            if (output.size() + static_cast<size_t>(count) > limit) { ok = false; break; }
            output.insert(output.end(), chunk, chunk + count);
        }
        if (ok && hasLength && output.size() != contentLength) ok = false;
    }
    closesocket(socket);
    return ok;
}
}

HostUpdateClient::~HostUpdateClient() { Stop(); }
void HostUpdateClient::Stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
}
void HostUpdateClient::Start(const HostConfig& config, const std::string& bootId) {
    if (!config.updatesEnabled || (!config.reverse && config.updateHost.empty() && config.controllerHost.empty())) return;
    running_ = true;
    thread_ = std::thread([this, config, bootId] {
        LogLine("自动升级检查已启动，升级连接独立于视频连接");
        while (running_) {
            Check(config, bootId);
            for (unsigned i = 0; i < config.updateSeconds * 10 && running_; ++i) Sleep(100);
        }
    });
}
void HostUpdateClient::Check(const HostConfig& config, const std::string& bootId) {
    std::vector<uint8_t> manifest;
    if (!Request(config, "GET", "/manifest", {}, manifest, 1024)) return;
    uint64_t size = 0;
    uint32_t stamp = 0;
    std::array<uint8_t, 32> expected{};
    if (!updates::VerifyManifest(manifest, config.token, size, stamp, expected)) { LogLine("升级清单身份校验失败"); return; }
    updates::MarkHealthy(bootId);
    const auto root = std::filesystem::path(updates::ModulePath()).parent_path();
    // 诊断增量独立上传，即使视频初始化失败仍可在 A 查看具体错误。
    const auto log = root / L"host.log";
    std::error_code error;
    const auto length = std::filesystem::file_size(log, error);
    if (!error && length != logOffset_) {
        if (length < logOffset_ || !logOffset_) logOffset_ = length > 65536 ? length - 65536 : 0;
        std::ifstream input(log, std::ios::binary);
        input.seekg(static_cast<std::streamoff>(logOffset_));
        std::vector<uint8_t> data(static_cast<size_t>(std::min<uint64_t>(65536, length - logOffset_)));
        input.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
        data.resize(static_cast<size_t>(input.gcount()));
        std::vector<uint8_t> response;
        if (!data.empty() && Request(config, "POST", "/diagnostics", data, response, 1024)) logOffset_ += data.size();
    }
    updates::Package current;
    if (!updates::LoadPackage(updates::ModulePath(), current)) return;
    if (stamp <= current.stamp || SecureEqual(expected.data(), current.hash.data(), 32)) return;
    wchar_t rejected[80]{};
    GetPrivateProfileStringW(L"update", L"rejected_sha256", L"", rejected, 80, (root / L"update-state.ini").c_str());
    const auto hash = updates::Hex(expected.data(), expected.size());
    if (WideToUtf8(rejected) == hash) return;
    updates::Package candidate;
    if (!Request(config, "GET", "/package/" + hash, {}, candidate.bytes, updates::kMaxPackage) || candidate.bytes.size() != size ||
        !updates::Inspect(candidate) || candidate.stamp != stamp || !SecureEqual(candidate.hash.data(), expected.data(), 32)) {
        LogLine("升级包下载或完整性校验失败，保留当前程序"); return;
    }
    LogLine("新版程序已下载并验证，准备自动替换和重启");
    if (updates::Stage(root, GetCurrentProcessId(), candidate, manifest, config.token)) running_ = false;
    else LogLine("准备自动升级失败：%lu", GetLastError());
}
