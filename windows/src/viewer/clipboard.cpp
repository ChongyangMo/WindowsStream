#include "clipboard.h"
#include "../runtime/workspace.h"
#include <cstring>

namespace viewer {
namespace {
std::wstring ReadClipboardText(HWND window) {
    std::wstring text;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (OpenClipboard(window)) {
            if (HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
                if (auto* p = static_cast<const wchar_t*>(GlobalLock(data))) {
                    text = p;
                    GlobalUnlock(data);
                }
            }
            CloseClipboard();
            break;
        }
        Sleep(10);
    }
    return text;
}

std::wstring ReplaceAll(std::wstring text, const std::wstring& from, const std::wstring& to) {
    for (size_t pos = 0; (pos = text.find(from, pos)) != std::wstring::npos; pos += to.size()) {
        text.replace(pos, from.size(), to);
    }
    return text;
}
}

void ClipboardSync::OnLocalChanged(HWND window, bool allowed, bool protectedSession,
                                   const std::function<void(const std::string&)>& sendUtf8) {
    if (!ViewerHasFocus(window) || !allowed || protectedSession) return;
    if (GetClipboardSequenceNumber() == ownSequence_) return;
    std::string utf8 = WideToUtf8(ReplaceAll(ReadClipboardText(window), L"\r\n", L"\n"));
    if (utf8.empty() || utf8 == lastUtf8_ || utf8.size() > 4 * 1024 * 1024) return;
    lastUtf8_ = utf8;
    sendUtf8(utf8);
}

void ClipboardSync::ApplyRemote(HWND window, bool allowed, const std::wstring& text) {
    if (!ViewerHasFocus(window) || !allowed) return;
    std::string utf8 = WideToUtf8(text);
    if (utf8 == lastUtf8_) return;
    lastUtf8_ = utf8;
    std::wstring windowsText = ReplaceAll(ReplaceAll(text, L"\r\n", L"\n"), L"\n", L"\r\n");
    size_t bytes = (windowsText.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!memory) return;
    void* destination = GlobalLock(memory);
    if (!destination) { GlobalFree(memory); return; }
    std::memcpy(destination, windowsText.c_str(), bytes);
    GlobalUnlock(memory);
    if (OpenClipboard(window)) {
        EmptyClipboard();
        if (!SetClipboardData(CF_UNICODETEXT, memory)) GlobalFree(memory);
        CloseClipboard();
        ownSequence_ = GetClipboardSequenceNumber();
    } else {
        GlobalFree(memory);
    }
}
}
