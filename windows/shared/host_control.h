#pragma once
#include "common.h"
#include "crypto.h"

constexpr UINT kHostShowWindow = WM_APP + 21;
constexpr UINT kHostExitForUpdate = WM_APP + 22;
constexpr UINT kHostExitCommand = 41002;
constexpr UINT kHostElevateCommand = 41005;
constexpr WORD kHostReplacementNotification = 1;
inline constexpr wchar_t kHostInstanceMutex[] = L"Local\\WindowsStreamHost";
inline constexpr wchar_t kHostAdministratorSession[] = L"--administrator-session";

// 基于共享口令与目标进程 PID 派生 64 位控制鉴权码，防止未授权进程发送退出消息绕过退出密码。
inline uint64_t HostControlAuthCookie(const std::string& token, DWORD targetPid) {
    if (token.size() < 32 || !targetPid) return 0;
    Writer material;
    constexpr char domain[] = "windowsstream-host-control-v1";
    material.append(domain, sizeof(domain) - 1);
    material.u32(targetPid);
    uint8_t digest[32]{};
    if (!HmacSha256(token, material.bytes.data(), material.bytes.size(), digest)) return 0;
    const uint64_t value = ReadU64(digest);
    SecureZeroMemory(digest, sizeof digest);
    return value ? value : 1;
}

inline bool VerifyHostControlAuth(const std::string& token, DWORD targetPid, WPARAM wParam, LPARAM lParam) {
    const uint64_t expected = HostControlAuthCookie(token, targetPid);
    if (!expected) return false;
    const uint64_t received = (static_cast<uint64_t>(static_cast<uint32_t>(wParam))) |
                              (static_cast<uint64_t>(static_cast<uint32_t>(lParam)) << 32);
    return received == expected;
}

// 恢复与升级共用此锁，避免同时终止或启动同一个被控端。
class HostUpdateLock {
public:
    explicit HostUpdateLock(DWORD timeout) {
        if (mutex_) {
            const auto result = WaitForSingleObject(mutex_, timeout);
            acquired_ = result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
        }
    }
    ~HostUpdateLock() {
        if (acquired_) ReleaseMutex(mutex_);
        if (mutex_) CloseHandle(mutex_);
    }
    HostUpdateLock(const HostUpdateLock&) = delete;
    HostUpdateLock& operator=(const HostUpdateLock&) = delete;
    explicit operator bool() const { return acquired_; }
private:
    HANDLE mutex_ = CreateMutexW(nullptr, FALSE, L"Local\\WindowsStreamHostUpdate");
    bool acquired_ = false;
};
