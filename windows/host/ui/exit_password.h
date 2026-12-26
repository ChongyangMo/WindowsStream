#pragma once
#include <windows.h>
#include <string>

class HostExitPassword {
public:
    bool Confirm(HWND owner, const std::string& expectedHashHex = {});
    void Cancel();
private:
    static INT_PTR CALLBACK DialogProc(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam);
    HWND dialog_ = nullptr;
    std::string expectedHashHex_;
};
