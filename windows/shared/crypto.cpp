#include "common.h"
#include "crypto.h"
#include <bcrypt.h>
#include <cstring>

bool RandomBytes(uint8_t* out, size_t size) {
    return out && size <= UINT32_MAX &&
           BCryptGenRandom(nullptr, out, static_cast<ULONG>(size), BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
}

bool Sha256(const uint8_t* data, size_t size, uint8_t out[32]) {
    if (!out || (size && !data) || size > UINT32_MAX) return false;
    return BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
                      const_cast<PUCHAR>(data), static_cast<ULONG>(size), out, 32) >= 0;
}

bool HmacSha256(const std::string& key, const uint8_t* data, size_t size, uint8_t out[32]) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) >= 0) {
        if (BCryptCreateHash(algorithm, &hash, nullptr, 0,
                             reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())),
                             static_cast<ULONG>(key.size()), 0) >= 0) {
            ok = BCryptHashData(hash, const_cast<PUCHAR>(data), static_cast<ULONG>(size), 0) >= 0 &&
                 BCryptFinishHash(hash, out, 32, 0) >= 0;
        }
    }
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    return ok;
}

bool SecureEqual(const uint8_t* left, const uint8_t* right, size_t size) {
    const volatile uint8_t* a = left;
    const volatile uint8_t* b = right;
    uint8_t difference = 0;
    for (size_t i = 0; i < size; ++i) difference |= a[i] ^ b[i];
    return difference == 0;
}

EcdhKeyPair::~EcdhKeyPair() {
    if (key_) BCryptDestroyKey(static_cast<BCRYPT_KEY_HANDLE>(key_));
    if (algorithm_) BCryptCloseAlgorithmProvider(static_cast<BCRYPT_ALG_HANDLE>(algorithm_), 0);
}

bool EcdhKeyPair::Generate() {
    if (key_) { BCryptDestroyKey(static_cast<BCRYPT_KEY_HANDLE>(key_)); key_ = nullptr; }
    if (algorithm_) { BCryptCloseAlgorithmProvider(static_cast<BCRYPT_ALG_HANDLE>(algorithm_), 0); algorithm_ = nullptr; }
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDH_P256_ALGORITHM, nullptr, 0) < 0) return false;
    if (BCryptGenerateKeyPair(alg, &key, 256, 0) < 0 || BCryptFinalizeKeyPair(key, 0) < 0) {
        if (key) BCryptDestroyKey(key);
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    algorithm_ = alg;
    key_ = key;
    return true;
}

bool EcdhKeyPair::ExportPublic(uint8_t out[kEcdhPublicKeySize]) const {
    if (!key_ || !out) return false;
    ULONG size = 0;
    if (BCryptExportKey(static_cast<BCRYPT_KEY_HANDLE>(key_), nullptr, BCRYPT_ECCPUBLIC_BLOB, nullptr, 0, &size, 0) < 0) return false;
    if (size != sizeof(BCRYPT_ECCKEY_BLOB) + kEcdhPublicKeySize) return false;
    std::vector<uint8_t> blob(size);
    if (BCryptExportKey(static_cast<BCRYPT_KEY_HANDLE>(key_), nullptr, BCRYPT_ECCPUBLIC_BLOB, blob.data(), size, &size, 0) < 0) return false;
    const auto* header = reinterpret_cast<const BCRYPT_ECCKEY_BLOB*>(blob.data());
    if (header->dwMagic != BCRYPT_ECDH_PUBLIC_P256_MAGIC || header->cbKey != 32) return false;
    std::memcpy(out, blob.data() + sizeof(BCRYPT_ECCKEY_BLOB), kEcdhPublicKeySize);
    return true;
}

bool EcdhKeyPair::DeriveSharedSecret(const uint8_t peerPublic[kEcdhPublicKeySize], uint8_t out[32]) const {
    if (!algorithm_ || !key_ || !peerPublic || !out) return false;
    std::vector<uint8_t> blob(sizeof(BCRYPT_ECCKEY_BLOB) + kEcdhPublicKeySize);
    auto* header = reinterpret_cast<BCRYPT_ECCKEY_BLOB*>(blob.data());
    header->dwMagic = BCRYPT_ECDH_PUBLIC_P256_MAGIC;
    header->cbKey = 32;
    std::memcpy(blob.data() + sizeof(BCRYPT_ECCKEY_BLOB), peerPublic, kEcdhPublicKeySize);

    BCRYPT_KEY_HANDLE peerKey = nullptr;
    BCRYPT_SECRET_HANDLE secret = nullptr;
    bool ok = false;
    if (BCryptImportKeyPair(static_cast<BCRYPT_ALG_HANDLE>(algorithm_), nullptr, BCRYPT_ECCPUBLIC_BLOB,
                            &peerKey, blob.data(), static_cast<ULONG>(blob.size()), 0) >= 0) {
        if (BCryptSecretAgreement(static_cast<BCRYPT_KEY_HANDLE>(key_), peerKey, &secret, 0) >= 0) {
            BCryptBuffer hashAlg{};
            hashAlg.BufferType = KDF_HASH_ALGORITHM;
            hashAlg.cbBuffer = static_cast<ULONG>((wcslen(BCRYPT_SHA256_ALGORITHM) + 1) * sizeof(wchar_t));
            hashAlg.pvBuffer = const_cast<wchar_t*>(BCRYPT_SHA256_ALGORITHM);
            BCryptBufferDesc params{};
            params.ulVersion = BCRYPTBUFFER_VERSION;
            params.cBuffers = 1;
            params.pBuffers = &hashAlg;
            ULONG derived = 0;
            ok = BCryptDeriveKey(secret, BCRYPT_KDF_HASH, &params, out, 32, &derived, 0) >= 0 && derived == 32;
        }
    }
    if (secret) BCryptDestroySecret(secret);
    if (peerKey) BCryptDestroyKey(peerKey);
    return ok;
}
