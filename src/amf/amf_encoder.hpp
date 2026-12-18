#pragma once

#include "amf/amf_runtime.hpp"
#include "amf/vcn_clock_keeper.hpp"
#include "common/cli_options.hpp"
#include "common/frame_pool.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <components/Component.h>
#include <core/Surface.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace dualamd {

struct EncodedVideoPacket {
    std::vector<uint8_t> data; // Annex-B NAL bitstream from AMF
    int64_t pts100ns = 0;
    int64_t duration100ns = 0;
    bool isKeyFrame = false;
};

struct EncoderConfig {
    VideoCodec codec = VideoCodec::HEVC;
    QualityPreset preset = QualityPreset::Balanced;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    int32_t qp = 22;
    std::optional<uint32_t> bitrateKbps;
    bool useCbr = false; // Strict CBR for live RTMP streaming (YouTube / Twitch)
    bool isVegaEncodeGpu = false;
};

struct EncoderStatsSnapshot {
    uint64_t submittedFrames = 0;
    uint64_t encodedFrames = 0;
    uint64_t encodedBytes = 0;
};

class AmfEncoder {
public:
    // 12-slot surface pool drops 4K DX11 DYNAMIC Map() wait from 13.3ms (8 slots) to 0.0-0.2ms.
    static constexpr size_t kSurfacePoolSize = 12;

    enum class UploadPath {
        DynamicDirect, // Zero-copy D3D11_USAGE_DYNAMIC NV12 -> CreateSurfaceFromDX11Native (no staging, no CopyResource)
        StagingCopy,   // Fallback: D3D11_USAGE_STAGING -> CopyResource -> AMF DX11 surface
        HostFallback   // Final fallback: AMF_MEMORY_HOST -> Convert(DX11)
    };

    using PacketCallback = std::function<void(EncodedVideoPacket&&)>;

    AmfEncoder() = default;
    ~AmfEncoder();

    AmfEncoder(const AmfEncoder&) = delete;
    AmfEncoder& operator=(const AmfEncoder&) = delete;

    bool Initialize(
        AmfRuntime& amfRuntime,
        ID3D11Device* vegaDevice,
        ID3D11DeviceContext* vegaContext,
        const EncoderConfig& config,
        Nv12FramePool* framePool,
        Nv12FrameQueue* frameQueue,
        PacketCallback onPacket,
        std::string& errorOut);

    bool Start(std::string& errorOut);
    // Waits for the submit thread to drain the queue & call Drain(), and the output thread to hit AMF_EOF.
    void WaitAndShutdown();

    const std::vector<uint8_t>& ExtraData() const { return extraData_; }
    EncoderStatsSnapshot GetStats() const;
    bool HasError() const { return encoderError_.load(std::memory_order_acquire); }
    UploadPath ActiveUploadPath() const { return uploadPath_; }
    const char* UploadPathName() const {
        switch (uploadPath_) {
            case UploadPath::DynamicDirect: return "Direct DX11 Dynamic (0-copy)";
            case UploadPath::StagingCopy:   return "DX11 Staging Copy";
            case UploadPath::HostFallback:  return "AMF Host Convert";
        }
        return "Unknown";
    }
    bool VcnClockBoostActive() const { return vcnClockKeeper_.IsActive(); }

private:
    struct VegaSurfaceSlot {
        amf::AMFSurfacePtr surface;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> dynamicTex;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> stagingTex;
        uint32_t texWidth = 0;
        uint32_t texHeight = 0;
    };

    bool AllocateSurfacePool(std::string& errorOut);
    bool UploadHostNv12ToSlot(const HostNv12Frame& src, VegaSurfaceSlot& slot, std::string& errorOut);
    void SubmitThreadMain();
    void OutputThreadMain();

    AmfRuntime* amfRuntime_ = nullptr;
    ID3D11Device* vegaDevice_ = nullptr;
    ID3D11DeviceContext* vegaContext_ = nullptr;
    EncoderConfig config_{};
    Nv12FramePool* framePool_ = nullptr;
    Nv12FrameQueue* frameQueue_ = nullptr;
    PacketCallback onPacket_;

    amf::AMFComponentPtr encoder_;
    std::vector<VegaSurfaceSlot> surfacePool_;
    std::vector<uint8_t> extraData_;
    bool queryTimeoutSupported_ = false;
    UploadPath uploadPath_ = UploadPath::DynamicDirect;
    VcnClockKeeper vcnClockKeeper_;

    std::atomic<bool> abortRequested_{ false };
    std::atomic<bool> encoderError_{ false };
    std::thread submitThread_;
    std::thread outputThread_;

    std::atomic<uint64_t> submittedFrames_{ 0 };
    std::atomic<uint64_t> encodedFrames_{ 0 };
    std::atomic<uint64_t> encodedBytes_{ 0 };
};

} // namespace dualamd
