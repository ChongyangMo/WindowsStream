#include "manager.h"

void IpTunnel::Start(const std::wstring&) {
    // A 曾发生 0x3B 系统崩溃；在完成内核转储分析前保持禁用内核虚拟网卡隧道。
    if (!attempted_) LogLine("IP 隧道因系统崩溃排查保持禁用，未创建虚拟网卡或修改路由");
    attempted_ = true;
}

std::wstring IpTunnel::Status() { return L"disabled"; }
bool IpTunnel::Ready() { return false; }
bool IpTunnel::Starting() { return false; }

void IpTunnel::Stop() {
    if (stop_) SetEvent(stop_);
    if (process_) {
        if (WaitForSingleObject(process_, 8000) == WAIT_TIMEOUT) {
            LogLine("IP 隧道进程停止超时，强制终止子进程");
            TerminateProcess(process_, ERROR_TIMEOUT);
            WaitForSingleObject(process_, 2000);
        }
        CloseHandle(process_);
        process_ = nullptr;
    }
    if (stop_) { CloseHandle(stop_); stop_ = nullptr; }
    attempted_ = false;
    lastError_.clear();
}
