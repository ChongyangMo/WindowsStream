#pragma once

#include "common.h"
#include <bcrypt.h>

constexpr uint32_t kConsentProtocolVersion = 3;
constexpr auto kConsentHostProof = "windowsstream-consent-host-v3";
constexpr auto kStreamHostProofV4 = "windowsstream-host-v4";
constexpr size_t kConsentNonceSize = 32;
constexpr size_t kConsentRecordOverhead = 17;
constexpr size_t kGcmTagSize = 16;

bool ConsentViewerProof(const std::string& token, const uint8_t* hostNonce,
                        const uint8_t* viewerNonce, uint8_t out[32]);

bool StreamHostProofV4(const std::string& token, const uint8_t* hostNonce,
                       const uint8_t* hostPublic, uint8_t out[32]);

bool StreamViewerProofV4(const std::string& token, const uint8_t* hostNonce,
                         const uint8_t* hostPublic, const uint8_t* viewerNonce,
                         const uint8_t* viewerPublic, uint8_t out[32]);

class ConsentCipher {
public:
    ConsentCipher() = default;
    ~ConsentCipher();
    ConsentCipher(const ConsentCipher&) = delete;
    ConsentCipher& operator=(const ConsentCipher&) = delete;

    // v3 UAC 确认会话加密初始化（兼容现有协议）。
    bool Initialize(const std::string& token, const uint8_t* hostNonce, const uint8_t* viewerNonce, bool host);
    // 带 ECDH 共享密钥的前向保密 AES-256-GCM 初始化（用于 v4 常规桌面会话与 WSPXY2 代理隧道）。
    bool InitializeWithSecret(const std::string& token, const uint8_t* hostNonce, const uint8_t* viewerNonce,
                              const uint8_t* sharedSecret, size_t secretSize,
                              const char* hostWritePurpose, const char* viewerWritePurpose, bool host);
    bool Active() const { return write_ && read_; }
    bool Seal(uint8_t type, const void* data, size_t size, std::vector<uint8_t>& sealed);
    bool Open(uint8_t& type, std::vector<uint8_t>& sealed);
    // 原始块加解密（输出为密文 + 16 字节 GCM Tag），供代理流分帧复用。
    bool SealChunk(const uint8_t* plain, size_t size, std::vector<uint8_t>& out);
    bool OpenChunk(const uint8_t* cipherAndTag, size_t size, std::vector<uint8_t>& out);

private:
    void Reset();
    BCRYPT_ALG_HANDLE algorithm_ = nullptr;
    BCRYPT_KEY_HANDLE write_ = nullptr, read_ = nullptr;
    uint64_t written_ = 0, received_ = 0;
};
