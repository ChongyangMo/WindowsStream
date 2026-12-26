#include "session.h"
#include "version.h"
#include "stream.h"
#include "clipboard.h"
#include "cursor.h"
#include "exclusive_mouse.h"
#include "input.h"
#include "input_diagnostics.h"
#include "discovery.h"
#include "file_drag/sender.h"
#include "file_drag/receiver.h"
#include "remote_files.h"
#include "locate/locator.h"
#include "service/service.h"
#include <cstdio>
#include <thread>

namespace {
std::string AverageMicros(uint64_t elapsed, uint64_t samples) {
    if (!samples) return "无样本";
    char text[64]{};
    snprintf(text, sizeof text, "%.2f ms", elapsed / 1000.0 / samples);
    return text;
}

bool ReportCaptureStatus(HostChannel& channel, CaptureStatus status) {
    for (const auto& entry : kCaptureStatusText) {
        if (entry.status != status) continue;
        LogLine("%s", entry.message.data());
        Writer payload;
        payload.append(entry.message.data(), entry.message.size());
        return channel.Send(MsgHostInfo, payload);
    }
    return true;
}

bool Serve(HostChannel& channel, FrameStream& stream, const HostConfig& config,
           HWND owner, std::atomic<bool>& running, std::atomic<unsigned>& progress, bool& gpuRecovered) {
    CursorSender cursor;
    const auto version = "WindowsStream 被控端版本：" + WideToUtf8(HostVersion());
    Writer versionInfo;
    versionInfo.append(version.data(), version.size());
    if (!channel.Send(MsgHostInfo, versionInfo)) return false;
    const auto description = stream.Description();
    LogLine("视频链路：%s", description.c_str());
    Writer info;
    info.append(description.data(), description.size());
    if (!channel.Send(MsgHostInfo, info)) return false;
    auto initialTelemetry = EncodeTelemetry(stream.Telemetry());
    if (!channel.Send(MsgTelemetry, initialTelemetry)) return false;
    ClipboardBridge clipboard(owner);
    filedrag::Sender fileDrag(channel);
    filedrag::Receiver fileReceiver(channel);
    if (config.fileDrag && !servermode::SecureAgent() && (!fileDrag.Start() || !fileReceiver.Start())) return false;
    RemoteFilesHost remoteFiles(channel);
    if (!remoteFiles.Start(!config.remoteFilesIni.empty() && !servermode::SecureAgent(), config.remoteFilesIni)) return false;
    const bool allowExclusiveMouse = config.exclusiveMouse && !servermode::SecureAgent();
    const auto sendMouseState = [&](ExclusiveMouseState state, DWORD error = ERROR_SUCCESS) {
        Writer status;
        status.u8(static_cast<uint8_t>(state));
        status.u32(error);
        return channel.Send(MsgExclusiveMouseState, status);
    };
    if (allowExclusiveMouse && !sendMouseState(ExclusiveMouseState::Available)) return false;
    std::atomic<bool> connected{true};
    std::atomic<bool> forceKeyframe{true};
    std::atomic<bool> consentFrameSent{false};
    std::thread receiver([&] {
        InputInjector input;
        InputDiagnostics inputDiagnostics;
        ExclusiveMouse exclusiveMouse;
        const auto report = [&](const std::string& message) {
            if (message.empty()) return;
            LogLine("%s", message.c_str());
            Writer notice;
            notice.append(message.data(), message.size());
            if (!channel.Send(MsgHostInfo, notice)) connected = false;
        };
        bool mouseWasExclusive = false;
        uint8_t type = 0;
        std::vector<uint8_t> payload;
        while (running && connected && channel.Read(type, payload)) {
            if (mouseWasExclusive && !exclusiveMouse.Active()) {
                input.ReleaseAll();
                mouseWasExclusive = false;
                if (!sendMouseState(ExclusiveMouseState::Available)) break;
            }
            switch (type) {
                case MsgExclusiveMouse: {
                    if (payload.size() != 1 || payload[0] > 1 || !allowExclusiveMouse) break;
                    DWORD error = ERROR_SUCCESS;
                    if (payload[0]) {
                        error = exclusiveMouse.Start(owner);
                    } else {
                        if (mouseWasExclusive) input.ReleaseAll();
                        exclusiveMouse.Stop();
                    }
                    mouseWasExclusive = exclusiveMouse.Active();
                    if (error) LogLine("无法独占鼠标，错误码 %lu", error);
                    const auto state = error ? ExclusiveMouseState::Failed : mouseWasExclusive ?
                        ExclusiveMouseState::Active : ExclusiveMouseState::Available;
                    if (!sendMouseState(state, error)) connected = false;
                    break;
                }
                case MsgPing:
                    if (payload.size() == 8) {
                        Writer pong;
                        pong.u64(ReadU64(payload.data()));
                        pong.u64(NowMicros());
                        if (!channel.Send(MsgPong, pong)) connected = false;
                    }
                    break;
                case MsgRequestKeyframe:
                    if (payload.empty()) forceKeyframe = true;
                    break;
                case MsgSecureAttention:
                    if (payload.empty() && servermode::SecureAgent() && !servermode::RequestAttention())
                        LogLine("请求服务器安全注意序列失败：%lu", GetLastError());
                    break;
                case MsgClipboard:
                    if (config.clipboard && !clipboard.Apply(payload)) LogLine("写入文本剪贴板失败");
                    break;
                case MsgViewSize:
                case MsgMonitorMode:
                    // 首版按被控端真实主屏和配置输出，不修改分辨率或创建虚拟屏。
                    break;
                default:
                    if (servermode::ConsentAgent() && type == MsgKey) {
                        if (consentFrameSent && servermode::ConsentInput(type, payload)) input.Handle(type, payload);
                        SecureZeroMemory(payload.data(), payload.size());
                        break;
                    }
                    if (servermode::ConsentAgent() && (!consentFrameSent || !servermode::ConsentInput(type, payload))) break;
                    if (!remoteFiles.Handle(type, payload) && !fileReceiver.Handle(type, payload) && !fileDrag.Handle(type, payload, input)) {
                        const bool submitted = input.Handle(type, payload);
                        if (type == MsgMouseButton && !servermode::SecureAgent())
                            report(inputDiagnostics.MouseButton(payload, submitted, exclusiveMouse.Active()));
                    }
                    if (const auto error = input.TakeFailureNotice())
                        report("系统未接受键鼠操作，错误码 " + std::to_string(*error));
                    break;
            }
        }
        input.ReleaseAll();
        exclusiveMouse.Stop();
        connected = false;
        channel.Shutdown();
    });
    // 退回 GDI 期间后台探测 GPU 桌面复制，恢复后结束本次连接，由外层重建 GPU 链路。
    std::atomic<bool> gpuBack{false};
    std::thread prober;
    if (stream.GpuFallback()) prober = std::thread([&] {
        while (running && connected && !gpuBack) {
            for (int i = 0; i < 100 && running && connected; ++i) Sleep(100);
            if (running && connected && GpuCapture().Initialize(false)) gpuBack = true;
        }
    });
    stream.Start();
    StreamPacer pacer;
    uint64_t next = NowMicros();
    uint64_t lastClipboard = 0, lastCursor = 0, lastStats = next, frames = 0, bytes = 0, sendMicros = 0;
    int targetBitrate = config.bitrateMbps;
    int currentBitrate = stream.BitrateMbps() > 0 ? stream.BitrateMbps() : config.bitrateMbps;
    int stableWindows = 0;
    const uint64_t interval = 1000000 / stream.Fps();
    bool videoFailed = false, networkFailed = false;
    auto captureStatus = CaptureStatus::Ready;
    uint64_t nextCaptureStatusQuery = 0;
    VideoEncoder::Sink sink = [&](const uint8_t* data, size_t size, uint64_t timestamp, bool keyframe) {
        Writer video;
        video.u64(timestamp);
        video.u8(keyframe ? 1 : 0);
        video.append(data, size);
        const auto started = NowMicros();
        if (!channel.Send(MsgVideo, video)) { networkFailed = true; return false; }
        if (servermode::ConsentAgent()) consentFrameSent = true;
        sendMicros += NowMicros() - started;
        ++frames; bytes += video.bytes.size() + 5;
        return true;
    };
    while (running && connected) {
        if (servermode::ConsentAgent() && !servermode::ConsentActive()) break;
        progress.fetch_add(1, std::memory_order_relaxed);
        if (gpuBack) {
            gpuRecovered = true;
            LogLine("GPU 桌面复制已恢复，重建连接切回 GPU 采集");
            break;
        }
        if (!stream.Pump(sink)) { videoFailed = !networkFailed; break; }
        auto now = NowMicros();
        if (now >= next) {
            bool submitted = false;
            const bool request = forceKeyframe.exchange(false);
            if (!stream.Capture(request, submitted, sink)) {
                if (stream.CaptureLost()) LogLine("采集源中断（合盖、屏幕关闭或桌面切换），保留当前编码配置重新建立连接");
                videoFailed = !networkFailed && !stream.CaptureLost();
                break;
            }
            auto status = captureStatus;
            if (!stream.CapturePaused()) status = CaptureStatus::Ready;
            else if (captureStatus == CaptureStatus::Ready || now >= nextCaptureStatusQuery) {
                status = servermode::QueryCapturePauseStatus();
                nextCaptureStatusQuery = now + 500000;
            }
            if (captureStatus != status) {
                captureStatus = status;
                if (!ReportCaptureStatus(channel, status)) break;
            }
            if (request && !submitted) forceKeyframe = true;
            // 落后时跳到最新采样时刻，不堆积过期桌面或补发一串历史帧。
            next += interval;
            if (next < NowMicros()) next = NowMicros() + interval;
        }
        if (now - lastCursor >= 20000) {
            lastCursor = now;
            if (!cursor.Poll(channel)) break;
        }
        if (config.clipboard && now - lastClipboard >= 200000) {
            lastClipboard = now;
            std::string text;
            if (clipboard.Read(text)) {
                Writer payload;
                payload.append(text.data(), text.size());
                if (!channel.Send(MsgClipboard, payload)) break;
            }
        }
        now = NowMicros();
        if (now - lastStats >= 2000000) {
            const double seconds = (now - lastStats) / 1e6;
            const auto metrics = stream.TakeMetrics();
            auto sample = stream.Telemetry();
            sample.sampleMillis = static_cast<uint32_t>((now - lastStats) / 1000);
            sample.captureMilliFps = static_cast<uint32_t>(metrics.captured * 1000 / seconds);
            sample.submitMilliFps = static_cast<uint32_t>(metrics.submitted * 1000 / seconds);
            sample.outputMilliFps = static_cast<uint32_t>(frames * 1000 / seconds);
            sample.kbps = static_cast<uint32_t>(bytes * 8 / seconds / 1000);
            auto average = [](uint64_t us, uint64_t count) { return count ? static_cast<uint32_t>(us / count) : kUnknownMetric; };
            sample.captureUs = average(metrics.captureMicros, metrics.captured);
            sample.submitUs = average(metrics.submitMicros, metrics.submitAttempts);
            sample.outputAgeUs = average(metrics.outputAgeMicros, metrics.outputAgeSamples);
            sample.sendUs = average(sendMicros, frames);
            sample.skipped = static_cast<uint32_t>(metrics.skipped);
            auto encodedTelemetry = EncodeTelemetry(sample);
            if (!channel.Send(MsgTelemetry, encodedTelemetry)) break;
            // 根据平均发送耗时动态调整硬件编码码率，在弱网或中转场景避免缓冲积压与卡顿。
            if (stream.BitrateMbps() > 0 && frames > 0) {
                const uint64_t avgSendUs = sendMicros / frames;
                if (avgSendUs > 15000) {
                    stableWindows = 0;
                    const int nextBitrate = std::max(2, currentBitrate * 3 / 4);
                    if (nextBitrate < currentBitrate) {
                        currentBitrate = nextBitrate;
                        stream.AdjustBitrate(currentBitrate);
                    }
                } else if (avgSendUs < 3000 && currentBitrate < targetBitrate) {
                    if (++stableWindows >= 3) {
                        stableWindows = 0;
                        currentBitrate = std::min(targetBitrate, currentBitrate + std::max(2, (targetBitrate - currentBitrate) / 2));
                        stream.AdjustBitrate(currentBitrate);
                    }
                } else {
                    stableWindows = 0;
                }
            }
            char message[1024]{};
            snprintf(message, sizeof message,
                "视频统计：采集 %.1f 帧每秒，提交 %.1f，输出 %.1f，%.1f Mbps；采集 %s，提交调用 %s，采集到编码输出 %s，发送 %s；背压跳过 %llu，待编码 %u",
                metrics.captured / seconds, metrics.submitted / seconds, frames / seconds, bytes * 8 / seconds / 1e6,
                AverageMicros(metrics.captureMicros, metrics.captured).c_str(),
                AverageMicros(metrics.submitMicros, metrics.submitAttempts).c_str(),
                AverageMicros(metrics.outputAgeMicros, metrics.outputAgeSamples).c_str(),
                AverageMicros(sendMicros, frames).c_str(),
                static_cast<unsigned long long>(metrics.skipped), stream.Pending());
            LogLine("%s", message);
            Writer telemetry;
            telemetry.append(message, strlen(message));
            if (!channel.Send(MsgHostInfo, telemetry)) break;
            frames = bytes = sendMicros = 0;
            lastStats = now;
        }
        pacer.Wait(next > now ? next - now : 100);
    }
    connected = false;
    channel.Shutdown();
    receiver.join();
    if (prober.joinable()) prober.join();
    return videoFailed;
}
}

void HostServer::Stop() {
    running_ = false;
    std::lock_guard lock(mutex_);
    if (channel_) channel_->Shutdown();
}

std::wstring HostServer::ConnectedLocalAddress() {
    std::lock_guard lock(mutex_);
    return connectedLocalAddress_;
}

void HostServer::Run(const HostConfig& config, HWND owner, const std::function<void(const std::wstring&)>& status) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const HRESULT media = SUCCEEDED(com) ? MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET) : com;
    if (FAILED(media)) {
        LogLine("初始化媒体服务失败：0x%08X", static_cast<unsigned>(media));
        status(L"初始化失败");
        if (SUCCEEDED(com)) CoUninitialize();
        return;
    }
    {
        DiscoveryResponder discovery;
        discovery.Start(config);
        HostConfig activeConfig = config;
        servermode::DesktopBinding desktop;
        while (running_) {
            progress_.fetch_add(1, std::memory_order_relaxed);
            if (!desktop.Attach()) {
                const auto error = GetLastError();
                HostChannel::CloseListener();
                MFShutdown();
                CoUninitialize();
                LogLine("服务器桌面切换暂未完成，重新启动会话代理：%lu", error);
                return;
            }
            FrameStream stream;
            status(L"正在初始化画面");
            if (!stream.Initialize(activeConfig)) {
                LogLine("初始化视频链路失败，请检查被控端日志");
                status(L"画面初始化失败");
                for (int i = 0; i < 20 && running_; ++i) Sleep(100);
                continue;
            }
            auto channel = std::make_shared<HostChannel>();
            status(config.reverse ? L"正在连接" : L"等待连接");
            unsigned failures = 0;
            while (running_ && !channel->Open(config, Locator().Current(), running_, progress_)) {
                progress_.fetch_add(1, std::memory_order_relaxed);
                // 连续两次连不上就在网线链路上寻找控制端的当前地址。
                if (config.reverse && (Locator().Current().empty() || ++failures >= 2)) Locator().Find(running_);
                for (int i = 0; i < 10 && running_; ++i) Sleep(100);
                channel = std::make_shared<HostChannel>();
            }
            {
                std::lock_guard lock(mutex_);
                channel_ = channel;
                if (!running_) channel->Shutdown();
            }
            if (running_ && channel->Authenticate(config.token, stream.Width(), stream.Height(), stream.Fps(), servermode::ConsentAgent())) {
                {
                    std::lock_guard lock(mutex_);
                    connectedLocalAddress_ = channel->LocalAddress();
                }
                status(L"已连接");
                LogLine("控制端已通过认证：%s", WideToUtf8(Locator().Current()).c_str());
                if (config.reverse) Locator().Succeeded();
                bool gpuRecovered = false;
                if (Serve(*channel, stream, activeConfig, owner, running_, progress_, gpuRecovered) && config.encoder == L"auto") {
                    if (activeConfig.encoder != L"software") {
                        activeConfig.encoder = L"software";
                        LogLine("硬件视频路径运行失败，下一次连接改用 GPU 采集和系统软件编码");
                    } else {
                        activeConfig.capture = L"gdi";
                        LogLine("GPU 兼容路径运行失败，下一次连接使用 GDI；升级通道仍然保留");
                    }
                }
                LogLine("控制连接已断开");
            } else if (running_ && config.reverse) {
                // DHCP 旧地址可能已分配给其他设备，TCP 可连通也要在认证失败后重新发现。
                channel->Shutdown();
                Locator().Find(running_);
            }
            {
                std::lock_guard lock(mutex_);
                connectedLocalAddress_.clear();
                channel_.reset();
            }
            channel->Shutdown();
            for (int i = 0; i < 10 && running_; ++i) Sleep(100);
        }
    }
    HostChannel::CloseListener();
    MFShutdown();
    CoUninitialize();
}
