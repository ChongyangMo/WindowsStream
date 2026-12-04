#include "assist_host.h"
#include "config.h"
#include "session.h"
#include "../shared/app_icon.h"
#include <thread>

namespace {
constexpr UINT kStatus = WM_APP + 1;

LRESULT CALLBACK AssistWindow(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_CREATE:
            CreateWindowW(L"STATIC", L"正在启动", WS_CHILD | WS_VISIBLE | SS_CENTER,
                12, 16, 250, 24, window, reinterpret_cast<HMENU>(2), nullptr, nullptr);
            CreateWindowW(L"BUTTON", L"结束协助", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                75, 52, 125, 30, window, reinterpret_cast<HMENU>(1), nullptr, nullptr);
            return 0;
        case kStatus: {
            const std::unique_ptr<std::wstring> status(reinterpret_cast<std::wstring*>(lParam));
            SetDlgItemTextW(window, 2, status->c_str());
            return 0;
        }
        case WM_COMMAND:
            if (LOWORD(wParam) == 1) DestroyWindow(window);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}
}

int RunHelperAssist(HINSTANCE instance, bool silent) {
    if (!HostIsAdministrator()) {
        LogLine("Helper 远程协助只在管理员权限下启动");
        return 1;
    }

    HostConfig config;
    std::wstring error;
    if (!LoadHostConfig(config, error) || config.reverse || config.bindHost != L"127.0.0.1") {
        LogLine("Helper 远程协助要求被控端只监听本机回环地址");
        return 1;
    }
    config.clipboard = config.fileDrag = config.exclusiveMouse = false;
    config.remoteFilesIni.clear();

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
    WNDCLASSW type{};
    type.hInstance = instance;
    type.lpszClassName = silent ? L"WindowsStreamHelperAssistSilent" : L"WindowsStreamHelperAssist";
    type.lpfnWndProc = silent ? DefWindowProcW : AssistWindow;
    type.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    type.hIcon = silent ? nullptr : LoadAppIcon();
    RegisterClassW(&type);
    const HWND window = silent
        ? CreateWindowW(type.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr)
        : CreateWindowW(type.lpszClassName, L"WindowsStream 远程协助",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, CW_USEDEFAULT, CW_USEDEFAULT, 290, 130,
            nullptr, nullptr, instance, nullptr);
    if (!window) { WSACleanup(); return 1; }
    if (!silent) ShowWindow(window, SW_SHOWNORMAL);

    HostServer server;
    std::thread worker([&] {
        server.Run(config, window, [window, silent](const std::wstring& status) {
            if (silent) return;
            auto* copy = new std::wstring(status);
            if (!PostMessageW(window, kStatus, 0, reinterpret_cast<LPARAM>(copy))) delete copy;
        });
    });
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (silent || !IsDialogMessageW(window, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    server.Stop();
    worker.join();
    WSACleanup();
    return 0;
}
