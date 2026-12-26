#pragma once
#include "capture.h"
#include "config.h"
#include "encoder_hw.h"
#include "encoder_gpu_software.h"
#include "../shared/telemetry.h"

struct StreamMetrics {
    uint64_t captured = 0, submitted = 0, skipped = 0, outputs = 0;
    uint64_t captureMicros = 0, submitMicros = 0, outputAgeMicros = 0;
    uint64_t submitAttempts = 0, outputAgeSamples = 0;
};

class FrameStream {
public:
    bool Initialize(const HostConfig& config);
    void Start() { if (hardware_) hardware_->Arm(); }
    void AdjustBitrate(int bitrateMbps) { if (hardware_) hardware_->SetBitrateMbps(bitrateMbps); }
    int BitrateMbps() const { return hardware_ ? hardware_->BitrateMbps() : 0; }
    bool Pump(const VideoEncoder::Sink& sink);
    bool Capture(bool keyframe, bool& submitted, const VideoEncoder::Sink& sink);
    int Width() const { return capture_.Width(); }
    int Height() const { return capture_.Height(); }
    int Fps() const { return fps_; }
    std::string Description() const;
    StreamMetrics TakeMetrics();
    unsigned Pending() const { return hardware_ ? hardware_->Pending() : 0; }
    HostTelemetry Telemetry() const;
    // 配置允许 GPU 采集却因安全桌面等临时原因退回 GDI；恢复后需重建视频链路。
    bool GpuFallback() const { return gpuWanted_ && !capture_.IsGpu(); }
    // 采集源失效（包括首帧之前），重新协商时保留编码策略。
    bool CaptureLost() const { return captureLost_; }
    bool CapturePaused() const { return capturePaused_; }
private:
    VideoEncoder::Sink Measure(const VideoEncoder::Sink& sink);
    DesktopCapture capture_;
    std::unique_ptr<HardwareEncoder> hardware_;
    std::unique_ptr<VideoEncoder> software_;
    std::unique_ptr<GpuSoftwareEncoder> gpuSoftware_;
    StreamMetrics metrics_;
    int fps_ = 0, requestedFps_ = 0;
    bool gpuWanted_ = false, capturePaused_ = false, captureLost_ = false;
};

// 细粒度等待由系统定时器完成；不以忙等占用 CPU，也不依赖默认 15.6 ms 的线程睡眠粒度。
class StreamPacer {
public:
    StreamPacer();
    ~StreamPacer();
    void Wait(uint64_t microseconds);
private:
    HANDLE timer_ = nullptr;
    bool period_ = false;
};
