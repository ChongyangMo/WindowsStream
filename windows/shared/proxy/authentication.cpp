#include "transport.h"
#include "../crypto.h"
#include <cstring>

namespace proxy {
bool Authenticate(Channel& channel, const std::string& token, bool controller) {
    if (!channel.Valid() || token.size() < 32) return false;
    SOCKET socket = channel.Raw();
    Timeout(socket, 5000);
    channel.cipher.reset();
    channel.readBuf.clear();
    channel.readPos = 0;

    if (controller) {
        // 控制端默认发起 WSPXY2（ECDH P-256 + 双向 HMAC + AES-256-GCM 全链路加密）。
        EcdhKeyPair ecdh;
        uint8_t hello[8 + 32 + kEcdhPublicKeySize]{'W','S','P','X','Y','2','\r','\n'};
        if (!RandomBytes(hello + 8, 32) || !ecdh.Generate() || !ecdh.ExportPublic(hello + 40) ||
            !Send(socket, hello, sizeof hello)) return false;

        uint8_t answer[32 + kEcdhPublicKeySize + 32]{};
        if (!Read(socket, answer, sizeof answer)) return false;

        auto macV2 = [&](const char* role, uint8_t out[32]) {
            Writer material;
            material.append(role, std::strlen(role));
            material.append(hello, sizeof hello);
            material.append(answer, 32 + kEcdhPublicKeySize);
            return HmacSha256(token, material.bytes.data(), material.bytes.size(), out);
        };
        uint8_t proof[32]{};
        if (!macV2("windowsstream-proxy-host-v2", proof) || !SecureEqual(proof, answer + 32 + kEcdhPublicKeySize, 32) ||
            !macV2("windowsstream-proxy-controller-v2", proof) || !Send(socket, proof, sizeof proof)) return false;

        uint8_t ack = 0;
        if (!Read(socket, &ack, 1) || ack != 1) return false;

        uint8_t sharedSecret[32]{};
        auto cipher = std::make_shared<ConsentCipher>();
        const bool ready = ecdh.DeriveSharedSecret(answer + 32, sharedSecret) &&
            cipher->InitializeWithSecret(token, answer, hello + 8, sharedSecret, sizeof sharedSecret,
                "windowsstream-proxy-host-write-v2", "windowsstream-proxy-controller-write-v2", false);
        SecureZeroMemory(sharedSecret, sizeof sharedSecret);
        if (!ready) return false;
        channel.cipher = std::move(cipher);
        return true;
    }

    // 被控端同时兼容 WSPXY2（加密）与 WSPXY1（旧版控制端回退）。
    uint8_t magic[8]{};
    if (!Read(socket, magic, sizeof magic)) return false;
    if (std::memcmp(magic, "WSPXY2\r\n", 8) == 0) {
        uint8_t hello[8 + 32 + kEcdhPublicKeySize]{};
        std::memcpy(hello, magic, 8);
        if (!Read(socket, hello + 8, 32 + kEcdhPublicKeySize)) return false;

        EcdhKeyPair ecdh;
        uint8_t answer[32 + kEcdhPublicKeySize + 32]{};
        if (!RandomBytes(answer, 32) || !ecdh.Generate() || !ecdh.ExportPublic(answer + 32)) return false;

        auto macV2 = [&](const char* role, uint8_t out[32]) {
            Writer material;
            material.append(role, std::strlen(role));
            material.append(hello, sizeof hello);
            material.append(answer, 32 + kEcdhPublicKeySize);
            return HmacSha256(token, material.bytes.data(), material.bytes.size(), out);
        };
        uint8_t proof[32]{}, expected[32]{};
        if (!macV2("windowsstream-proxy-host-v2", answer + 32 + kEcdhPublicKeySize) ||
            !Send(socket, answer, sizeof answer) || !Read(socket, proof, sizeof proof) ||
            !macV2("windowsstream-proxy-controller-v2", expected) || !SecureEqual(proof, expected, 32)) return false;

        uint8_t sharedSecret[32]{};
        auto cipher = std::make_shared<ConsentCipher>();
        const bool ready = ecdh.DeriveSharedSecret(hello + 40, sharedSecret) &&
            cipher->InitializeWithSecret(token, answer, hello + 8, sharedSecret, sizeof sharedSecret,
                "windowsstream-proxy-host-write-v2", "windowsstream-proxy-controller-write-v2", true);
        SecureZeroMemory(sharedSecret, sizeof sharedSecret);
        if (!ready) return false;

        const uint8_t ack = 1;
        if (!Send(socket, &ack, 1)) return false;
        channel.cipher = std::move(cipher);
        return true;
    }

    if (std::memcmp(magic, "WSPXY1\r\n", 8) == 0) {
        uint8_t hello[40]{}, answer[64]{}, proof[32]{}, expected[32]{};
        std::memcpy(hello, magic, 8);
        if (!Read(socket, hello + 8, 32)) return false;
        auto macV1 = [&](const char* role, uint8_t out[32]) {
            Writer material; material.append(role, std::strlen(role));
            material.append(hello, sizeof hello); material.append(answer, 32);
            return HmacSha256(token, material.bytes.data(), material.bytes.size(), out);
        };
        if (!RandomBytes(answer, 32) || !macV1("windowsstream-proxy-host-v1", answer + 32) ||
            !Send(socket, answer, sizeof answer) || !Read(socket, proof, sizeof proof) ||
            !macV1("windowsstream-proxy-controller-v1", expected) || !SecureEqual(proof, expected, 32)) return false;
        const uint8_t ack = 1;
        return Send(socket, &ack, 1);
    }

    return false;
}
}
