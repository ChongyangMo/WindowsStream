#pragma once
#include "../common.h"
#include <functional>
#include <string>

namespace viewer {
class ClipboardSync {
public:
    void OnLocalChanged(HWND window, bool allowed, bool protectedSession,
                        const std::function<void(const std::string&)>& sendUtf8);
    void ApplyRemote(HWND window, bool allowed, const std::wstring& text);

private:
    DWORD ownSequence_ = 0;
    std::string lastUtf8_;
};
}
