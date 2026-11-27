#include "elevation.h"
#include "keepalive.h"
#include "../config.h"
#include "../../shared/host_control.h"
#include "../../shared/update_package.h"
#include <filesystem>
#include <shellapi.h>
#include <winsafer.h>

bool RelaunchStandardHost() {
    SAFER_LEVEL_HANDLE level = nullptr;
    HANDLE token = nullptr;
    if (SaferCreateLevel(SAFER_SCOPEID_USER, SAFER_LEVELID_NORMALUSER, SAFER_LEVEL_OPEN, &level, nullptr)) {
        SaferComputeTokenFromLevel(level, nullptr, &token, 0, nullptr);
        SaferCloseLevel(level);
    }
    if (!token) {
        LogLine("无法生成普通用户令牌");
        return false;
    }
    alignas(SID) BYTE sid[SECURITY_MAX_SID_SIZE]{};
    DWORD bytes = sizeof sid;
    TOKEN_MANDATORY_LABEL label{{sid, SE_GROUP_INTEGRITY}};
    STARTUPINFOW startup{sizeof startup};
    GetStartupInfoW(&startup);
    PROCESS_INFORMATION child{};
    auto command = std::wstring(GetCommandLineW());
    const auto module = updates::ModulePath();
    HANDLE membershipToken = nullptr;
    BOOL admin = TRUE;
    const bool configured = CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, sid, &bytes) &&
        DuplicateToken(token, SecurityIdentification, &membershipToken) &&
        CheckTokenMembership(membershipToken, sid, &admin);
    if (membershipToken) CloseHandle(membershipToken);
    bytes = sizeof sid;
    const bool launched = configured && !admin && CreateWellKnownSid(WinMediumLabelSid, nullptr, sid, &bytes) &&
        SetTokenInformation(token, TokenIntegrityLevel, &label, sizeof label + bytes) &&
        CreateProcessAsUserW(token, module.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
                             nullptr, nullptr, &startup, &child);
    if (!launched) LogLine("以普通权限启动被控端失败，系统错误 %lu", GetLastError());
    CloseHandle(token);
    if (launched) {
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
    }
    return launched;
}

bool RequestHostElevation(HWND owner) {
    const std::filesystem::path module = updates::ModulePath();
    const auto folder = module.parent_path();
    std::wstring launcher(32768, L'\0');
    const auto length = GetPrivateProfileStringW(L"package", L"launcher", L"", launcher.data(),
        static_cast<DWORD>(launcher.size()), (folder / L"package.ini").c_str());
    launcher.resize(length);
    const auto created = ProcessCreation(GetCurrentProcess());
    if (module.empty() || !created || (!launcher.empty() && !std::filesystem::path(launcher).is_absolute())) {
        LogLine("无法准备被控端权限交接");
        return false;
    }
    const auto arguments = L"--upgrade-admin " + std::to_wstring(GetCurrentProcessId()) + L" " + std::to_wstring(created);
    SHELLEXECUTEINFOW request{sizeof request};
    request.hwnd = owner;
    request.fMask = SEE_MASK_FLAG_NO_UI;
    request.lpVerb = L"runas";
    request.lpFile = launcher.empty() ? module.c_str() : launcher.c_str();
    request.lpParameters = arguments.c_str();
    request.lpDirectory = folder.c_str();
    request.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&request)) return true;
    const auto error = GetLastError();
    if (error == ERROR_CANCELLED) {
        LogLine("用户取消升级管理员权限");
        return true;
    }
    LogLine("启动管理员权限被控端失败，系统错误 %lu", error);
    return false;
}

bool FinishHostElevation(DWORD parentId, uint64_t created) {
    if (!parentId || !created) return false;
    HANDLE parent = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, parentId);
    if (!parent) return false;
    std::wstring path(32768, L'\0');
    DWORD count = static_cast<DWORD>(path.size());
    const bool valid = ProcessCreation(parent) == created &&
        QueryFullProcessImageNameW(parent, 0, path.data(), &count);
    path.resize(count);
    DWORD session = 0, parentSession = 0, windowPid = 0;
    std::error_code error;
    const HWND window = FindWindowW(L"WindowsStreamHostWindow", nullptr);
    if (window) GetWindowThreadProcessId(window, &windowPid);
    const bool stopped = valid && parentId == windowPid &&
        ProcessIdToSessionId(parentId, &parentSession) && ProcessIdToSessionId(GetCurrentProcessId(), &session) &&
        session == parentSession && std::filesystem::equivalent(path, updates::ModulePath(), error) && !error &&
        PostMessageW(window, WM_COMMAND, MAKEWPARAM(kHostExitCommand, kHostReplacementNotification), 0) &&
        WaitForSingleObject(parent, 15000) == WAIT_OBJECT_0;
    CloseHandle(parent);
    return stopped;
}
