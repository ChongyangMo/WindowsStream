#include "../video.h"
#include "../diagnostics/freeze_trace.h"

#include <codecapi.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <cstring>

namespace {
bool CheckHr(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        LogLine("%s 失败 hr=0x%08X", what, static_cast<unsigned>(hr));
        return false;
    }
    return true;
}
}

bool VideoPipeline::CreateDeviceResources() {
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 2, D3D11_SDK_VERSION,
                                   &device_, nullptr, &context_);
    if (FAILED(hr)) {
        LogLine("硬件 D3D11 设备不可用（0x%08X），回退到 WARP 软件渲染设备", static_cast<unsigned>(hr));
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                               levels, 2, D3D11_SDK_VERSION, &device_, nullptr, &context_);
        if (!CheckHr(hr, "D3D11CreateDevice(WARP)")) return false;
    }
    ComPtr<ID3D10Multithread> multithread;
    if (SUCCEEDED(device_.As(&multithread))) {
        multithread->SetMultithreadProtected(TRUE);
    }
    if (!CheckHr(device_.As(&videoDevice_), "ID3D11VideoDevice") ||
        !CheckHr(context_.As(&videoContext_), "ID3D11VideoContext")) {
        return false;
    }

    ComPtr<IDXGIDevice1> dxgiDevice;
    if (FAILED(device_.As(&dxgiDevice))) return false;
    dxgiDevice->SetMaximumFrameLatency(1);
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDevice->GetAdapter(&adapter))) return false;
    DXGI_ADAPTER_DESC adapterDesc{};
    if (SUCCEEDED(adapter->GetDesc(&adapterDesc))) {
        LogLine("显卡：%s", WideToUtf8(adapterDesc.Description).c_str());
    }
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return false;
    ComPtr<IDXGIFactory5> factory5;
    tearing_ = false;
    if (SUCCEEDED(factory.As(&factory5))) {
        BOOL allow = FALSE;
        if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof allow))) {
            tearing_ = allow != FALSE;
        }
    }

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 3;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.Scaling = DXGI_SCALING_NONE;
    desc.Flags = tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    if (!CheckHr(factory->CreateSwapChainForHwnd(device_.Get(), window_, &desc, nullptr, nullptr, &swapChain_),
                 "CreateSwapChainForHwnd")) {
        return false;
    }
    factory->MakeWindowAssociation(window_, DXGI_MWA_NO_ALT_ENTER);
    swapChain_->GetDesc1(&desc);
    backWidth_ = desc.Width;
    backHeight_ = desc.Height;

    if (!CheckHr(MFCreateDXGIDeviceManager(&resetToken_, &deviceManager_), "MFCreateDXGIDeviceManager") ||
        !CheckHr(deviceManager_->ResetDevice(device_.Get(), resetToken_), "ResetDevice") ||
        !CreateDecoder() || !CreateOverlayPipeline()) {
        return false;
    }
    LogLine("视频管线就绪（%s，撕裂模式 %s）", softwareDecode_ ? "软件解码回退" : "D3D11 硬件解码",
            tearing_ ? "可用" : "不可用");
    return true;
}

void VideoPipeline::ReleaseDeviceResources() {
    lastSample_.Reset();
    inputViews_.clear();
    outputView_.Reset();
    backBufferView_.Reset();
    processor_.Reset();
    processorEnum_.Reset();
    processorWidth_ = processorHeight_ = 0;
    softwareNv12_.Reset();
    softwareNv12W_ = softwareNv12H_ = 0;
    overlayTexture_.Reset();
    overlayView_.Reset();
    maskTexture_.Reset();
    maskView_.Reset();
    overlayWidth_ = overlayHeight_ = 0;
    overlayVS_.Reset();
    overlayPS_.Reset();
    overlayParams_.Reset();
    pointSampler_.Reset();
    linearSampler_.Reset();
    opaqueBlend_.Reset();
    rasterizer_.Reset();
    decoder_.Reset();
    deviceManager_.Reset();
    swapChain_.Reset();
    videoContext_.Reset();
    videoDevice_.Reset();
    context_.Reset();
    device_.Reset();
    backWidth_ = backHeight_ = 0;
}

bool VideoPipeline::RecoverDevice() {
    LogLine("检测到 D3D11 设备重置或丢失，正在重建视频渲染与解码管线");
    ReleaseDeviceResources();
    if (!CreateDeviceResources()) {
        LogLine("重建视频渲染与解码管线失败");
        return false;
    }
    ResetOverlayState(0, 0, 0);
    if (onDecodeError) onDecodeError();
    return true;
}

bool VideoPipeline::CreateDecoder() {
    softwareDecode_ = false;
    if (!CheckHr(CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&decoder_)),
                 "创建 H.264 解码器")) {
        return false;
    }
    ComPtr<IMFAttributes> attributes;
    if (SUCCEEDED(decoder_->GetAttributes(&attributes)) && attributes) {
        UINT32 d3dAware = FALSE;
        attributes->GetUINT32(MF_SA_D3D11_AWARE, &d3dAware);
        attributes->SetUINT32(CODECAPI_AVDecVideoAcceleration_H264, TRUE);
        attributes->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);
        ComPtr<ICodecAPI> codecApi;
        if (SUCCEEDED(decoder_.As(&codecApi))) {
            VARIANT value{};
            value.vt = VT_UI4;
            value.ulVal = TRUE;
            codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &value);
        }
        if (!d3dAware || FAILED(decoder_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                                         reinterpret_cast<ULONG_PTR>(deviceManager_.Get())))) {
            LogLine("硬件 H.264 解码不可用，自动回退到系统软件解码路径");
            softwareDecode_ = true;
            attributes->SetUINT32(CODECAPI_AVDecVideoAcceleration_H264, FALSE);
        }
    } else {
        softwareDecode_ = true;
    }

    ComPtr<IMFMediaType> input;
    MFCreateMediaType(&input);
    input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    input->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    input->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(input.Get(), MF_MT_FRAME_SIZE, 1920, 1080);
    MFSetAttributeRatio(input.Get(), MF_MT_FRAME_RATE, 60, 1);
    if (!CheckHr(decoder_->SetInputType(0, input.Get(), 0), "设置解码输入格式") || !SetOutputType()) {
        return false;
    }
    decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

bool VideoPipeline::SetOutputType() {
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> type;
        HRESULT hr = decoder_->GetOutputAvailableType(0, i, &type);
        if (FAILED(hr)) {
            LogLine("解码器没有 NV12 输出格式");
            return false;
        }
        GUID subtype{};
        type->GetGUID(MF_MT_SUBTYPE, &subtype);
        if (subtype != MFVideoFormat_NV12) {
            continue;
        }
        if (!CheckHr(decoder_->SetOutputType(0, type.Get(), 0), "设置解码输出格式")) {
            return false;
        }
        UINT32 width = 0, height = 0;
        MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width, &height);
        decodeWidth_ = width;
        decodeHeight_ = height;
        UINT32 stride = width;
        type->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride);
        decodeStride_ = static_cast<LONG>(stride);
        MFVideoArea area{};
        if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof area, nullptr))) {
            displayAperture_ = {area.OffsetX.value, area.OffsetY.value, area.OffsetX.value + static_cast<LONG>(area.Area.cx),
                                area.OffsetY.value + static_cast<LONG>(area.Area.cy)};
        } else {
            displayAperture_ = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        }
        frameWidth_ = displayAperture_.right - displayAperture_.left;
        frameHeight_ = displayAperture_.bottom - displayAperture_.top;
        UINT32 range = MFNominalRange_16_235;
        type->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &range);
        fullRange_ = range == MFNominalRange_0_255;
        LogLine("解码输出 %ux%u，显示区域 %dx%d，%s", width, height, frameWidth_.load(), frameHeight_.load(),
                fullRange_ ? "全范围" : "有限范围");
        return true;
    }
}

bool VideoPipeline::Decode(const EncodedFrame& frame, ComPtr<IMFSample>& latest) {
    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(frame.data.size()), &buffer))) return false;
    BYTE* p = nullptr;
    buffer->Lock(&p, nullptr, nullptr);
    std::memcpy(p, frame.data.data(), frame.data.size());
    buffer->Unlock();
    buffer->SetCurrentLength(static_cast<DWORD>(frame.data.size()));

    ComPtr<IMFSample> sample;
    MFCreateSample(&sample);
    sample->AddBuffer(buffer.Get());
    sample->SetSampleTime(static_cast<LONGLONG>(frame.captureMicros) * 10);
    if (frame.keyframe) {
        sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
    }

    HRESULT hr = decoder_->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        DrainOutput(latest);
        hr = decoder_->ProcessInput(0, sample.Get(), 0);
    }
    if (FAILED(hr)) {
        LogLine("ProcessInput 失败 hr=0x%08X", static_cast<unsigned>(hr));
        return false;
    }
    return DrainOutput(latest);
}

bool VideoPipeline::DrainOutput(ComPtr<IMFSample>& latest) {
    MFT_OUTPUT_STREAM_INFO info{};
    decoder_->GetOutputStreamInfo(0, &info);
    const bool providesSamples = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;

    for (;;) {
        ComPtr<IMFSample> supplied;
        if (!providesSamples) {
            ComPtr<IMFMediaBuffer> buffer;
            const DWORD needed = std::max<DWORD>(info.cbSize, decodeWidth_ * decodeHeight_ * 3 / 2);
            if (FAILED(MFCreateSample(&supplied)) || FAILED(MFCreateMemoryBuffer(std::max<DWORD>(needed, 65536), &buffer))) {
                return false;
            }
            supplied->AddBuffer(buffer.Get());
        }
        MFT_OUTPUT_DATA_BUFFER output{};
        output.pSample = supplied.Get();
        DWORD status = 0;
        HRESULT hr = decoder_->ProcessOutput(0, 1, &output, &status);
        if (output.pEvents) {
            output.pEvents->Release();
        }
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            return true;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (!SetOutputType()) return false;
            decoder_->GetOutputStreamInfo(0, &info);
            continue;
        }
        if (FAILED(hr)) {
            LogLine("ProcessOutput 失败 hr=0x%08X", static_cast<unsigned>(hr));
            return false;
        }
        if (output.pSample == supplied.Get()) latest = supplied;
        else latest.Attach(output.pSample);
        if (latest) {
            auto& trace = ControllerTrace();
            trace.lastDecode = GetTickCount64();
            ++trace.decoded;
        }
        std::lock_guard lock(statsMutex_);
        stats_.decoded++;
    }
}

bool VideoPipeline::UploadSoftwareNv12(IMFSample* sample, ComPtr<ID3D11Texture2D>& texture, UINT& subresource) {
    if (!decodeWidth_ || !decodeHeight_) return false;
    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) return false;
    BYTE* data = nullptr;
    DWORD currentLen = 0;
    if (FAILED(buffer->Lock(&data, nullptr, &currentLen))) return false;

    const UINT w = decodeWidth_;
    const UINT h = decodeHeight_;
    const size_t stride = decodeStride_ > 0 ? static_cast<size_t>(decodeStride_) : static_cast<size_t>(w);
    const size_t expected = stride * h * 3 / 2;
    bool ok = currentLen >= expected;
    if (ok) {
        if (!softwareNv12_ || softwareNv12W_ != w || softwareNv12H_ != h) {
            softwareNv12_.Reset();
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = w;
            desc.Height = h;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_NV12;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_DECODER;
            if (FAILED(device_->CreateTexture2D(&desc, nullptr, &softwareNv12_))) {
                desc.BindFlags = 0;
                ok = SUCCEEDED(device_->CreateTexture2D(&desc, nullptr, &softwareNv12_));
            }
            if (ok) { softwareNv12W_ = w; softwareNv12H_ = h; }
        }
        if (ok) {
            context_->UpdateSubresource(softwareNv12_.Get(), 0, nullptr, data, static_cast<UINT>(stride), 0);
            texture = softwareNv12_;
            subresource = 0;
        }
    }
    buffer->Unlock();
    return ok;
}
