#pragma once

#include "../common.h"

namespace filedrag {
struct UploadProgress {
    enum class Result { Sending, Complete, Failed };

    explicit UploadProgress(double totalBytes) : total(totalBytes) {}

    const double total;
    std::atomic<double> sent{0};
    std::atomic<Result> result{Result::Sending};
};

void ShowUploadProgress(HWND viewer, const UploadProgress& progress);
}
