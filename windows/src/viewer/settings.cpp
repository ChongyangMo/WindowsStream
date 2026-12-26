#include "settings.h"
#include <shlobj.h>

namespace viewer {
std::wstring ResolveConfigPath(const std::wstring& startupConfig) {
    if (!startupConfig.empty()) return startupConfig;
    if (std::wstring portable = PortableDir(); !portable.empty()) {
        return portable + L"\\client.ini";
    }
    PWSTR base = nullptr;
    std::wstring path;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &base))) {
        path = std::wstring(base) + L"\\WindowsStream";
        CreateDirectoryW(path.c_str(), nullptr);
        path += L"\\client.ini";
    }
    CoTaskMemFree(base);
    return path;
}

void LoadSettings(const std::wstring& configPath, Settings& settings) {
    wchar_t buffer[512]{};
    GetPrivateProfileStringW(L"connection", L"host", settings.host.c_str(), buffer, _countof(buffer), configPath.c_str());
    settings.host = buffer;
    GetPrivateProfileStringW(L"connection", L"bind_host", settings.bindHost.c_str(), buffer, _countof(buffer), configPath.c_str());
    settings.bindHost = buffer;
    settings.port = static_cast<uint16_t>(GetPrivateProfileIntW(L"connection", L"port", settings.port, configPath.c_str()));
    GetPrivateProfileStringW(L"connection", L"last_host", L"", buffer, _countof(buffer), configPath.c_str());
    settings.lastHost = buffer;
    settings.knownHosts.clear();
    GetPrivateProfileStringW(L"connection", L"known_hosts", L"", buffer, _countof(buffer), configPath.c_str());
    for (std::wstring list = buffer; !list.empty();) {
        size_t comma = list.find(L',');
        std::wstring item = list.substr(0, comma);
        if (!item.empty()) settings.knownHosts.push_back(item);
        list = comma == std::wstring::npos ? L"" : list.substr(comma + 1);
    }
    // 配置文件可能正被改写（例如记录上次连接的地址），读不到 token 时稍等重试。
    for (int attempt = 0; attempt < 10; ++attempt) {
        GetPrivateProfileStringW(L"connection", L"token", L"", buffer, _countof(buffer), configPath.c_str());
        settings.token = WideToUtf8(buffer);
        if (!settings.token.empty() || GetFileAttributesW(configPath.c_str()) == INVALID_FILE_ATTRIBUTES) break;
        Sleep(100);
    }
}

void SaveLastHost(const std::wstring& configPath, Settings& settings, const std::wstring& host) {
    if (host == settings.lastHost) return;
    settings.lastHost = host;
    WritePrivateProfileStringW(L"connection", L"last_host", host.c_str(), configPath.c_str());
}

void RememberHosts(const std::wstring& configPath, Settings& settings, const std::vector<DiscoveredHost>& found) {
    bool changed = false;
    for (const auto& host : found) {
        if (std::find(settings.knownHosts.begin(), settings.knownHosts.end(), host.address) == settings.knownHosts.end()) {
            settings.knownHosts.insert(settings.knownHosts.begin(), host.address);
            changed = true;
        }
    }
    if (!changed) return;
    if (settings.knownHosts.size() > 8) settings.knownHosts.resize(8);
    std::wstring list;
    for (const auto& host : settings.knownHosts) list += (list.empty() ? L"" : L",") + host;
    WritePrivateProfileStringW(L"connection", L"known_hosts", list.c_str(), configPath.c_str());
}

std::vector<Candidate> BuildCandidates(const std::wstring& configPath, Settings& settings,
                                       const std::function<void(const std::wstring&)>& onStatus) {
    if (!settings.AutoHost()) return {{settings.host, settings.port}};
    if (onStatus) onStatus(L"正在局域网中查找 Windows…");
    std::vector<std::wstring> known = settings.knownHosts;
    if (!settings.lastHost.empty() && std::find(known.begin(), known.end(), settings.lastHost) == known.end()) {
        known.push_back(settings.lastHost);
    }
    auto found = DiscoverHosts(settings.token, known, 700);
    RememberHosts(configPath, settings, found);
    std::vector<Candidate> candidates;
    for (const auto& host : found) {
        LogLine("发现 %s：%s:%u（%s，%d ms）", WideToUtf8(host.name).c_str(), WideToUtf8(host.address).c_str(), host.port,
                host.wireless ? "无线" : "有线", host.replyMs);
        candidates.push_back({host.address, host.port});
    }
    if (!settings.lastHost.empty() &&
        std::none_of(candidates.begin(), candidates.end(), [&](const Candidate& c) { return c.host == settings.lastHost; })) {
        candidates.push_back({settings.lastHost, settings.port});
    }
    return candidates;
}
}
