#include "../../shared/common.h"
#include "../../shared/crypto.h"
#include "../../shared/update_package.h"
#include "exit_password.h"
#include "../../resources/resource.h"

namespace {
// 默认兼容密码 "123456" 的 SHA-256（仅当 host.ini 未配置 [security] exit_password / exit_password_sha256 时使用）。
constexpr char kDefaultExitPasswordHash[] = "8d969eef6ecad3c29a3a629280e686cf0c3f5d5a86aff3ca12020c923adc6c92";
}

bool HostExitPassword::Confirm(HWND owner, const std::string& expectedHashHex) {
    if (dialog_) {
        SetForegroundWindow(dialog_);
        return false;
    }
    expectedHashHex_ = expectedHashHex.size() == 64 ? expectedHashHex : std::string(kDefaultExitPasswordHash);
    const auto result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_HOST_EXIT_PASSWORD), owner,
        DialogProc, reinterpret_cast<LPARAM>(this));
    const DWORD error = result == -1 ? GetLastError() : ERROR_SUCCESS;
    dialog_ = nullptr;
    if (result == -1) LogLine("无法打开退出密码窗口：%lu", error);
    return result == IDOK;
}

void HostExitPassword::Cancel() {
    if (dialog_) EndDialog(dialog_, IDCANCEL);
}

INT_PTR CALLBACK HostExitPassword::DialogProc(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_INITDIALOG:
            SetWindowLongPtrW(dialog, GWLP_USERDATA, lParam);
            reinterpret_cast<HostExitPassword*>(lParam)->dialog_ = dialog;
            return TRUE;
        case WM_CLOSE:
            EndDialog(dialog, IDCANCEL);
            return TRUE;
        case WM_COMMAND:
            if (LOWORD(wParam) == IDCANCEL) {
                EndDialog(dialog, IDCANCEL);
                return TRUE;
            }
            if (LOWORD(wParam) == IDOK) {
                auto* self = reinterpret_cast<HostExitPassword*>(GetWindowLongPtrW(dialog, GWLP_USERDATA));
                wchar_t entered[128]{};
                GetDlgItemTextW(dialog, IDC_HOST_EXIT_PASSWORD, entered, _countof(entered));
                std::string utf8 = WideToUtf8(entered);
                SecureZeroMemory(entered, sizeof entered);
                SetDlgItemTextW(dialog, IDC_HOST_EXIT_PASSWORD, L"");

                uint8_t digest[32]{};
                std::vector<uint8_t> expected;
                const bool matches = self &&
                    updates::Unhex(self->expectedHashHex_, expected) && expected.size() == 32 &&
                    Sha256(reinterpret_cast<const uint8_t*>(utf8.data()), utf8.size(), digest) &&
                    SecureEqual(digest, expected.data(), 32);
                if (!utf8.empty()) SecureZeroMemory(utf8.data(), utf8.size());
                SecureZeroMemory(digest, sizeof digest);

                if (matches) EndDialog(dialog, IDOK);
                else {
                    ShowWindow(GetDlgItem(dialog, IDC_HOST_EXIT_ERROR), SW_SHOW);
                    SetFocus(GetDlgItem(dialog, IDC_HOST_EXIT_PASSWORD));
                }
                return TRUE;
            }
            break;
    }
    return FALSE;
}
