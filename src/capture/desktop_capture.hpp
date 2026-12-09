#pragma once

#include "capture/bgra_to_nv12_shader.hpp"
#include "common/cli_options.hpp"
#include "common/frame_pool.hpp"
#include "common/hr_util.hpp"
#include "common/timer.hpp"
#include "gpu/gpu_enumerator.hpp"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace dualamd {

struct CaptureStatsSnapshot {
    uint64_t capturedFrames = 0;
    uint64_t uniqueFrames = 0;
    uint64_t droppedFrames = 0;
    uint64_t accessLostRecoveries = 0;
    double avgCopyMapMs = 0.0;
};

struct DesktopCaptureConfig {
    uint32_t outputIndex = 0;
    uint32_t outWidth = 0;   // 0 = native desktop width
    uint32_t outHeight = 0;  // 0 = native desktop height
    uint32_t fps = 60;
    int64_t sessionStart100ns = 0;
    ScaleFilter scaleFilter = ScaleFilter::Lanczos;
    bool enableDither = true;
    bool captureCursor = true;
    bool useTestPattern = false;
};

class DesktopCapture {
public:
    static constexpr size_t kStagingRingSize = 6; // 5-frame (83 ms) GPU lead prevents Map() stalls at 99% GPU load

    DesktopCapture() = default;
    ~DesktopCapture();

    DesktopCapture(const DesktopCapture&) = delete;
    DesktopCapture& operator=(const DesktopCapture&) = delete;

    bool Initialize(
        const D3D11DeviceBundle& captureDevice,
        const DesktopCaptureConfig& config,
        Nv12FramePool* framePool,
        Nv12FrameQueue* frameQueue,
        std::string& errorOut);

    bool Start(int64_t sessionStart100ns, std::string& errorOut);
    void Stop();

    uint32_t SourceWidth() const { return srcWidth_; }
    uint32_t SourceHeight() const { return srcHeight_; }
    uint32_t OutputWidth() const { return outWidth_; }
    uint32_t OutputHeight() const { return outHeight_; }

    CaptureStatsSnapshot GetStats() const;

private:
    struct StagingSlot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> yTex;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> uvTex;
        int64_t captureTime100ns = 0;
        bool occupied = false;
    };

    bool InitDuplication(std::string& errorOut);
    bool InitTestPatternGenerator(std::string& errorOut);
    void RenderTestPatternFrame(uint32_t frameIdx);
    bool UpdatePointerFromFrame(const DXGI_OUTDUPL_FRAME_INFO& frameInfo);
    bool UploadCursorTexture(uint32_t width, uint32_t height, uint32_t shapeType, const std::vector<uint8_t>& rgbaPixels);
    bool EnsureDesktopCopyTexture(const D3D11_TEXTURE2D_DESC& srcDesc, std::string& errorOut);
    bool InitStagingRing(std::string& errorOut);
    // Drains all completed FIFO staging slots non-blockingly (D3D11_MAP_FLAG_DO_NOT_WAIT),
    // skipping CPU memcpy on stale slots and copying only the newest completed frame.
    bool DrainLatestReadySlotNonBlocking(
        size_t& ringRead,
        size_t& ringInFlight,
        HostNv12Frame*& outFrame,
        int64_t& outCaptureTime100ns);
    void CaptureThreadMain();

    D3D11DeviceBundle deviceBundle_{};
    DesktopCaptureConfig config_{};
    Nv12FramePool* framePool_ = nullptr;
    Nv12FrameQueue* frameQueue_ = nullptr;

    uint32_t srcWidth_ = 0;
    uint32_t srcHeight_ = 0;
    uint32_t outWidth_ = 0;
    uint32_t outHeight_ = 0;

    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> lastDesktopTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> lastDesktopSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> testPatternUav_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> testPatternCs_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> testPatternCb_;
    D3D11_TEXTURE2D_DESC lastDesktopDesc_{};
    bool hasValidFrame_ = false;

    // Hardware cursor GPU overlay state (updated only when cursor shape changes)
    std::vector<uint8_t> pointerShapeScratch_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cursorTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cursorSrv_;
    CursorOverlayState cursorState_{};

    BgraToNv12Shader converter_;
    std::array<StagingSlot, kStagingRingSize> stagingRing_{};

    QpcClock clock_;
    HighResWaitableTimer pacer_;
    ScopedHandle stopEvent_;
    std::atomic<bool> stopRequested_{ false };
    std::thread thread_;

    std::atomic<uint64_t> capturedFrames_{ 0 };
    std::atomic<uint64_t> uniqueFrames_{ 0 };
    std::atomic<uint64_t> droppedFrames_{ 0 };
    std::atomic<uint64_t> accessLostRecoveries_{ 0 };
    std::atomic<uint64_t> copyMapTimeNsSum_{ 0 };
    std::atomic<uint64_t> copyMapSamples_{ 0 };
};

} // namespace dualamd
