#include "service.h"
#include "../session.h"
#include "../../shared/host_control.h"
#include <shellapi.h>
#include <shlobj.h>

namespace servermode {
namespace { bool secureAgent = false; std::wstring attentionEvent; }
bool SecureAgent() { return secureAgent || ConsentAgent(); }
bool LocalSystem() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    BYTE buffer[512]{}; DWORD size = 0;
    const bool result = GetTokenInformation(token, TokenUser, buffer, sizeof buffer, &size) &&
        IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid, WinLocalSystemSid);
    CloseHandle(token);
    return result;
}
bool RequestAttention() {
    if (!secureAgent || attentionEvent.empty()) return false;
    HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, attentionEvent.c_str());
    if (!event) return false;
    const bool sent = SetEvent(event) != FALSE;
    CloseHandle(event);
    return sent;
}
int RunAgent(const std::wstring& eventName) {
    DWORD session = 0; ProcessIdToSessionId(GetCurrentProcessId(), &session);
    if (!LocalSystem() || !session) { LogLine("服务器会话代理必须由系统服务在交互会话内启动"); return 1; }
    const auto ini = PortableDir() + L"\\host.ini";
    if (!GetPrivateProfileIntW(L"server", L"secure_desktop", 0, ini.c_str())) return 1;
    HostConfig config; std::wstring error;
    if (!LoadHostConfig(config, error) || config.reverse || config.bindHost != L"127.0.0.1") {
        LogLine("服务器会话代理配置无效，仅允许带认证的本机监听模式"); return 1;
    }
    secureAgent = true;
    attentionEvent = eventName;
    config.capture = L"auto"; config.encoder = L"software"; config.clipboard = false;
    config.fps = std::min(config.fps, 30);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    DesktopBinding desktop;
    if (!desktop.Attach()) { LogLine("服务器输入桌面暂不可访问：%lu", GetLastError()); return 2; }
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) return 1;
    LogLine("服务器会话代理已启动，会话 %lu，端口 %u", session, config.port);
    HostServer server;
    server.Run(config, nullptr, [](const std::wstring& state) { LogLine("服务器连接状态：%s", WideToUtf8(state).c_str()); });
    WSACleanup();
    return 0;
}
int Dispatch() {
    int count = 0; auto arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    const std::wstring command = arguments && count >= 2 ? arguments[1] : L"";
    const std::wstring eventName = arguments && count == 3 ? arguments[2] : L"";
    if (arguments) LocalFree(arguments);
    if (command == L"--server-service") return RunService();
    if (command == L"--server-agent") return RunAgent(eventName);
    if (command == L"--consent-service") return RunService(true);
    if (command == L"--consent-agent") return RunConsentAgent();
    if (command == L"--stop-user-host") {
        const auto window = FindWindowW(L"WindowsStreamHostWindow", nullptr);
        if (!window) return 0;
        if (eventName != L"--replace" || !IsUserAnAdmin())
            return PostMessageW(window, WM_COMMAND, kHostExitCommand, 0) ? 0 : 1;
        DWORD targetPid = 0;
        GetWindowThreadProcessId(window, &targetPid);
        HANDLE process = targetPid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, targetPid) : nullptr;
        uint64_t cookie = 0;
        if (process) {
            std::wstring exePath(32768, L'\0');
            DWORD size = static_cast<DWORD>(exePath.size());
            if (QueryFullProcessImageNameW(process, 0, exePath.data(), &size) && size) {
                exePath.resize(size);
                const auto iniPath = std::filesystem::path(exePath).parent_path() / L"host.ini";
                wchar_t tokenBuf[1024]{};
                GetPrivateProfileStringW(L"connection", L"token", L"", tokenBuf, _countof(tokenBuf), iniPath.c_str());
                cookie = HostControlAuthCookie(WideToUtf8(tokenBuf), targetPid);
                SecureZeroMemory(tokenBuf, sizeof tokenBuf);
            }
            CloseHandle(process);
        }
        const HostUpdateLock lock(5000);
        if (!lock || !cookie) return 1;
        return SendMessageTimeoutW(window, WM_COMMAND, MAKEWPARAM(kHostExitCommand, kHostReplacementNotification),
                                   static_cast<LPARAM>(static_cast<uint32_t>(cookie)),
                                   SMTO_ABORTIFHUNG | SMTO_BLOCK, 3000, nullptr) ? 0 : 1;
    }
    return -1;
}
}
