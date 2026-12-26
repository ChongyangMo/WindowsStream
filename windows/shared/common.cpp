#include "common.h"

#include <shlobj.h>

#include <cstdarg>
#include <cstdio>

namespace {
std::mutex g_dirMutex;
std::wstring g_runtimeDirectory;

struct LogState {
    std::mutex mutex;
    std::wstring path;
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~LogState() {
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    }
};

LogState& GetLogState() {
    static LogState state;
    return state;
}

std::wstring ComputeLogPath() {
    if (std::wstring portable = PortableDir(); !portable.empty()) {
        return portable + (GetFileAttributesW((portable + L"\\host.ini").c_str()) != INVALID_FILE_ATTRIBUTES
                           ? L"\\host.log" : L"\\client.log");
    }
    PWSTR base = nullptr;
    std::wstring path;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) {
        path = std::wstring(base) + L"\\WindowsStream";
        CreateDirectoryW(path.c_str(), nullptr);
        path += L"\\client.log";
    }
    CoTaskMemFree(base);
    return path;
}

std::wstring PreviousLogPath(const std::wstring& path) {
    const auto dot = path.find_last_of(L'.');
    if (dot != std::wstring::npos && path.find_last_of(L'\\') < dot) {
        return path.substr(0, dot) + L".previous" + path.substr(dot);
    }
    return path + L".previous";
}
}

void SetRuntimeDirectory(const std::wstring& directory) {
    {
        std::lock_guard lock(g_dirMutex);
        g_runtimeDirectory = directory;
    }
    auto& state = GetLogState();
    std::lock_guard lock(state.mutex);
    if (state.handle != INVALID_HANDLE_VALUE) {
        CloseHandle(state.handle);
        state.handle = INVALID_HANDLE_VALUE;
    }
    state.path.clear();
}

uint64_t NowMicros() {
    static const LARGE_INTEGER frequency = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<uint64_t>(now.QuadPart / frequency.QuadPart * 1000000 +
                                 now.QuadPart % frequency.QuadPart * 1000000 / frequency.QuadPart);
}

std::wstring PortableDir() {
    {
        std::lock_guard lock(g_dirMutex);
        if (!g_runtimeDirectory.empty()) return g_runtimeDirectory;
    }
    wchar_t module[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, module, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    std::wstring dir(module, n);
    const auto slash = dir.find_last_of(L'\\');
    if (slash == std::wstring::npos) return {};
    dir.erase(slash);
    return GetFileAttributesW((dir + L"\\client.ini").c_str()) != INVALID_FILE_ATTRIBUTES ||
           GetFileAttributesW((dir + L"\\host.ini").c_str()) != INVALID_FILE_ATTRIBUTES ? dir : std::wstring();
}

void LogLine(const char* format, ...) {
    char message[2048];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof message, format, args);
    va_end(args);

    SYSTEMTIME t{};
    GetLocalTime(&t);
    char line[2200];
    int n = snprintf(line, sizeof line, "%04d-%02d-%02d %02d:%02d:%02d.%03d %s\r\n", t.wYear, t.wMonth, t.wDay, t.wHour,
                     t.wMinute, t.wSecond, t.wMilliseconds, message);
    if (n <= 0) return;

    auto& state = GetLogState();
    std::lock_guard lock(state.mutex);
    if (state.path.empty()) state.path = ComputeLogPath();
    if (state.path.empty()) return;

    constexpr DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    if (state.handle == INVALID_HANDLE_VALUE) {
        state.handle = CreateFileW(state.path.c_str(), FILE_APPEND_DATA, share, nullptr, OPEN_ALWAYS, 0, nullptr);
    }
    if (state.handle != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER size{};
        if (GetFileSizeEx(state.handle, &size) && size.QuadPart > 4 * 1024 * 1024) {
            CloseHandle(state.handle);
            state.handle = INVALID_HANDLE_VALUE;
            const auto prev = PreviousLogPath(state.path);
            if (!MoveFileExW(state.path.c_str(), prev.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                state.handle = CreateFileW(state.path.c_str(), GENERIC_WRITE, share, nullptr, CREATE_ALWAYS, 0, nullptr);
            } else {
                state.handle = CreateFileW(state.path.c_str(), FILE_APPEND_DATA, share, nullptr, OPEN_ALWAYS, 0, nullptr);
            }
        }
    }
    if (state.handle != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        if (!WriteFile(state.handle, line, static_cast<DWORD>(n), &written, nullptr)) {
            CloseHandle(state.handle);
            state.handle = INVALID_HANDLE_VALUE;
        }
    }
}

std::wstring Utf8ToWide(const std::string& text) {
    if (text.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
    return out;
}

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}
