#pragma once
#include "common.h"
#include <array>
#include <deque>
#include <unordered_map>

namespace updates {
constexpr size_t kMaxPackage = 64 * 1024 * 1024;
struct Package {
    std::vector<uint8_t> bytes;
    std::array<uint8_t, 32> hash{};
    uint32_t stamp = 0;
};
struct PackageMeta {
    uint64_t size = 0;
    std::array<uint8_t, 32> hash{};
    uint32_t stamp = 0;
};
// 防重放 Nonce 窗口（带 TTL 与容量上限）。
class NonceReplayGuard {
public:
    bool Accept(const std::string& nonce, ULONGLONG ttlMs = 300000, size_t maxEntries = 2048);
private:
    std::mutex mutex_;
    std::unordered_map<std::string, ULONGLONG> seen_;
    std::deque<std::pair<std::string, ULONGLONG>> order_;
};
std::wstring ModulePath();
std::string Hex(const uint8_t* data, size_t size);
bool Unhex(const std::string& text, std::vector<uint8_t>& output);
bool Hash(const uint8_t* data, size_t size, uint8_t output[32]);
bool Inspect(Package& package);
bool LoadPackage(const std::wstring& path, Package& package);
bool LoadPackageMeta(const std::wstring& path, PackageMeta& meta);
bool VerifyAuthenticode(const std::wstring& path);
std::vector<uint8_t> Manifest(const Package& package, const std::string& token);
std::vector<uint8_t> ManifestMeta(const PackageMeta& meta, const std::string& token);
bool VerifyManifest(const std::vector<uint8_t>& data, const std::string& token, uint64_t& size, uint32_t& stamp, std::array<uint8_t, 32>& hash);
std::string RequestProof(const std::string& token, const std::string& method, const std::string& path,
                         const std::string& nonce, const std::vector<uint8_t>& body);
std::string Nonce();
}
