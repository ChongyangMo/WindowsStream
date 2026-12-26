#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

constexpr size_t kEcdhPublicKeySize = 64;

bool RandomBytes(uint8_t* out, size_t size);
bool Sha256(const uint8_t* data, size_t size, uint8_t out[32]);
bool HmacSha256(const std::string& key, const uint8_t* data, size_t size, uint8_t out[32]);
bool SecureEqual(const uint8_t* left, const uint8_t* right, size_t size);

// 基于 Windows CNG P-256 的临时 ECDH 密钥交换，用于会话前向保密（PFS）。
class EcdhKeyPair {
public:
    EcdhKeyPair() = default;
    ~EcdhKeyPair();
    EcdhKeyPair(const EcdhKeyPair&) = delete;
    EcdhKeyPair& operator=(const EcdhKeyPair&) = delete;

    bool Generate();
    bool ExportPublic(uint8_t out[kEcdhPublicKeySize]) const;
    bool DeriveSharedSecret(const uint8_t peerPublic[kEcdhPublicKeySize], uint8_t out[32]) const;

private:
    void* algorithm_ = nullptr;
    void* key_ = nullptr;
};
