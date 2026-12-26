#include "../video.h"

#include <d3dcompiler.h>
#include <cstring>

namespace {
bool CheckOverlayHr(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        LogLine("%s 失败 hr=0x%08X", what, static_cast<unsigned>(hr));
        return false;
    }
    return true;
}

// LZ4 块格式解码（与 Apple Compression 的 COMPRESSION_LZ4_RAW 对应）。输出必须恰好填满 dst。
bool Lz4Decompress(const uint8_t* src, size_t srcSize, uint8_t* dst, size_t dstSize) {
    const uint8_t* ip = src;
    const uint8_t* const iend = src + srcSize;
    uint8_t* op = dst;
    uint8_t* const oend = dst + dstSize;
    while (ip < iend) {
        unsigned token = *ip++;
        size_t literals = token >> 4;
        if (literals == 15) {
            unsigned b;
            do {
                if (ip >= iend) return false;
                b = *ip++;
                literals += b;
            } while (b == 255);
        }
        if (literals > static_cast<size_t>(iend - ip) || literals > static_cast<size_t>(oend - op)) return false;
        std::memcpy(op, ip, literals);
        op += literals;
        ip += literals;
        if (ip >= iend) break;
        if (iend - ip < 2) return false;
        size_t offset = static_cast<size_t>(ip[0]) | static_cast<size_t>(ip[1]) << 8;
        ip += 2;
        if (offset == 0 || offset > static_cast<size_t>(op - dst)) return false;
        size_t match = token & 15;
        if (match == 15) {
            unsigned b;
            do {
                if (ip >= iend) return false;
                b = *ip++;
                match += b;
            } while (b == 255);
        }
        match += 4;
        if (match > static_cast<size_t>(oend - op)) return false;
        const uint8_t* from = op - offset;
        for (size_t i = 0; i < match; ++i) op[i] = from[i];
        op += match;
    }
    return op == oend;
}

const char kOverlayShader[] = R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut VS(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2(id & 1, id >> 1);
    o.uv = uv;
    o.pos = float4(uv.x * 2 - 1, 1 - uv.y * 2, 0, 1);
    return o;
}
Texture2D<float4> Image : register(t0);
Texture2D<float> Mask : register(t1);
SamplerState Smp : register(s0);
cbuffer Params : register(b0) { float2 ImageSize; float TileSize; float Unused; };
float4 PS(VSOut i) : SV_Target {
    int2 texel = int2(min(i.uv * ImageSize, ImageSize - 1));
    if (Mask.Load(int3(texel / (int)TileSize, 0)) < 0.5) discard;
    return Image.Sample(Smp, i.uv);
}
)";
}

bool VideoPipeline::CreateOverlayPipeline() {
    ComPtr<ID3DBlob> vs, ps, errors;
    if (FAILED(D3DCompile(kOverlayShader, sizeof kOverlayShader - 1, "overlay", nullptr, nullptr, "VS", "vs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs, &errors)) ||
        FAILED(D3DCompile(kOverlayShader, sizeof kOverlayShader - 1, "overlay", nullptr, nullptr, "PS", "ps_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps, &errors))) {
        LogLine("编译覆盖层着色器失败：%s", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        return false;
    }
    if (!CheckOverlayHr(device_->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &overlayVS_), "CreateVertexShader") ||
        !CheckOverlayHr(device_->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &overlayPS_), "CreatePixelShader")) {
        return false;
    }

    D3D11_BUFFER_DESC params{};
    params.ByteWidth = 16;
    params.Usage = D3D11_USAGE_DEFAULT;
    params.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SAMPLER_DESC sampler{};
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    D3D11_SAMPLER_DESC linear = sampler;
    linear.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    D3D11_RASTERIZER_DESC raster{};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;
    raster.DepthClipEnable = TRUE;
    return CheckOverlayHr(device_->CreateBuffer(&params, nullptr, &overlayParams_), "CreateBuffer") &&
           CheckOverlayHr(device_->CreateSamplerState(&sampler, &pointSampler_), "CreateSamplerState") &&
           CheckOverlayHr(device_->CreateSamplerState(&linear, &linearSampler_), "CreateSamplerState") &&
           CheckOverlayHr(device_->CreateRasterizerState(&raster, &rasterizer_), "CreateRasterizerState");
}

void VideoPipeline::ResetOverlayState(int width, int height, int tileSize) {
    overlayTexture_.Reset();
    overlayView_.Reset();
    maskTexture_.Reset();
    maskView_.Reset();
    overlayWidth_ = overlayHeight_ = 0;
    overlayTile_ = tilesX_ = tilesY_ = 0;
    tileValid_.clear();
    tileDirtySerial_.clear();
    validTiles_ = 0;
    maskChanged_ = false;
    if (tileSize > 0 && width > 0 && height > 0) {
        EnsureGrid((width + tileSize - 1) / tileSize, (height + tileSize - 1) / tileSize, tileSize);
        EnsureTextures(width, height);
    }
}

void VideoPipeline::EnsureGrid(int tilesX, int tilesY, int tileSize) {
    if (tilesX == tilesX_ && tilesY == tilesY_ && tileSize == overlayTile_) return;
    overlayTexture_.Reset();
    overlayView_.Reset();
    maskTexture_.Reset();
    maskView_.Reset();
    overlayWidth_ = overlayHeight_ = 0;
    overlayTile_ = tileSize;
    tilesX_ = tilesX;
    tilesY_ = tilesY;
    tileValid_.assign(static_cast<size_t>(tilesX) * tilesY, 0);
    tileDirtySerial_.assign(static_cast<size_t>(tilesX) * tilesY, 0);
    pendingTiles_.clear();
    validTiles_ = 0;
    maskChanged_ = true;
}

void VideoPipeline::EnsureTextures(int width, int height) {
    if (overlayTexture_ && width == overlayWidth_ && height == overlayHeight_) return;
    overlayTexture_.Reset();
    overlayView_.Reset();
    maskTexture_.Reset();
    maskView_.Reset();
    overlayWidth_ = overlayHeight_ = 0;
    std::fill(tileValid_.begin(), tileValid_.end(), uint8_t{0});
    pendingTiles_.clear();
    validTiles_ = 0;
    maskChanged_ = true;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_TEXTURE2D_DESC maskDesc = desc;
    maskDesc.Width = static_cast<UINT>(tilesX_);
    maskDesc.Height = static_cast<UINT>(tilesY_);
    maskDesc.Format = DXGI_FORMAT_R8_UNORM;
    if (!CheckOverlayHr(device_->CreateTexture2D(&desc, nullptr, &overlayTexture_), "创建无损纹理") ||
        !CheckOverlayHr(device_->CreateShaderResourceView(overlayTexture_.Get(), nullptr, &overlayView_), "无损纹理视图") ||
        !CheckOverlayHr(device_->CreateTexture2D(&maskDesc, nullptr, &maskTexture_), "创建掩码纹理") ||
        !CheckOverlayHr(device_->CreateShaderResourceView(maskTexture_.Get(), nullptr, &maskView_), "掩码纹理视图")) {
        overlayTexture_.Reset();
        overlayView_.Reset();
        maskTexture_.Reset();
        maskView_.Reset();
        return;
    }
    overlayWidth_ = width;
    overlayHeight_ = height;
}

void VideoPipeline::ApplyDirty(const EncodedFrame& frame) {
    if (!frame.hasDirty || frame.tileSize <= 0 || frame.tilesX <= 0 || frame.tilesY <= 0) return;
    EnsureGrid(frame.tilesX, frame.tilesY, frame.tileSize);
    size_t count = static_cast<size_t>(tilesX_) * tilesY_;
    for (size_t i = 0; i < count && (i >> 3) < frame.dirtyBits.size(); ++i) {
        if (frame.dirtyBits[i >> 3] & (1u << (i & 7))) {
            if (tileValid_[i]) {
                tileValid_[i] = 0;
                --validTiles_;
                maskChanged_ = true;
            }
            if (static_cast<int32_t>(frame.dirtySerial - tileDirtySerial_[i]) > 0) {
                tileDirtySerial_[i] = frame.dirtySerial;
            }
        }
    }
}

void VideoPipeline::ApplyLossless(const std::vector<uint8_t>& payload) {
    if (payload.size() < 13) return;
    const uint8_t* p = payload.data();
    const uint8_t* end = p + payload.size();
    uint32_t serial = ReadU32(p);
    int width = ReadU16(p + 4), height = ReadU16(p + 6), tile = ReadU16(p + 8), count = ReadU16(p + 10);
    bool final = (p[12] & 1) != 0;
    p += 13;
    if (width <= 0 || height <= 0 || tile <= 0) return;
    EnsureGrid((width + tile - 1) / tile, (height + tile - 1) / tile, tile);
    EnsureTextures(width, height);
    if (!overlayTexture_) return;
    if (serial != pendingSerial_) {
        pendingTiles_.clear();
        pendingSerial_ = serial;
    }

    tileBuffer_.resize(static_cast<size_t>(tile) * tile * 4);
    for (int n = 0; n < count; ++n) {
        if (end - p < 8) break;
        int tx = ReadU16(p), ty = ReadU16(p + 2);
        uint32_t lengthField = ReadU32(p + 4);
        p += 8;
        bool raw = (lengthField & 0x8000'0000u) != 0;
        size_t length = lengthField & 0x7FFF'FFFFu;
        if (length > static_cast<size_t>(end - p) || tx >= tilesX_ || ty >= tilesY_) break;
        int w = std::min(tile, width - tx * tile);
        int h = std::min(tile, height - ty * tile);
        size_t rawSize = static_cast<size_t>(w) * h * 4;
        bool ok = raw ? (length == rawSize) : Lz4Decompress(p, length, tileBuffer_.data(), rawSize);
        const uint8_t* pixels = raw ? p : tileBuffer_.data();
        p += length;
        size_t i = static_cast<size_t>(ty) * tilesX_ + tx;
        if (!ok || static_cast<int32_t>(serial - tileDirtySerial_[i]) < 0) continue;
        D3D11_BOX box{static_cast<UINT>(tx * tile), static_cast<UINT>(ty * tile), 0,
                      static_cast<UINT>(tx * tile + w), static_cast<UINT>(ty * tile + h), 1};
        context_->UpdateSubresource(overlayTexture_.Get(), 0, &box, pixels, static_cast<UINT>(w * 4), 0);
        pendingTiles_.push_back(i);
    }
    if (!final) return;

    int applied = 0;
    for (size_t i : pendingTiles_) {
        if (static_cast<int32_t>(serial - tileDirtySerial_[i]) < 0) continue;
        if (!tileValid_[i]) {
            tileValid_[i] = 1;
            ++validTiles_;
            maskChanged_ = true;
        }
        ++applied;
    }
    pendingTiles_.clear();
    std::lock_guard lock(statsMutex_);
    stats_.losslessTiles += static_cast<uint32_t>(applied);
}

void VideoPipeline::DrawOverlay(const Rect& dest, int frameW, int frameH) {
    if (!overlayEnabled || !overlayView_ || validTiles_ <= 0 || overlayWidth_ != frameW || overlayHeight_ != frameH || !backBufferView_) {
        return;
    }
    if (maskChanged_) {
        std::vector<uint8_t> mask(tileValid_.size());
        for (size_t i = 0; i < mask.size(); ++i) mask[i] = tileValid_[i] ? 255 : 0;
        context_->UpdateSubresource(maskTexture_.Get(), 0, nullptr, mask.data(), static_cast<UINT>(tilesX_), 0);
        maskChanged_ = false;
    }
    float params[4] = {static_cast<float>(overlayWidth_), static_cast<float>(overlayHeight_), static_cast<float>(overlayTile_), 0};
    context_->UpdateSubresource(overlayParams_.Get(), 0, nullptr, params, 0, 0);

    D3D11_VIEWPORT viewport{static_cast<float>(dest.x), static_cast<float>(dest.y), static_cast<float>(dest.w),
                            static_cast<float>(dest.h), 0.0f, 1.0f};
    ID3D11RenderTargetView* targets[] = {backBufferView_.Get()};
    ID3D11ShaderResourceView* views[] = {overlayView_.Get(), maskView_.Get()};
    bool exact = dest.w == frameW && dest.h == frameH;
    ID3D11SamplerState* sampler = exact ? pointSampler_.Get() : linearSampler_.Get();
    context_->OMSetRenderTargets(1, targets, nullptr);
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    context_->RSSetState(rasterizer_.Get());
    context_->RSSetViewports(1, &viewport);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context_->VSSetShader(overlayVS_.Get(), nullptr, 0);
    context_->PSSetShader(overlayPS_.Get(), nullptr, 0);
    context_->PSSetShaderResources(0, 2, views);
    context_->PSSetSamplers(0, 1, &sampler);
    ID3D11Buffer* buffers[] = {overlayParams_.Get()};
    context_->PSSetConstantBuffers(0, 1, buffers);
    context_->Draw(4, 0);
    ID3D11ShaderResourceView* none[2] = {};
    context_->PSSetShaderResources(0, 2, none);
}
