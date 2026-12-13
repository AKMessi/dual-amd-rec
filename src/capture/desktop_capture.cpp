#include "capture/desktop_capture.hpp"
#include "common/simd_copy.hpp"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace dualamd {

namespace {

// Animated SMPTE-style color bars + smooth gradient + moving motion block rendered directly
// on the capture GPU (RX 6400) as DXGI_FORMAT_B8G8R8A8_UNORM for end-to-end self-testing.
constexpr const char* kTestPatternHlsl = R"HLSL(
cbuffer PatternParams : register(b0)
{
    uint width;
    uint height;
    uint frameIndex;
    uint pad0;
};

RWTexture2D<unorm float4> OutBgra : register(u0);

[numthreads(8, 8, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= width || dtid.y >= height)
        return;

    float3 rgb = float3(0.0f, 0.0f, 0.0f);
    if (dtid.y < (height * 3) / 4)
    {
        uint bar = (dtid.x * 8) / width;
        if (bar == 0)      rgb = float3(1.0f, 1.0f, 1.0f); // White
        else if (bar == 1) rgb = float3(1.0f, 1.0f, 0.0f); // Yellow
        else if (bar == 2) rgb = float3(0.0f, 1.0f, 1.0f); // Cyan
        else if (bar == 3) rgb = float3(0.0f, 1.0f, 0.0f); // Green
        else if (bar == 4) rgb = float3(1.0f, 0.0f, 1.0f); // Magenta
        else if (bar == 5) rgb = float3(1.0f, 0.0f, 0.0f); // Red
        else if (bar == 6) rgb = float3(0.0f, 0.0f, 1.0f); // Blue
        else               rgb = float3(0.0f, 0.0f, 0.0f); // Black
    }
    else
    {
        float t = float(dtid.x) / float(width);
        rgb = float3(t, t, t);
    }

    uint boxX = (frameIndex * 12) % (width - 120);
    uint boxY = (height / 2) - 40;
    if (dtid.x >= boxX && dtid.x < boxX + 120 && dtid.y >= boxY && dtid.y < boxY + 80)
    {
        rgb = float3(0.95f, 0.25f, 0.10f);
    }

    OutBgra[dtid.xy] = float4(rgb, 1.0f);
}
)HLSL";

struct alignas(16) PatternParamsCB {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frameIndex = 0;
    uint32_t pad0 = 0;
};

} // namespace

DesktopCapture::~DesktopCapture() {
    Stop();
}

bool DesktopCapture::Initialize(
    const D3D11DeviceBundle& captureDevice,
    const DesktopCaptureConfig& config,
    Nv12FramePool* framePool,
    Nv12FrameQueue* frameQueue,
    std::string& errorOut) {
    if (!captureDevice.device || !captureDevice.context || !captureDevice.adapter) {
        errorOut = "DesktopCapture::Initialize received incomplete D3D11DeviceBundle.";
        return false;
    }
    if (framePool == nullptr || frameQueue == nullptr) {
        errorOut = "DesktopCapture::Initialize received null framePool or frameQueue.";
        return false;
    }

    deviceBundle_ = captureDevice;
    config_ = config;
    framePool_ = framePool;
    frameQueue_ = frameQueue;
    hasValidFrame_ = false;
    cursorState_ = CursorOverlayState{};

    if (!pacer_.Initialize(errorOut)) {
        return false;
    }

    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (ev == nullptr) {
        errorOut = "CreateEventW(captureStopEvent) failed (Win32 error " +
                   std::to_string(GetLastError()) + ").";
        return false;
    }
    stopEvent_.Reset(ev);

    if (config_.useTestPattern) {
        if (!InitTestPatternGenerator(errorOut)) {
            return false;
        }
    } else {
        if (!InitDuplication(errorOut)) {
            return false;
        }
    }

    outWidth_ = (config_.outWidth > 0) ? config_.outWidth : (srcWidth_ & ~1u);
    outHeight_ = (config_.outHeight > 0) ? config_.outHeight : (srcHeight_ & ~1u);

    if (!converter_.Initialize(
            deviceBundle_.device.Get(),
            srcWidth_,
            srcHeight_,
            outWidth_,
            outHeight_,
            config_.scaleFilter,
            config_.enableDither,
            errorOut)) {
        return false;
    }

    if (!InitStagingRing(errorOut)) {
        return false;
    }

    return true;
}

bool DesktopCapture::InitTestPatternGenerator(std::string& errorOut) {
    // Keep 1080p minimum source so 720p tests exercise the Lanczos2 downscaler, while
    // 1440p and 4K test-pattern runs render native 1:1 2560x1440 / 3840x2160 frames.
    srcWidth_ = std::max<uint32_t>(1920u, config_.outWidth & ~1u);
    srcHeight_ = std::max<uint32_t>(1080u, config_.outHeight & ~1u);

    Microsoft::WRL::ComPtr<ID3DBlob> csBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> errBlob;
    HRESULT hr = D3DCompile(
        kTestPatternHlsl,
        std::strlen(kTestPatternHlsl),
        "TestPattern.hlsl",
        nullptr,
        nullptr,
        "CSMain",
        "cs_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        &csBlob,
        &errBlob);
    if (FAILED(hr)) {
        std::string msg;
        if (errBlob && errBlob->GetBufferPointer() != nullptr) {
            msg.assign(static_cast<const char*>(errBlob->GetBufferPointer()), errBlob->GetBufferSize());
        }
        errorOut = "D3DCompile(TestPattern.hlsl) failed: " + FormatHResult(hr) + (msg.empty() ? "" : ("\n" + msg));
        return false;
    }

    hr = deviceBundle_.device->CreateComputeShader(
        csBlob->GetBufferPointer(), csBlob->GetBufferSize(), nullptr, &testPatternCs_);
    if (FAILED(hr)) {
        errorOut = "CreateComputeShader(TestPattern) failed: " + FormatHResult(hr);
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(PatternParamsCB);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = deviceBundle_.device->CreateBuffer(&cbDesc, nullptr, &testPatternCb_);
    if (FAILED(hr)) {
        errorOut = "CreateBuffer(TestPatternCB) failed: " + FormatHResult(hr);
        return false;
    }

    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width = srcWidth_;
    texDesc.Height = srcHeight_;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    hr = deviceBundle_.device->CreateTexture2D(&texDesc, nullptr, &lastDesktopTex_);
    if (FAILED(hr)) {
        errorOut = "CreateTexture2D(TestPattern BGRA) failed: " + FormatHResult(hr);
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = texDesc.Format;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    hr = deviceBundle_.device->CreateShaderResourceView(lastDesktopTex_.Get(), &srvDesc, &lastDesktopSrv_);
    if (FAILED(hr)) {
        errorOut = "CreateShaderResourceView(TestPattern BGRA) failed: " + FormatHResult(hr);
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = texDesc.Format;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    hr = deviceBundle_.device->CreateUnorderedAccessView(lastDesktopTex_.Get(), &uavDesc, &testPatternUav_);
    if (FAILED(hr)) {
        errorOut = "CreateUnorderedAccessView(TestPattern BGRA) failed: " + FormatHResult(hr);
        return false;
    }

    lastDesktopDesc_ = texDesc;
    hasValidFrame_ = true;
    return true;
}

void DesktopCapture::RenderTestPatternFrame(uint32_t frameIdx) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(deviceBundle_.context->Map(testPatternCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        PatternParamsCB params{};
        params.width = srcWidth_;
        params.height = srcHeight_;
        params.frameIndex = frameIdx;
        std::memcpy(mapped.pData, &params, sizeof(params));
        deviceBundle_.context->Unmap(testPatternCb_.Get(), 0);
    }

    ID3D11Buffer* cbs[1] = { testPatternCb_.Get() };
    ID3D11UnorderedAccessView* uavs[1] = { testPatternUav_.Get() };
    deviceBundle_.context->CSSetShader(testPatternCs_.Get(), nullptr, 0);
    deviceBundle_.context->CSSetConstantBuffers(0, 1, cbs);
    deviceBundle_.context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
    deviceBundle_.context->Dispatch((srcWidth_ + 7u) / 8u, (srcHeight_ + 7u) / 8u, 1);

    ID3D11UnorderedAccessView* nullUavs[1] = { nullptr };
    deviceBundle_.context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
}

bool DesktopCapture::UploadCursorTexture(
    uint32_t width,
    uint32_t height,
    uint32_t shapeType,
    const std::vector<uint8_t>& rgbaPixels) {
    if (width == 0 || height == 0 || rgbaPixels.size() < static_cast<size_t>(width) * height * 4) {
        return false;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = (shapeType == 2u) ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem = rgbaPixels.data();
    initData.SysMemPitch = width * 4;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    if (FAILED(deviceBundle_.device->CreateTexture2D(&desc, &initData, &tex))) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = desc.Format;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(deviceBundle_.device->CreateShaderResourceView(tex.Get(), &srvDesc, &srv))) {
        return false;
    }

    cursorTex_ = tex;
    cursorSrv_ = srv;
    cursorState_.width = width;
    cursorState_.height = height;
    cursorState_.shapeType = shapeType;
    cursorState_.srv = cursorSrv_.Get();
    return true;
}

bool DesktopCapture::UpdatePointerFromFrame(const DXGI_OUTDUPL_FRAME_INFO& frameInfo) {
    if (!config_.captureCursor || !duplication_) {
        const bool wasVisible = cursorState_.visible;
        cursorState_.visible = false;
        return wasVisible;
    }

    bool changed = false;
    if (frameInfo.LastMouseUpdateTime.QuadPart != 0) {
        const bool newVis = (frameInfo.PointerPosition.Visible != FALSE);
        const int32_t newX = frameInfo.PointerPosition.Position.x;
        const int32_t newY = frameInfo.PointerPosition.Position.y;
        if (newVis != cursorState_.visible || (newVis && (newX != cursorState_.x || newY != cursorState_.y))) {
            changed = true;
        }
        cursorState_.visible = newVis;
        cursorState_.x = newX;
        cursorState_.y = newY;
    }

    if (frameInfo.PointerShapeBufferSize > 0) {
        changed = true;
        if (pointerShapeScratch_.size() < frameInfo.PointerShapeBufferSize) {
            pointerShapeScratch_.resize(frameInfo.PointerShapeBufferSize);
        }
        UINT required = 0;
        DXGI_OUTDUPL_POINTER_SHAPE_INFO shapeInfo{};
        HRESULT hr = duplication_->GetFramePointerShape(
            static_cast<UINT>(pointerShapeScratch_.size()),
            pointerShapeScratch_.data(),
            &required,
            &shapeInfo);
        if (SUCCEEDED(hr) && shapeInfo.Width > 0 && shapeInfo.Height > 0) {
            if (shapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR ||
                shapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
                const uint32_t w = shapeInfo.Width;
                const uint32_t h = shapeInfo.Height;
                std::vector<uint8_t> tight(static_cast<size_t>(w) * h * 4);
                for (uint32_t row = 0; row < h; ++row) {
                    std::memcpy(
                        tight.data() + static_cast<size_t>(row) * w * 4,
                        pointerShapeScratch_.data() + static_cast<size_t>(row) * shapeInfo.Pitch,
                        static_cast<size_t>(w) * 4);
                }
                const uint32_t shaderType =
                    (shapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) ? 1u : 3u;
                UploadCursorTexture(w, h, shaderType, tight);
            } else if (shapeInfo.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
                // Monochrome cursor: top half is 1-bit AND mask, bottom half is 1-bit XOR mask
                const uint32_t w = shapeInfo.Width;
                const uint32_t h = shapeInfo.Height / 2;
                if (h > 0) {
                    std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4, 0);
                    for (uint32_t row = 0; row < h; ++row) {
                        const uint8_t* andRow = pointerShapeScratch_.data() + static_cast<size_t>(row) * shapeInfo.Pitch;
                        const uint8_t* xorRow = pointerShapeScratch_.data() + static_cast<size_t>(row + h) * shapeInfo.Pitch;
                        for (uint32_t col = 0; col < w; ++col) {
                            const uint8_t maskBit = static_cast<uint8_t>(0x80u >> (col & 7u));
                            const bool andVal = (andRow[col >> 3] & maskBit) != 0;
                            const bool xorVal = (xorRow[col >> 3] & maskBit) != 0;
                            const size_t idx = (static_cast<size_t>(row) * w + col) * 4;
                            rgba[idx + 0] = andVal ? 255u : 0u; // R = AND mask
                            rgba[idx + 1] = xorVal ? 255u : 0u; // G = XOR mask
                            rgba[idx + 2] = 0u;
                            rgba[idx + 3] = 255u;
                        }
                    }
                    UploadCursorTexture(w, h, 2u, rgba);
                }
            }
        }
    }
    return changed;
}

bool DesktopCapture::InitDuplication(std::string& errorOut) {
    duplication_.Reset();

    Microsoft::WRL::ComPtr<IDXGIFactory1> freshFactory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&freshFactory));
    if (FAILED(hr)) {
        errorOut = "CreateDXGIFactory1(InitDuplication) failed: " + FormatHResult(hr);
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> freshAdapter;
    hr = freshFactory->EnumAdapters1(deviceBundle_.info.adapterIndex, &freshAdapter);
    if (FAILED(hr)) {
        freshAdapter = deviceBundle_.adapter;
    }

    Microsoft::WRL::ComPtr<IDXGIOutput1> output1;
    DXGI_OUTPUT_DESC outDesc{};
    if (!GpuEnumerator::GetOutputForAdapter(
            freshAdapter.Get(), config_.outputIndex, output1, outDesc, errorOut)) {
        return false;
    }

    hr = output1->DuplicateOutput(deviceBundle_.device.Get(), &duplication_);
    if (FAILED(hr)) {
        errorOut = "IDXGIOutput1::DuplicateOutput failed on output [" +
                   std::to_string(config_.outputIndex) + "] (" + WideToUtf8(outDesc.DeviceName) +
                   "): " + FormatHResult(hr);
        if (hr == E_ACCESSDENIED) {
            errorOut += " (Ensure DualAMDRec is launched from an interactive unlocked desktop session, "
                        "not a locked screen, UAC prompt, or isolated non-interactive desktop.)";
        }
        return false;
    }

    DXGI_OUTDUPL_DESC duplDesc{};
    duplication_->GetDesc(&duplDesc);
    srcWidth_ = duplDesc.ModeDesc.Width;
    srcHeight_ = duplDesc.ModeDesc.Height;
    if (srcWidth_ == 0 || srcHeight_ == 0) {
        srcWidth_ = static_cast<uint32_t>(
            std::max<LONG>(0, outDesc.DesktopCoordinates.right - outDesc.DesktopCoordinates.left));
        srcHeight_ = static_cast<uint32_t>(
            std::max<LONG>(0, outDesc.DesktopCoordinates.bottom - outDesc.DesktopCoordinates.top));
    }

    return true;
}

bool DesktopCapture::EnsureDesktopCopyTexture(const D3D11_TEXTURE2D_DESC& srcDesc, std::string& errorOut) {
    if (lastDesktopTex_ &&
        lastDesktopDesc_.Width == srcDesc.Width &&
        lastDesktopDesc_.Height == srcDesc.Height &&
        lastDesktopDesc_.Format == srcDesc.Format) {
        return true;
    }

    lastDesktopSrv_.Reset();
    lastDesktopTex_.Reset();

    D3D11_TEXTURE2D_DESC copyDesc{};
    copyDesc.Width = srcDesc.Width;
    copyDesc.Height = srcDesc.Height;
    copyDesc.MipLevels = 1;
    copyDesc.ArraySize = 1;
    copyDesc.Format = srcDesc.Format;
    copyDesc.SampleDesc.Count = 1;
    copyDesc.Usage = D3D11_USAGE_DEFAULT;
    copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    HRESULT hr = deviceBundle_.device->CreateTexture2D(&copyDesc, nullptr, &lastDesktopTex_);
    if (FAILED(hr)) {
        errorOut = "CreateTexture2D(lastDesktopTex) failed: " + FormatHResult(hr);
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = copyDesc.Format;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    hr = deviceBundle_.device->CreateShaderResourceView(lastDesktopTex_.Get(), &srvDesc, &lastDesktopSrv_);
    if (FAILED(hr)) {
        errorOut = "CreateShaderResourceView(lastDesktopTex) failed: " + FormatHResult(hr);
        return false;
    }

    lastDesktopDesc_ = copyDesc;
    return true;
}

bool DesktopCapture::InitStagingRing(std::string& errorOut) {
    D3D11_TEXTURE2D_DESC yDesc{};
    yDesc.Width = outWidth_;
    yDesc.Height = outHeight_;
    yDesc.MipLevels = 1;
    yDesc.ArraySize = 1;
    yDesc.Format = DXGI_FORMAT_R8_UNORM;
    yDesc.SampleDesc.Count = 1;
    yDesc.Usage = D3D11_USAGE_STAGING;
    yDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    D3D11_TEXTURE2D_DESC uvDesc{};
    uvDesc.Width = outWidth_ / 2;
    uvDesc.Height = outHeight_ / 2;
    uvDesc.MipLevels = 1;
    uvDesc.ArraySize = 1;
    uvDesc.Format = DXGI_FORMAT_R8G8_UNORM;
    uvDesc.SampleDesc.Count = 1;
    uvDesc.Usage = D3D11_USAGE_STAGING;
    uvDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    for (size_t i = 0; i < kStagingRingSize; ++i) {
        stagingRing_[i].occupied = false;
        HRESULT hr = deviceBundle_.device->CreateTexture2D(&yDesc, nullptr, &stagingRing_[i].yTex);
        if (FAILED(hr)) {
            errorOut = "CreateTexture2D(stagingY[" + std::to_string(i) + "]) failed: " + FormatHResult(hr);
            return false;
        }
        hr = deviceBundle_.device->CreateTexture2D(&uvDesc, nullptr, &stagingRing_[i].uvTex);
        if (FAILED(hr)) {
            errorOut = "CreateTexture2D(stagingUV[" + std::to_string(i) + "]) failed: " + FormatHResult(hr);
            return false;
        }
    }

    return true;
}

bool DesktopCapture::Start(int64_t sessionStart100ns, std::string& errorOut) {
    if (thread_.joinable()) {
        errorOut = "DesktopCapture is already running.";
        return false;
    }

    if (sessionStart100ns > 0) {
        config_.sessionStart100ns = sessionStart100ns;
    }

    stopRequested_.store(false, std::memory_order_release);
    ResetEvent(stopEvent_.Get());

    capturedFrames_.store(0, std::memory_order_relaxed);
    uniqueFrames_.store(0, std::memory_order_relaxed);
    droppedFrames_.store(0, std::memory_order_relaxed);
    accessLostRecoveries_.store(0, std::memory_order_relaxed);
    copyMapTimeNsSum_.store(0, std::memory_order_relaxed);
    copyMapSamples_.store(0, std::memory_order_relaxed);
    for (auto& slot : stagingRing_) {
        slot.occupied = false;
    }

    thread_ = std::thread(&DesktopCapture::CaptureThreadMain, this);
    return true;
}

void DesktopCapture::Stop() {
    stopRequested_.store(true, std::memory_order_release);
    if (stopEvent_) {
        SetEvent(stopEvent_.Get());
    }
    if (thread_.joinable()) {
        thread_.join();
    }
}

CaptureStatsSnapshot DesktopCapture::GetStats() const {
    CaptureStatsSnapshot s{};
    s.capturedFrames = capturedFrames_.load(std::memory_order_relaxed);
    s.uniqueFrames = uniqueFrames_.load(std::memory_order_relaxed);
    s.droppedFrames = droppedFrames_.load(std::memory_order_relaxed);
    s.accessLostRecoveries = accessLostRecoveries_.load(std::memory_order_relaxed);
    const uint64_t samples = copyMapSamples_.load(std::memory_order_relaxed);
    const uint64_t sumNs = copyMapTimeNsSum_.load(std::memory_order_relaxed);
    if (samples > 0) {
        s.avgCopyMapMs = (static_cast<double>(sumNs) / static_cast<double>(samples)) / 1'000'000.0;
    }
    return s;
}

bool DesktopCapture::DrainLatestReadySlotNonBlocking(
    size_t& ringRead,
    size_t& ringInFlight,
    HostNv12Frame*& outFrame,
    int64_t& outCaptureTime100ns) {
    outFrame = nullptr;
    outCaptureTime100ns = 0;

    StagingSlot* bestSlot = nullptr;
    D3D11_MAPPED_SUBRESOURCE bestY{};
    D3D11_MAPPED_SUBRESOURCE bestUV{};
    int64_t bestCaptureTime100ns = 0;
    int64_t copyStartRaw = 0;

    while (ringInFlight > 0) {
        // Strict 1-in/1-out FIFO once we have 1 completed frame, keeping up to 3 slots
        // in flight as a GPU pipeline shock absorber. Draining down to 1 slot destroys
        // the cushion when RX 6400 latency crosses 1 frame (>90% GPU load) and causes
        // alternating U-D-U-D frame-halving; only skip stale slots on genuine backlog (>=4).
        if (bestSlot != nullptr && ringInFlight < 4) {
            break;
        }

        StagingSlot& cand = stagingRing_[ringRead];
        if (!cand.occupied) {
            ringRead = (ringRead + 1) % kStagingRingSize;
            --ringInFlight;
            continue;
        }

        const int64_t mapStartRaw = clock_.NowRaw();

        // Non-blocking D3D11_MAP_FLAG_DO_NOT_WAIT: if RX 6400 is 100% slammed by the game,
        // DXGI_ERROR_WAS_STILL_DRAWING returns in ~5 us so CaptureThreadMain NEVER stalls.
        D3D11_MAPPED_SUBRESOURCE mappedY{};
        HRESULT hrY = deviceBundle_.context->Map(
            cand.yTex.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mappedY);
        if (hrY == DXGI_ERROR_WAS_STILL_DRAWING) {
            break;
        }
        if (FAILED(hrY)) {
            cand.occupied = false;
            ringRead = (ringRead + 1) % kStagingRingSize;
            --ringInFlight;
            break;
        }

        D3D11_MAPPED_SUBRESOURCE mappedUV{};
        HRESULT hrUV = deviceBundle_.context->Map(
            cand.uvTex.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mappedUV);
        if (hrUV == DXGI_ERROR_WAS_STILL_DRAWING) {
            deviceBundle_.context->Unmap(cand.yTex.Get(), 0);
            break;
        }
        if (FAILED(hrUV)) {
            deviceBundle_.context->Unmap(cand.yTex.Get(), 0);
            cand.occupied = false;
            ringRead = (ringRead + 1) % kStagingRingSize;
            --ringInFlight;
            break;
        }

        // If an older slot was already mapped, release it with ZERO memcpy so we snap latency
        // straight back to 1 frame after any RX 6400 spike without wasting RAM bandwidth.
        if (bestSlot != nullptr) {
            deviceBundle_.context->Unmap(bestSlot->uvTex.Get(), 0);
            deviceBundle_.context->Unmap(bestSlot->yTex.Get(), 0);
            bestSlot->occupied = false;
        }

        bestSlot = &cand;
        bestY = mappedY;
        bestUV = mappedUV;
        bestCaptureTime100ns = cand.captureTime100ns;
        copyStartRaw = mapStartRaw;

        ringRead = (ringRead + 1) % kStagingRingSize;
        --ringInFlight;
    }

    if (bestSlot == nullptr) {
        return false;
    }

    HostNv12Frame* dst = framePool_->Acquire();
    if (dst == nullptr) {
        deviceBundle_.context->Unmap(bestSlot->uvTex.Get(), 0);
        deviceBundle_.context->Unmap(bestSlot->yTex.Get(), 0);
        bestSlot->occupied = false;
        droppedFrames_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // Fast AVX2 VMOVNTDQA readback from GPU staging memory respecting D3D11 RowPitch.
    CopyPlaneFromGpuStaging(
        dst->YData(),
        outWidth_,
        static_cast<const uint8_t*>(bestY.pData),
        bestY.RowPitch,
        outWidth_,
        outHeight_);

    CopyPlaneFromGpuStaging(
        dst->UvData(),
        outWidth_,
        static_cast<const uint8_t*>(bestUV.pData),
        bestUV.RowPitch,
        outWidth_,
        outHeight_ / 2);

    deviceBundle_.context->Unmap(bestSlot->uvTex.Get(), 0);
    deviceBundle_.context->Unmap(bestSlot->yTex.Get(), 0);
    bestSlot->occupied = false;

    const int64_t t1 = clock_.NowRaw();
    const double elapsedMs = clock_.DeltaMs(copyStartRaw, t1);
    copyMapTimeNsSum_.fetch_add(static_cast<uint64_t>(std::max(0.0, elapsedMs * 1'000'000.0)),
                                std::memory_order_relaxed);
    copyMapSamples_.fetch_add(1, std::memory_order_relaxed);

    outFrame = dst;
    outCaptureTime100ns = bestCaptureTime100ns;
    return true;
}

void DesktopCapture::CaptureThreadMain() {
    ScopedMmcss mmcss(L"Games");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    const int64_t fps = static_cast<int64_t>(config_.fps);
    const int64_t frameInterval100ns = 10'000'000LL / fps;
    const int64_t sessionStart100ns =
        (config_.sessionStart100ns > 0) ? config_.sessionStart100ns : clock_.Now100ns();

    // Exact rational deadline pacing with gentle DWM LastPresentTime PLL phase-lock.
    int64_t pacerOrigin100ns = clock_.Now100ns();
    int64_t pllPhaseOffset100ns = 0;
    int64_t paceSlot = 0;

    uint64_t frameCounter = 0;
    uint32_t testPatternCounter = 0;
    bool cfrAnchored = false;
    int64_t cfrOrigin100ns = 0;
    int64_t cfrWallOrigin100ns = 0;
    int64_t cfrSlot = 0;

    // Non-blocking 6-slot FIFO staging ring + zero-copy refcounted last completed NV12 frame.
    size_t ringWrite = 0;
    size_t ringRead = 0;
    size_t ringInFlight = 0;
    HostNv12Frame* lastGoodFrame = nullptr;

    int64_t nextReinitAttempt100ns = 0;
    uint32_t startupPointerOnlyRetries = 0;

    while (!stopRequested_.load(std::memory_order_acquire)) {
        const int64_t targetDeadline100ns =
            pacerOrigin100ns + (paceSlot * 10'000'000LL) / fps + pllPhaseOffset100ns;
        const int64_t now100ns = clock_.Now100ns();
        const int64_t wait100ns = targetDeadline100ns - now100ns;

        if (wait100ns > 0) {
            if (!pacer_.Wait100ns(wait100ns, stopEvent_.Get())) {
                break;
            }
        } else if (wait100ns < -frameInterval100ns * 3) {
            // Re-anchor cleanly after UAC / Alt-Tab / system stall without frame burst.
            pacerOrigin100ns = now100ns;
            pllPhaseOffset100ns = 0;
            paceSlot = 0;
        }
        ++paceSlot;

        if (stopRequested_.load(std::memory_order_acquire)) {
            break;
        }

        bool gotNewVisual = false;
        if (config_.useTestPattern) {
            RenderTestPatternFrame(testPatternCounter++);
            gotNewVisual = true;
        } else {
            if (!duplication_) {
                const int64_t tNow = clock_.Now100ns();
                if (tNow >= nextReinitAttempt100ns) {
                    std::string reinitErr;
                    if (InitDuplication(reinitErr)) {
                        accessLostRecoveries_.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        nextReinitAttempt100ns = tNow + 2'500'000LL;
                    }
                }
            }

            if (duplication_) {
                // Retry at most once if Windows delivers a pointer-only event (LastPresentTime == 0)
                // immediately ahead of an actual game frame on the same 16.6ms tick.
                for (int acqAttempt = 0; acqAttempt < 2; ++acqAttempt) {
                    DXGI_OUTDUPL_FRAME_INFO frameInfo{};
                    Microsoft::WRL::ComPtr<IDXGIResource> desktopResource;
                    const UINT timeoutMs = hasValidFrame_ ? 1u : 100u;
                    HRESULT hr = duplication_->AcquireNextFrame(timeoutMs, &frameInfo, &desktopResource);

                    if (SUCCEEDED(hr)) {
                        if (UpdatePointerFromFrame(frameInfo)) {
                            gotNewVisual = true;
                        }

                        const bool hasImageUpdate = (frameInfo.LastPresentTime.QuadPart != 0) ||
                                                    (frameInfo.AccumulatedFrames > 0) ||
                                                    (startupPointerOnlyRetries >= 5);

                        if (!hasImageUpdate && hasValidFrame_) {
                            // Cursor-only event: skip redundant 8.3 MB full-frame copy and check
                            // once more for a real desktop/game frame waiting right behind it.
                            duplication_->ReleaseFrame();
                            continue;
                        }

                        if (hasImageUpdate) {
                            Microsoft::WRL::ComPtr<ID3D11Texture2D> desktopTex;
                            if (SUCCEEDED(desktopResource.As(&desktopTex)) && desktopTex) {
                                D3D11_TEXTURE2D_DESC desc{};
                                desktopTex->GetDesc(&desc);
                                std::string copyErr;
                                if (EnsureDesktopCopyTexture(desc, copyErr)) {
                                    deviceBundle_.context->CopyResource(lastDesktopTex_.Get(), desktopTex.Get());
                                    hasValidFrame_ = true;
                                    gotNewVisual = true;
                                }
                            }

                            // Soft PLL: gently nudge capture wakeup to ~1.5ms after DWM LastPresentTime
                            // so we stay phase-locked with the monitor's real refresh cadence.
                            if (frameInfo.LastPresentTime.QuadPart > 0) {
                                const int64_t present100ns = clock_.RawTo100ns(frameInfo.LastPresentTime.QuadPart);
                                const int64_t age100ns = clock_.Now100ns() - present100ns;
                                if (age100ns >= 0 && age100ns < frameInterval100ns) {
                                    constexpr int64_t kDesiredLead100ns = 15'000LL; // 1.5 ms after VBlank present
                                    int64_t err100ns = kDesiredLead100ns - age100ns;
                                    int64_t nudge = std::clamp<int64_t>(err100ns / 8, -2'500LL, 2'500LL);
                                    pllPhaseOffset100ns = std::clamp<int64_t>(
                                        pllPhaseOffset100ns + nudge, -frameInterval100ns / 2, frameInterval100ns / 2);
                                }
                            }
                        } else {
                            ++startupPointerOnlyRetries;
                        }
                        duplication_->ReleaseFrame();
                        break;
                    } else if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                        // Zero-GPU-work duplicate bypass: game hasn't presented a new frame yet;
                        // skip RX 6400 shader & PCIe copy and repeat lastGoodFrame from RAM.
                        break;
                    } else if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL || hr == E_ACCESSDENIED) {
                        duplication_.Reset();
                        nextReinitAttempt100ns = clock_.Now100ns() + 1'000'000LL;
                        break;
                    } else {
                        duplication_.Reset();
                        nextReinitAttempt100ns = clock_.Now100ns() + 2'500'000LL;
                        break;
                    }
                }
            }
        }

        if (!hasValidFrame_ || !lastDesktopSrv_) {
            continue;
        }

        // 1. Submit RX 6400 BGRA -> NV12 + staging CopyResource ONLY when visual content changed
        //    (or we haven't completed our very first frame yet) AND a staging slot is free.
        const bool needInitialFrame = (lastGoodFrame == nullptr && ringInFlight == 0);
        if ((gotNewVisual || needInitialFrame) && ringInFlight < kStagingRingSize) {
            const CursorOverlayState* cursorPtr =
                (!config_.useTestPattern && config_.captureCursor && cursorState_.visible)
                    ? &cursorState_
                    : nullptr;
            converter_.Dispatch(
                deviceBundle_.context.Get(),
                lastDesktopSrv_.Get(),
                lastDesktopDesc_.Width,
                lastDesktopDesc_.Height,
                cursorPtr);

            StagingSlot& writeSlot = stagingRing_[ringWrite];
            writeSlot.captureTime100ns = clock_.Now100ns();
            deviceBundle_.context->CopyResource(writeSlot.yTex.Get(), converter_.OutputYTexture());
            deviceBundle_.context->CopyResource(writeSlot.uvTex.Get(), converter_.OutputUvTexture());
            deviceBundle_.context->Flush();
            writeSlot.occupied = true;

            ringWrite = (ringWrite + 1) % kStagingRingSize;
            ++ringInFlight;
        }

        // 2. Non-blocking 1-slot FIFO readback (NEVER stalls on 100%-busy RX 6400, and keeps
        //    a 1-3 frame shock absorber so 90-99% GPU load never triggers U-D-U-D frame-halving).
        bool gotFreshFrame = false;
        if (ringInFlight > 0) {
            HostNv12Frame* newlyReady = nullptr;
            int64_t readyCaptureTime100ns = 0;
            if (DrainLatestReadySlotNonBlocking(ringRead, ringInFlight, newlyReady, readyCaptureTime100ns)) {
                if (newlyReady != nullptr) {
                    if (!cfrAnchored) {
                        cfrAnchored = true;
                        cfrOrigin100ns = std::max<int64_t>(0, readyCaptureTime100ns - sessionStart100ns);
                        cfrWallOrigin100ns = clock_.Now100ns();
                        cfrSlot = 0;
                    }
                    if (lastGoodFrame != nullptr) {
                        framePool_->Release(lastGoodFrame);
                    }
                    lastGoodFrame = newlyReady;
                    gotFreshFrame = true;
                }
            }
        }

        // 3. Emit exactly 1 frame on the locked 60 Hz (or target FPS) CFR clock using zero-copy refcount.
        if (lastGoodFrame != nullptr && cfrAnchored) {
            const int64_t elapsed100ns = std::max<int64_t>(0, clock_.Now100ns() - cfrWallOrigin100ns);
            int64_t idealOffset100ns = (cfrSlot * 10'000'000LL) / fps;
            const int64_t lag100ns = elapsed100ns - idealOffset100ns;
            if (lag100ns > frameInterval100ns * 12) {
                cfrSlot = std::max<int64_t>(cfrSlot, (elapsed100ns * fps + 5'000'000LL) / 10'000'000LL);
                idealOffset100ns = (cfrSlot * 10'000'000LL) / fps;
            } else if (lag100ns > (frameInterval100ns * 7) / 4) {
                ++cfrSlot;
                idealOffset100ns = (cfrSlot * 10'000'000LL) / fps;
            }
            const int64_t framePts100ns = cfrOrigin100ns + idealOffset100ns;
            ++cfrSlot;

            lastGoodFrame->AddRef();
            QueuedVideoFrame qf{};
            qf.frame = lastGoodFrame;
            qf.pts100ns = framePts100ns;
            qf.duration100ns = frameInterval100ns;
            qf.frameIndex = frameCounter;

            if (!frameQueue_->TryPush(qf)) {
                framePool_->Release(lastGoodFrame);
                droppedFrames_.fetch_add(1, std::memory_order_relaxed);
            } else if (gotFreshFrame) {
                uniqueFrames_.fetch_add(1, std::memory_order_relaxed);
            }

            ++frameCounter;
            capturedFrames_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // Drain any already-completed staging frame non-blockingly on clean shutdown.
    if (ringInFlight > 0 && cfrAnchored) {
        HostNv12Frame* ready = nullptr;
        int64_t readyCaptureTime100ns = 0;
        if (DrainLatestReadySlotNonBlocking(ringRead, ringInFlight, ready, readyCaptureTime100ns) &&
            ready != nullptr) {
            const int64_t framePts100ns = cfrOrigin100ns + (cfrSlot * 10'000'000LL) / fps;
            ++cfrSlot;
            QueuedVideoFrame qf{};
            qf.frame = ready;
            qf.pts100ns = framePts100ns;
            qf.duration100ns = frameInterval100ns;
            qf.frameIndex = frameCounter++;
            if (!frameQueue_->TryPush(qf)) {
                framePool_->Release(ready);
            } else {
                uniqueFrames_.fetch_add(1, std::memory_order_relaxed);
                capturedFrames_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    if (lastGoodFrame != nullptr) {
        framePool_->Release(lastGoodFrame);
        lastGoodFrame = nullptr;
    }

    // Signal EOF to the encode submit thread.
    frameQueue_->Close();
}

} // namespace dualamd
