#include "elevation.h"
#include "keepalive.h"
#include "../../shared/host_control.h"
#include "../../shared/update_package.h"
#include <filesystem>
#include <shellapi.h>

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
