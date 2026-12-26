#include "../video.h"
#include "../diagnostics/freeze_trace.h"

namespace {
constexpr size_t kMaxQueueItems = 64;
constexpr size_t kMaxCachedInputViews = 16;

bool CheckRenderHr(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        LogLine("%s 失败 hr=0x%08X", what, static_cast<unsigned>(hr));
        return false;
    }
    return true;
}

bool IsDeviceLost(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}
}

bool VideoPipeline::Initialize(HWND window) {
    window_ = window;
    if (!CheckRenderHr(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET), "MFStartup")) return false;
    mfStarted_ = true;
    if (!CreateDeviceResources()) return false;

    running_ = true;
    thread_ = std::thread([this] { Run(); });
    return true;
}

void VideoPipeline::Shutdown() {
    {
        std::lock_guard lock(mutex_);
        running_ = false;
    }
    wake_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    ReleaseDeviceResources();
    if (mfStarted_) {
        MFShutdown();
        mfStarted_ = false;
    }
}

void VideoPipeline::Submit(EncodedFrame&& frame) {
    frame.enqueueMicros = NowMicros();
    bool overflowed = false;
    {
        std::lock_guard lock(mutex_);
        // 队列有界保护：防止解码异常或 GPU 重置期间内存无界增长。
        if (queue_.size() >= kMaxQueueItems) {
            if (frame.keyframe) {
                queue_.clear();
            } else {
                while (queue_.size() >= kMaxQueueItems) queue_.pop_front();
                overflowed = true;
            }
        }
        Item item;
        item.frame = std::move(frame);
        queue_.push_back(std::move(item));
        ControllerTrace().videoQueue = queue_.size();
        std::lock_guard statsLock(statsMutex_);
        stats_.maxQueue = std::max(stats_.maxQueue, static_cast<uint32_t>(queue_.size()));
    }
    if (overflowed && onDecodeError) onDecodeError();
    wake_.notify_one();
}

void VideoPipeline::SubmitLossless(std::vector<uint8_t>&& payload) {
    {
        std::lock_guard lock(mutex_);
        if (queue_.size() >= kMaxQueueItems) {
            return;
        }
        Item item;
        item.lossless = true;
        item.payload = std::move(payload);
        queue_.push_back(std::move(item));
        ControllerTrace().videoQueue = queue_.size();
    }
    wake_.notify_one();
}

void VideoPipeline::RequestResize() {
    {
        std::lock_guard lock(mutex_);
        resizePending_ = true;
    }
    wake_.notify_one();
}

void VideoPipeline::RequestRedraw() {
    {
        std::lock_guard lock(mutex_);
        redrawPending_ = true;
    }
    wake_.notify_one();
}

void VideoPipeline::ResetOverlay() {
    {
        std::lock_guard lock(mutex_);
        overlayResetPending_ = true;
    }
    wake_.notify_one();
}

VideoStats VideoPipeline::TakeStats() {
    std::lock_guard lock(statsMutex_);
    VideoStats result = stats_;
    stats_ = {};
    return result;
}

void VideoPipeline::Run() {
    auto& trace = ControllerTrace();
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ClearBackground();
    bool decodingProtected = false;
    for (;;) {
        std::deque<Item> items;
        bool resize = false, redraw = false, resetOverlay = false;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] {
                return !running_ || !queue_.empty() || resizePending_ || redrawPending_ || overlayResetPending_;
            });
            if (!running_) break;
            items.swap(queue_);
            trace.videoQueue = 0;
            resize = std::exchange(resizePending_, false);
            redraw = std::exchange(redrawPending_, false);
            resetOverlay = std::exchange(overlayResetPending_, false);
        }
        if (!device_ && !RecoverDevice()) {
            Sleep(500);
            continue;
        }
        if (resetOverlay) {
            const TraceActivity overlay(trace.videoWork, static_cast<uint16_t>(VideoWork::Overlay));
            ResetOverlayState(0, 0, 0);
        }
        if (resize) {
            const TraceActivity resizing(trace.videoWork, static_cast<uint16_t>(VideoWork::Resize));
            ResizeSwapChain();
        }

        ComPtr<IMFSample> latest;
        const EncodedFrame* newest = nullptr;
        bool overlayChanged = false;
        uint32_t videoItems = 0;
        uint32_t queueSamples = 0, decodeErrors = 0;
        uint64_t queueMicros = 0;
        uint64_t decodeStart = NowMicros();
        for (auto& item : items) {
            if (item.lossless) {
                const TraceActivity overlay(trace.videoWork, static_cast<uint16_t>(VideoWork::Overlay));
                ApplyLossless(item.payload);
                overlayChanged = true;
                continue;
            }
            const TraceActivity decoding(trace.videoWork, static_cast<uint16_t>(VideoWork::Decode));
            if (item.frame.protectedInput != decodingProtected) {
                decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
                decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
                lastSample_.Reset();
                latest.Reset();
                ClearBackground();
                decodingProtected = item.frame.protectedInput;
            }
            ApplyDirty(item.frame);
            if (item.frame.enqueueMicros && decodeStart >= item.frame.enqueueMicros) {
                queueMicros += decodeStart - item.frame.enqueueMicros;
                ++queueSamples;
            }
            if (!Decode(item.frame, latest)) {
                ++decodeErrors;
                ++trace.decodeErrors;
                if (onDecodeError) onDecodeError();
            }
            newest = &item.frame;
            ++videoItems;
        }
        uint64_t decodeEnd = NowMicros();
        if (videoItems) {
            std::lock_guard lock(statsMutex_);
            stats_.decodeMicros += decodeEnd - decodeStart;
            ++stats_.decodeBatches;
            stats_.queueMicros += queueMicros;
            stats_.queueSamples += queueSamples;
            stats_.decodeErrors += decodeErrors;
        }

        if (latest) {
            lastSample_ = latest;
            const bool presented = Render(lastSample_.Get());
            if (presented) protectedInput_.store(decodingProtected);
            uint64_t renderEnd = NowMicros();
            if (newest && !newest->refine) {
                diagFrames_ += videoItems;
                if (presented) diagPresents_++;
                diagBatches_++;
                diagMaxBatch_ = std::max(diagMaxBatch_, videoItems);
                diagDecodeMicros_ += decodeEnd - decodeStart;
                diagRenderMicros_ += renderEnd - decodeEnd;
            }
            if (diagSince_ == 0) diagSince_ = renderEnd;
            if (renderEnd - diagSince_ >= 2'000'000) {
                if (diagPresents_ > 0) {
                    double seconds = (renderEnd - diagSince_) / 1e6;
                    LogLine("性能 收到 %.1f fps，显示 %.1f fps，单批最多 %u 帧，解码 %.2f ms/批，渲染 %.2f ms", diagFrames_ / seconds,
                            diagPresents_ / seconds, diagMaxBatch_, diagDecodeMicros_ / 1000.0 / diagBatches_,
                            diagRenderMicros_ / 1000.0 / diagPresents_);
                }
                diagSince_ = renderEnd;
                diagFrames_ = diagPresents_ = diagBatches_ = diagMaxBatch_ = 0;
                diagDecodeMicros_ = diagRenderMicros_ = 0;
            }
            if (newest && !newest->refine && presented) {
                std::lock_guard lock(statsMutex_);
                stats_.presented++;
                stats_.renderMicros += renderEnd - decodeEnd;
                ++stats_.renderSamples;
            }
            LONGLONG sampleTime = 0;
            if (newest && !newest->refine && presented && clockOffsetValid && SUCCEEDED(latest->GetSampleTime(&sampleTime))) {
                int64_t captureLocal = sampleTime / 10 - clockOffsetMicros.load();
                int64_t latency = static_cast<int64_t>(NowMicros()) - captureLocal;
                if (latency > 0 && latency < 2'000'000) {
                    std::lock_guard lock(statsMutex_);
                    stats_.latencySumMicros += static_cast<uint64_t>(latency);
                    stats_.latencySamples++;
                }
            }
        } else if ((resize || redraw || overlayChanged || resetOverlay) && lastSample_) {
            Render(lastSample_.Get());
        } else if (resize || redraw) {
            ClearBackground();
        }
    }
    lastSample_.Reset();
    CoUninitialize();
}

void VideoPipeline::ResizeSwapChain() {
    if (!swapChain_) return;
    RECT client{};
    GetClientRect(window_, &client);
    UINT width = static_cast<UINT>(std::max<LONG>(client.right - client.left, 1));
    UINT height = static_cast<UINT>(std::max<LONG>(client.bottom - client.top, 1));
    if (width == backWidth_ && height == backHeight_) return;

    outputView_.Reset();
    backBufferView_.Reset();
    processor_.Reset();
    processorEnum_.Reset();
    inputViews_.clear();
    context_->ClearState();
    context_->Flush();
    HRESULT hr = swapChain_->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN,
                                           tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    if (IsDeviceLost(hr)) {
        RecoverDevice();
    } else if (CheckRenderHr(hr, "ResizeBuffers")) {
        backWidth_ = width;
        backHeight_ = height;
    }
}

bool VideoPipeline::EnsureProcessor(UINT width, UINT height) {
    if (processor_ && outputView_ && backBufferView_ && width == processorWidth_ && height == processorHeight_ &&
        fullRange_ == processorFullRange_) {
        return true;
    }

    outputView_.Reset();
    backBufferView_.Reset();
    processor_.Reset();
    processorEnum_.Reset();
    inputViews_.clear();

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
    content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    content.InputWidth = width;
    content.InputHeight = height;
    content.OutputWidth = backWidth_;
    content.OutputHeight = backHeight_;
    content.InputFrameRate = {60, 1};
    content.OutputFrameRate = {60, 1};
    content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
    if (!CheckRenderHr(videoDevice_->CreateVideoProcessorEnumerator(&content, &processorEnum_), "CreateVideoProcessorEnumerator") ||
        !CheckRenderHr(videoDevice_->CreateVideoProcessor(processorEnum_.Get(), 0, &processor_), "CreateVideoProcessor")) {
        return false;
    }

    ComPtr<ID3D11Texture2D> backBuffer;
    swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc{};
    outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    if (!CheckRenderHr(videoDevice_->CreateVideoProcessorOutputView(backBuffer.Get(), processorEnum_.Get(), &outputDesc, &outputView_),
                       "CreateVideoProcessorOutputView") ||
        !CheckRenderHr(device_->CreateRenderTargetView(backBuffer.Get(), nullptr, &backBufferView_), "CreateRenderTargetView")) {
        return false;
    }

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE inputSpace{};
    inputSpace.YCbCr_Matrix = 1;  // BT.709
    inputSpace.Nominal_Range = fullRange_ ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255 : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    videoContext_->VideoProcessorSetStreamColorSpace(processor_.Get(), 0, &inputSpace);
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE outputSpace{};
    outputSpace.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    videoContext_->VideoProcessorSetOutputColorSpace(processor_.Get(), &outputSpace);
    videoContext_->VideoProcessorSetStreamFrameFormat(processor_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    videoContext_->VideoProcessorSetStreamAutoProcessingMode(processor_.Get(), 0, FALSE);
    D3D11_VIDEO_COLOR black{};
    black.RGBA = {0.0f, 0.0f, 0.0f, 1.0f};
    videoContext_->VideoProcessorSetOutputBackgroundColor(processor_.Get(), FALSE, &black);

    processorWidth_ = width;
    processorHeight_ = height;
    processorFullRange_ = fullRange_;
    return true;
}

bool VideoPipeline::Render(IMFSample* sample) {
    auto& trace = ControllerTrace();
    const TraceActivity rendering(trace.videoWork, static_cast<uint16_t>(VideoWork::Render));
    ComPtr<ID3D11Texture2D> texture;
    UINT subresource = 0;
    if (softwareDecode_) {
        if (!UploadSoftwareNv12(sample, texture, subresource)) return false;
    } else {
        ComPtr<IMFMediaBuffer> buffer;
        ComPtr<IMFDXGIBuffer> dxgiBuffer;
        if (FAILED(sample->GetBufferByIndex(0, &buffer)) || FAILED(buffer.As(&dxgiBuffer)) ||
            FAILED(dxgiBuffer->GetResource(IID_PPV_ARGS(&texture))) || FAILED(dxgiBuffer->GetSubresourceIndex(&subresource))) {
            // 若解码器意外吐出非 DXGI 缓冲，尝试按软件 NV12 上传兜底。
            if (!UploadSoftwareNv12(sample, texture, subresource)) return false;
        }
    }
    D3D11_TEXTURE2D_DESC textureDesc{};
    texture->GetDesc(&textureDesc);
    if (!EnsureProcessor(textureDesc.Width, textureDesc.Height)) return false;

    // 使用持有 ComPtr 引用的有界缓存表，防止悬空指针 Key 与表面池引用耗尽。
    ComPtr<ID3D11VideoProcessorInputView> inputView;
    for (const auto& entry : inputViews_) {
        if (entry.texture.Get() == texture.Get() && entry.subresource == subresource) {
            inputView = entry.view;
            break;
        }
    }
    if (!inputView) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc{};
        inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        inputDesc.Texture2D.ArraySlice = subresource;
        if (!CheckRenderHr(videoDevice_->CreateVideoProcessorInputView(texture.Get(), processorEnum_.Get(), &inputDesc, &inputView),
                           "CreateVideoProcessorInputView")) {
            return false;
        }
        if (inputViews_.size() >= kMaxCachedInputViews) inputViews_.clear();
        inputViews_.push_back({texture, subresource, inputView});
    }

    int frameW = displayAperture_.right - displayAperture_.left;
    int frameH = displayAperture_.bottom - displayAperture_.top;
    Rect fit = VideoRect(static_cast<int>(backWidth_), static_cast<int>(backHeight_), frameW, frameH);
    RECT source = displayAperture_;
    RECT dest = {fit.x, fit.y, fit.x + fit.w, fit.y + fit.h};
    RECT target = {0, 0, static_cast<LONG>(backWidth_), static_cast<LONG>(backHeight_)};
    videoContext_->VideoProcessorSetStreamSourceRect(processor_.Get(), 0, TRUE, &source);
    videoContext_->VideoProcessorSetStreamDestRect(processor_.Get(), 0, TRUE, &dest);
    videoContext_->VideoProcessorSetOutputTargetRect(processor_.Get(), TRUE, &target);

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = inputView.Get();
    HRESULT hr = videoContext_->VideoProcessorBlt(processor_.Get(), outputView_.Get(), 0, 1, &stream);
    if (IsDeviceLost(hr)) {
        RecoverDevice();
        return false;
    }
    if (!CheckRenderHr(hr, "VideoProcessorBlt")) return false;

    DrawOverlay(fit, frameW, frameH);
    const TraceActivity presenting(trace.videoWork, static_cast<uint16_t>(VideoWork::Present));
    const auto result = swapChain_->Present(0, tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
    trace.presentResult = result;
    if (IsDeviceLost(result)) {
        RecoverDevice();
        return false;
    }
    if (FAILED(result) || result == DXGI_STATUS_OCCLUDED) return false;
    trace.lastPresent = GetTickCount64();
    ++trace.presented;
    return true;
}

void VideoPipeline::ClearBackground() {
    if (!swapChain_ || !device_) return;
    const TraceActivity clearing(ControllerTrace().videoWork, static_cast<uint16_t>(VideoWork::Clear));
    ComPtr<ID3D11Texture2D> backBuffer;
    if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) return;
    ComPtr<ID3D11RenderTargetView> target;
    if (FAILED(device_->CreateRenderTargetView(backBuffer.Get(), nullptr, &target))) return;
    const float color[4] = {0.07f, 0.07f, 0.08f, 1.0f};
    context_->ClearRenderTargetView(target.Get(), color);
    swapChain_->Present(0, tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
}
