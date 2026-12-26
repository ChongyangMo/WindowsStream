#pragma once
#include "../common.h"
#include "../discovery.h"
#include <functional>
#include <string>
#include <vector>

namespace viewer {
struct Settings {
    std::wstring host = L"listen";  // listen 等待被控端；auto 自动发现；其他值为固定地址
    std::wstring lastHost;          // 上次自动发现并连上的地址
    std::vector<std::wstring> knownHosts;  // 发现过的被控端地址
    std::wstring bindHost = L"0.0.0.0";
    uint16_t port = 7400;
    std::string token;

    bool AutoHost() const {
        return host.empty() || _wcsicmp(host.c_str(), L"auto") == 0;
    }
};

struct Candidate {
    std::wstring host;
    uint16_t port = 0;
};

std::wstring ResolveConfigPath(const std::wstring& startupConfig);
void LoadSettings(const std::wstring& configPath, Settings& settings);
void SaveLastHost(const std::wstring& configPath, Settings& settings, const std::wstring& host);
void RememberHosts(const std::wstring& configPath, Settings& settings, const std::vector<DiscoveredHost>& found);
std::vector<Candidate> BuildCandidates(const std::wstring& configPath, Settings& settings,
                                       const std::function<void(const std::wstring&)>& onStatus);
}
