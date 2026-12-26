#include "upload_progress.h"
#include "../../resources/resource.h"
#include <commctrl.h>

namespace filedrag {
namespace {
constexpr UINT_PTR kProgressTimer = 1;

struct DialogState {
    HWND viewer = nullptr;
    std::shared_ptr<UploadProgress> progress;
    int lastPercent = -1;
    bool finished = false;
};

void Refresh(HWND dialog, DialogState& state) {
    const auto result = state.progress->result.load();
    if (!IsWindow(state.viewer) || result == UploadProgress::Result::Complete || result == UploadProgress::Result::Cancelled) {
        DestroyWindow(dialog);
        return;
    }
    if (result == UploadProgress::Result::Failed) {
        if (!state.finished) {
            state.finished = true;
            SetDlgItemTextW(dialog, IDC_UPLOAD_STATUS, L"文件发送失败");
            const auto close = GetDlgItem(dialog, IDCANCEL);
            ShowWindow(close, SW_SHOW);
            SetFocus(close);
        }
        return;
    }

    const auto sent = state.progress->sent.load(std::memory_order_relaxed);
    const int percent = sent >= state.progress->total ? 100 : static_cast<int>(100 * (sent / state.progress->total));
    if (percent == state.lastPercent) return;
    state.lastPercent = percent;
    SendDlgItemMessageW(dialog, IDC_UPLOAD_PROGRESS, PBM_SETPOS, percent, 0);
    const auto text = percent == 100 ? std::wstring(L"100% · 等待被控端确认…") : std::to_wstring(percent) + L"%";
    SetDlgItemTextW(dialog, IDC_UPLOAD_STATUS, text.c_str());
}

INT_PTR CALLBACK DialogProcedure(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        auto* state = reinterpret_cast<DialogState*>(lParam);
        SetWindowLongPtrW(dialog, DWLP_USER, reinterpret_cast<LONG_PTR>(state));
        SendDlgItemMessageW(dialog, IDC_UPLOAD_PROGRESS, PBM_SETRANGE32, 0, 100);
        // 上传期间允许点击关闭/取消按钮中止传输。
        ShowWindow(GetDlgItem(dialog, IDCANCEL), SW_SHOW);
        if (SetTimer(dialog, kProgressTimer, 100, nullptr)) Refresh(dialog, *state);
        else {
            LogLine("无法启动文件发送进度更新，错误码 %lu", GetLastError());
            DestroyWindow(dialog);
        }
        return TRUE;
    }

    auto* state = reinterpret_cast<DialogState*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (!state) return FALSE;
    if (message == WM_TIMER && wParam == kProgressTimer) {
        Refresh(dialog, *state);
        return TRUE;
    }
    if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wParam) == IDCANCEL)) {
        if (!state->finished) {
            state->progress->cancelRequested.store(true, std::memory_order_relaxed);
        }
        DestroyWindow(dialog);
        return TRUE;
    }
    if (message == WM_NCDESTROY) {
        KillTimer(dialog, kProgressTimer);
        SetWindowLongPtrW(dialog, DWLP_USER, 0);
        delete state;
        return TRUE;
    }
    return FALSE;
}
}

void ShowUploadProgress(HWND viewer, std::shared_ptr<UploadProgress> progress) {
    if (!progress || progress->result.load() == UploadProgress::Result::Complete) return;
    const auto owner = GetAncestor(viewer, GA_ROOT);
    if (!owner) return;
    const INITCOMMONCONTROLSEX controls{sizeof controls, ICC_PROGRESS_CLASS};
    if (!InitCommonControlsEx(&controls)) {
        LogLine("无法初始化文件发送进度条");
        return;
    }
    auto* state = new DialogState{viewer, std::move(progress)};
    HWND dialog = CreateDialogParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_UPLOAD_PROGRESS), owner,
                                     DialogProcedure, reinterpret_cast<LPARAM>(state));
    if (!dialog) {
        LogLine("无法打开文件发送进度窗口，错误码 %lu", GetLastError());
        delete state;
        return;
    }
    ShowWindow(dialog, SW_SHOWNOACTIVATE);
}
}
