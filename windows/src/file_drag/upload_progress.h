#pragma once

#include "../common.h"
#include <memory>

namespace filedrag {
struct UploadProgress {
    enum class Result { Sending, Complete, Failed, Cancelled };

    explicit UploadProgress(double totalBytes) : total(totalBytes) {}

    const double total;
    std::atomic<double> sent{0};
    std::atomic<Result> result{Result::Sending};
    std::atomic<bool> cancelRequested{false};
};

// 使用非模态进度窗，避免大文件上传锁死整个多标签工作区，并支持用户随时取消。
void ShowUploadProgress(HWND viewer, std::shared_ptr<UploadProgress> progress);
}
