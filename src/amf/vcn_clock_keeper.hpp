#pragma once

#include "amf/amf_runtime.hpp"
#include "common/hr_util.hpp"

#include <components/Component.h>
#include <components/VideoDecoderUVD.h>
#include <components/VideoEncoderHEVC.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace dualamd {

// Bare-metal AMD Vega / VCN 1.0 (Picasso / Raven Ridge) SMU10 VCLK Clock Keeper.
//
// Hardware root cause discovered on AMD Ryzen 3 3200G (Vega 8, VCN 1.0):
// Running AMF hardware encoding alone on a headless Vega iGPU leaves SMU10 PowerPlay
// pinned in idle DPM 0 (VCLK ~363-399 MHz, SOCCLK ~199-316 MHz, MEMCLK 400 MHz),
// throttling VCN 1.0 to 38% of its real speed (~19.9 fps @ 4K, ~43.9 fps @ 1440p).
//
// Submitting a single tiny self-generated 2 KB 4K HEVC IDR frame to Vega's VCN hardware
// decoder (AMFVideoDecoderHW_H265_HEVC) triggers AMD's 4K Video DPM profile, boosting:
//   - VCLK:   363-399 MHz -> 959 MHz (+2.64x)
//   - SOCCLK: 199-316 MHz -> 799 MHz (+4.0x)
//   - MEMCLK:     400 MHz -> 1600 MHz (full DDR4-3200)
// Unlocking ~51-52.5 fps at 4K (locked 0-drop 4K30) and ~101-116 fps at 1440p (locked 0-drop 1440p60).
class VcnClockKeeper {
public:
    VcnClockKeeper() = default;
    ~VcnClockKeeper() { Shutdown(); }

    VcnClockKeeper(const VcnClockKeeper&) = delete;
    VcnClockKeeper& operator=(const VcnClockKeeper&) = delete;

    bool Initialize(
        AmfRuntime& amf,
        ID3D11Device* vegaDevice,
        ID3D11DeviceContext* vegaContext,
        int keepaliveIntervalMs) {
        Shutdown();
        if (!amf.IsInitialized() || vegaDevice == nullptr || vegaContext == nullptr) {
            return false;
        }

        amf_ = &amf;
        intervalMs_ = std::clamp(keepaliveIntervalMs, 50, 1000);

        // 1. Self-generate one tiny (~2 KB) solid-gray 3840x2160 HEVC IDR frame in memory.
        //    No external file or hardcoded bitstream needed; always matches the local VCN decoder.
        amf::AMFComponentPtr tmpEnc;
        if (amf_->Factory()->CreateComponent(amf_->Context(), AMFVideoEncoder_HEVC, &tmpEnc) != AMF_OK || !tmpEnc) {
            return false;
        }

        tmpEnc->SetProperty(AMF_VIDEO_ENCODER_HEVC_USAGE,
                            static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_USAGE_TRANSCODING));
        tmpEnc->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET,
                            static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_SPEED));
        tmpEnc->SetProperty(AMF_VIDEO_ENCODER_HEVC_PROFILE,
                            static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN));
        tmpEnc->SetProperty(AMF_VIDEO_ENCODER_HEVC_TIER,
                            static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_TIER_MAIN));
        tmpEnc->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, AMFConstructSize(3840, 2160));
        tmpEnc->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMERATE, AMFConstructRate(60, 1));
        tmpEnc->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD,
                            static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_CONSTANT_QP));
        tmpEnc->SetProperty(AMF_VIDEO_ENCODER_HEVC_QP_I, static_cast<amf_int64>(42));
        tmpEnc->SetProperty(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE,
                            static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE_IDR_ALIGNED));

        if (tmpEnc->Init(amf::AMF_SURFACE_NV12, 3840, 2160) != AMF_OK) {
            tmpEnc->Terminate();
            return false;
        }

        // Create a single 4K NV12 dynamic surface filled with flat mid-gray (128).
        D3D11_TEXTURE2D_DESC td{};
        td.Width = 3840;
        td.Height = 2160;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DYNAMIC;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

        Microsoft::WRL::ComPtr<ID3D11Texture2D> grayTex;
        if (FAILED(vegaDevice->CreateTexture2D(&td, nullptr, &grayTex)) || !grayTex) {
            tmpEnc->Terminate();
            return false;
        }

        {
            amf::AMFContext::AMFDX11Locker dxLock(amf_->Context());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(vegaContext->Map(grayTex.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                std::memset(mapped.pData, 128, static_cast<size_t>(mapped.RowPitch) * 3240u);
                vegaContext->Unmap(grayTex.Get(), 0);
            }
        }

        amf::AMFSurfacePtr graySurf;
        if (amf_->Context()->CreateSurfaceFromDX11Native(grayTex.Get(), &graySurf, nullptr) != AMF_OK || !graySurf) {
            tmpEnc->Terminate();
            return false;
        }

        graySurf->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE,
                              static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR));
        graySurf->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, true);

        if (tmpEnc->SubmitInput(graySurf.GetPtr()) != AMF_OK) {
            tmpEnc->Terminate();
            return false;
        }
        tmpEnc->Drain();

        kickIdr_.clear();
        for (int tries = 0; tries < 200; ++tries) {
            amf::AMFDataPtr data;
            AMF_RESULT r = tmpEnc->QueryOutput(&data);
            if (r == AMF_OK && data) {
                amf::AMFBufferPtr buf(data);
                if (buf && buf->GetNative() != nullptr && buf->GetSize() > 0) {
                    const auto* p = static_cast<const uint8_t*>(buf->GetNative());
                    kickIdr_.assign(p, p + buf->GetSize());
                    break;
                }
            }
            if (r == AMF_EOF) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        tmpEnc->Terminate();

        if (kickIdr_.empty()) {
            return false;
        }

        // 2. Initialize lightweight 4K HEVC hardware decoder on Vega 8 (LOW_LATENCY mode).
        if (amf_->Factory()->CreateComponent(amf_->Context(), AMFVideoDecoderHW_H265_HEVC, &decoder_) != AMF_OK ||
            !decoder_) {
            kickIdr_.clear();
            return false;
        }

        decoder_->SetProperty(AMF_VIDEO_DECODER_REORDER_MODE,
                              static_cast<amf_int64>(AMF_VIDEO_DECODER_MODE_LOW_LATENCY));
        if (decoder_->Init(amf::AMF_SURFACE_NV12, 3840, 2160) != AMF_OK) {
            decoder_->Terminate();
            decoder_.Release();
            kickIdr_.clear();
            return false;
        }

        // 3. Kick SMU10 immediately so VCLK/SOCCLK/MEMCLK are already boosted before Frame 0 arrives!
        KickOnce();
        initialized_ = true;
        return true;
    }

    void Start() {
        if (!initialized_ || thread_.joinable()) {
            return;
        }
        stopRequested_.store(false, std::memory_order_release);
        thread_ = std::thread(&VcnClockKeeper::ThreadMain, this);
    }

    void Stop() {
        {
            std::lock_guard<std::mutex> lk(waitMutex_);
            stopRequested_.store(true, std::memory_order_release);
        }
        waitCv_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    void Shutdown() {
        Stop();
        if (decoder_) {
            decoder_->Terminate();
            decoder_.Release();
        }
        kickIdr_.clear();
        initialized_ = false;
        amf_ = nullptr;
    }

    bool IsActive() const { return initialized_; }
    int IntervalMs() const { return intervalMs_; }

private:
    void KickOnce() {
        if (!decoder_ || amf_ == nullptr || kickIdr_.empty()) {
            return;
        }
        amf::AMFBufferPtr buf;
        if (amf_->Context()->AllocBuffer(amf::AMF_MEMORY_HOST, kickIdr_.size(), &buf) != AMF_OK || !buf) {
            return;
        }
        std::memcpy(buf->GetNative(), kickIdr_.data(), kickIdr_.size());

        AMF_RESULT sr = decoder_->SubmitInput(buf.GetPtr());
        if (sr != AMF_OK && sr != AMF_NEED_MORE_INPUT) {
            return;
        }

        // Drain the decoded dummy surface immediately so decoder pool never fills up.
        for (int tries = 0; tries < 24 && !stopRequested_.load(std::memory_order_acquire); ++tries) {
            amf::AMFDataPtr out;
            AMF_RESULT qr = decoder_->QueryOutput(&out);
            if (qr == AMF_OK && out) {
                break;
            }
            if (qr != AMF_REPEAT) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(250));
        }
    }

    void ThreadMain() {
        while (!stopRequested_.load(std::memory_order_acquire)) {
            KickOnce();
            std::unique_lock<std::mutex> lk(waitMutex_);
            waitCv_.wait_for(lk, std::chrono::milliseconds(intervalMs_), [this]() {
                return stopRequested_.load(std::memory_order_acquire);
            });
        }
    }

    AmfRuntime* amf_ = nullptr;
    amf::AMFComponentPtr decoder_;
    std::vector<uint8_t> kickIdr_;
    int intervalMs_ = 120;
    bool initialized_ = false;

    std::atomic<bool> stopRequested_{ false };
    std::mutex waitMutex_;
    std::condition_variable waitCv_;
    std::thread thread_;
};

} // namespace dualamd
