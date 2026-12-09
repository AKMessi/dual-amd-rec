#include "audio/wasapi_capture.hpp"

#include <initguid.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <ksmedia.h>
#include <propkeydef.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace dualamd {

namespace {

enum class SrcSampleKind {
    Float32,
    Pcm16,
    Pcm24,
    Pcm32,
    Unsupported,
};

SrcSampleKind DetectSampleKind(const WAVEFORMATEX* wf) {
    if (wf == nullptr) return SrcSampleKind::Unsupported;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) {
        return SrcSampleKind::Float32;
    }
    if (wf->wFormatTag == WAVE_FORMAT_PCM) {
        if (wf->wBitsPerSample == 16) return SrcSampleKind::Pcm16;
        if (wf->wBitsPerSample == 24) return SrcSampleKind::Pcm24;
        if (wf->wBitsPerSample == 32) return SrcSampleKind::Pcm32;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        wf->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
        const auto* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        if (IsEqualGUID(wfe->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) && wf->wBitsPerSample == 32) {
            return SrcSampleKind::Float32;
        }
        if (IsEqualGUID(wfe->SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) {
            if (wf->wBitsPerSample == 16) return SrcSampleKind::Pcm16;
            if (wf->wBitsPerSample == 24) return SrcSampleKind::Pcm24;
            if (wf->wBitsPerSample == 32) return SrcSampleKind::Pcm32;
        }
    }
    return SrcSampleKind::Unsupported;
}

inline float ReadSampleFloat(const uint8_t* ptr, SrcSampleKind kind) {
    switch (kind) {
        case SrcSampleKind::Float32: {
            float v = 0.0f;
            std::memcpy(&v, ptr, sizeof(float));
            return v;
        }
        case SrcSampleKind::Pcm16: {
            int16_t v = 0;
            std::memcpy(&v, ptr, sizeof(int16_t));
            return static_cast<float>(v) / 32768.0f;
        }
        case SrcSampleKind::Pcm24: {
            int32_t v = (static_cast<int32_t>(ptr[0]) << 8) |
                        (static_cast<int32_t>(ptr[1]) << 16) |
                        (static_cast<int32_t>(ptr[2]) << 24);
            return static_cast<float>(v >> 8) / 8388608.0f;
        }
        case SrcSampleKind::Pcm32: {
            int32_t v = 0;
            std::memcpy(&v, ptr, sizeof(int32_t));
            return static_cast<float>(static_cast<double>(v) / 2147483648.0);
        }
        default:
            return 0.0f;
    }
}

inline int16_t FloatToInt16(float x) {
    x = std::clamp(x, -1.0f, 1.0f);
    const int32_t scaled = static_cast<int32_t>(std::lrintf(x * 32767.0f));
    return static_cast<int16_t>(std::clamp(scaled, -32768, 32767));
}

void DownmixToStereoFloat(
    const uint8_t* src,
    uint32_t numFrames,
    uint16_t channels,
    uint16_t bytesPerSample,
    SrcSampleKind kind,
    std::vector<float>& outStereo) {
    outStereo.resize(static_cast<size_t>(numFrames) * 2);
    const size_t frameStride = static_cast<size_t>(channels) * bytesPerSample;

    for (uint32_t i = 0; i < numFrames; ++i) {
        const uint8_t* f = src + static_cast<size_t>(i) * frameStride;
        float left = 0.0f;
        float right = 0.0f;
        if (channels == 1) {
            left = right = ReadSampleFloat(f, kind);
        } else if (channels == 2) {
            left = ReadSampleFloat(f, kind);
            right = ReadSampleFloat(f + bytesPerSample, kind);
        } else if (channels >= 6) {
            const float fl = ReadSampleFloat(f + 0 * bytesPerSample, kind);
            const float fr = ReadSampleFloat(f + 1 * bytesPerSample, kind);
            const float fc = ReadSampleFloat(f + 2 * bytesPerSample, kind);
            const float sl = ReadSampleFloat(f + 4 * bytesPerSample, kind);
            const float sr = ReadSampleFloat(f + 5 * bytesPerSample, kind);
            left = fl + 0.7071f * fc + 0.7071f * sl;
            right = fr + 0.7071f * fc + 0.7071f * sr;
            if (channels >= 8) {
                left += 0.5f * ReadSampleFloat(f + 6 * bytesPerSample, kind);
                right += 0.5f * ReadSampleFloat(f + 7 * bytesPerSample, kind);
            }
        } else {
            left = ReadSampleFloat(f, kind);
            right = ReadSampleFloat(f + bytesPerSample, kind);
        }
        outStereo[static_cast<size_t>(i) * 2 + 0] = left;
        outStereo[static_cast<size_t>(i) * 2 + 1] = right;
    }
}

inline float Hermite4(float y0, float y1, float y2, float y3, float t) {
    const float c0 = y1;
    const float c1 = 0.5f * (y2 - y0);
    const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

// High-quality 4-point cubic Hermite stereo resampler (zero-overhead passthrough when srcRate == dstRate).
class CubicStereoResampler {
public:
    void Configure(uint32_t srcRate, uint32_t dstRate) {
        srcRate_ = srcRate;
        dstRate_ = dstRate;
        step_ = static_cast<double>(srcRate) / static_cast<double>(dstRate);
        phase_ = 0.0;
        hasHistory_ = false;
        history_.fill(0.0f);
    }

    void Process(const std::vector<float>& inStereo, std::vector<int16_t>& outPcm16) {
        const size_t inFrames = inStereo.size() / 2;
        if (inFrames == 0) return;

        if (srcRate_ == dstRate_) {
            const size_t base = outPcm16.size();
            outPcm16.resize(base + inStereo.size());
            for (size_t i = 0; i < inStereo.size(); ++i) {
                outPcm16[base + i] = FloatToInt16(inStereo[i]);
            }
            return;
        }

        // Prepend 3 history stereo frames for smooth 4-tap cubic continuity across packet edges.
        buf_.clear();
        buf_.reserve((inFrames + 4) * 2);
        if (hasHistory_) {
            buf_.insert(buf_.end(), history_.begin(), history_.end());
        } else {
            for (int k = 0; k < 3; ++k) {
                buf_.push_back(inStereo[0]);
                buf_.push_back(inStereo[1]);
            }
        }
        buf_.insert(buf_.end(), inStereo.begin(), inStereo.end());
        // Pad 1 tail frame for idx+2 safety
        buf_.push_back(inStereo[(inFrames - 1) * 2 + 0]);
        buf_.push_back(inStereo[(inFrames - 1) * 2 + 1]);

        const double maxPos = static_cast<double>(inFrames);
        while (phase_ < maxPos) {
            const size_t baseIdx = static_cast<size_t>(phase_) + 2; // centered at history[2] -> in[0]
            const float t = static_cast<float>(phase_ - std::floor(phase_));

            const float l = Hermite4(
                buf_[(baseIdx - 1) * 2 + 0],
                buf_[(baseIdx + 0) * 2 + 0],
                buf_[(baseIdx + 1) * 2 + 0],
                buf_[(baseIdx + 2) * 2 + 0],
                t);
            const float r = Hermite4(
                buf_[(baseIdx - 1) * 2 + 1],
                buf_[(baseIdx + 0) * 2 + 1],
                buf_[(baseIdx + 1) * 2 + 1],
                buf_[(baseIdx + 2) * 2 + 1],
                t);

            outPcm16.push_back(FloatToInt16(l));
            outPcm16.push_back(FloatToInt16(r));
            phase_ += step_;
        }

        phase_ = std::max(0.0, phase_ - maxPos);
        const size_t histSrcStart = buf_.size() - 8; // last 3 real input frames before the 1 padded tail
        for (size_t k = 0; k < 6; ++k) {
            history_[k] = buf_[histSrcStart + k];
        }
        hasHistory_ = true;
    }

private:
    uint32_t srcRate_ = 48000;
    uint32_t dstRate_ = 48000;
    double step_ = 1.0;
    double phase_ = 0.0;
    std::array<float, 6> history_{};
    bool hasHistory_ = false;
    std::vector<float> buf_;
};

struct CoTaskMemDeleter {
    void operator()(void* p) const {
        if (p != nullptr) CoTaskMemFree(p);
    }
};

} // namespace

WasapiLoopbackCapture::~WasapiLoopbackCapture() {
    Stop();
}

bool WasapiLoopbackCapture::Start(
    int64_t sessionStart100ns,
    AudioCallback callback,
    std::string& errorOut) {
    Stop();

    if (!callback) {
        errorOut = "WasapiLoopbackCapture::Start received empty callback.";
        return false;
    }

    sessionStart100ns_ = sessionStart100ns;
    callback_ = std::move(callback);
    stopRequested_.store(false, std::memory_order_release);
    initOk_.store(false, std::memory_order_release);
    initError_.clear();
    capturedFrames_.store(0, std::memory_order_relaxed);

    HANDLE stopEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE readyEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stopEv == nullptr || readyEv == nullptr) {
        if (stopEv != nullptr) CloseHandle(stopEv);
        if (readyEv != nullptr) CloseHandle(readyEv);
        errorOut = "Failed to create WASAPI synchronization events.";
        return false;
    }
    stopEvent_.Reset(stopEv);
    readyEvent_.Reset(readyEv);

    thread_ = std::thread(&WasapiLoopbackCapture::CaptureThreadMain, this);
    WaitForSingleObject(readyEvent_.Get(), 5000);

    if (!initOk_.load(std::memory_order_acquire)) {
        errorOut = initError_.empty() ? "WASAPI loopback initialization timed out." : initError_;
        Stop();
        return false;
    }

    return true;
}

void WasapiLoopbackCapture::Stop() {
    stopRequested_.store(true, std::memory_order_release);
    if (stopEvent_) {
        SetEvent(stopEvent_.Get());
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    running_.store(false, std::memory_order_release);
}

void WasapiLoopbackCapture::CaptureThreadMain() {
    ScopedComInit comInit(COINIT_MULTITHREADED);
    ScopedMmcss mmcss(L"Pro Audio");

    auto failInit = [&](const std::string& msg) {
        initError_ = msg;
        initOk_.store(false, std::memory_order_release);
        SetEvent(readyEvent_.Get());
    };

    if (!comInit.Ok()) {
        failInit("CoInitializeEx on WASAPI thread failed: " + FormatHResult(comInit.Result()));
        return;
    }

    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr)) {
        failInit("CoCreateInstance(MMDeviceEnumerator) failed: " + FormatHResult(hr));
        return;
    }

    struct LoopbackEndpoint {
        Microsoft::WRL::ComPtr<IAudioClient> captureClientAudio;
        Microsoft::WRL::ComPtr<IAudioCaptureClient> captureClient;
        Microsoft::WRL::ComPtr<IAudioClient> silenceClient;
        Microsoft::WRL::ComPtr<IAudioRenderClient> silenceRender;
        bool silenceStarted = false;
        ScopedHandle audioEvent;
        bool useEventCallback = false;
        std::unique_ptr<WAVEFORMATEX, CoTaskMemDeleter> mixFmt;
        SrcSampleKind sampleKind = SrcSampleKind::Unsupported;
        std::string friendlyName;

        void Shutdown() {
            if (captureClientAudio) {
                captureClientAudio->Stop();
            }
            if (silenceStarted && silenceClient) {
                silenceClient->Stop();
            }
            silenceStarted = false;
            captureClient.Reset();
            captureClientAudio.Reset();
            silenceRender.Reset();
            silenceClient.Reset();
            audioEvent.Reset();
            useEventCallback = false;
            mixFmt.reset();
        }
    };

    auto openDefaultEndpoint = [&](LoopbackEndpoint& ep, std::string& openErr) -> bool {
        ep.Shutdown();

        Microsoft::WRL::ComPtr<IMMDevice> device;
        HRESULT ehr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (FAILED(ehr)) {
            openErr = "IMMDeviceEnumerator::GetDefaultAudioEndpoint(eRender) failed: " + FormatHResult(ehr);
            return false;
        }

        ep.friendlyName.clear();
        {
            Microsoft::WRL::ComPtr<IPropertyStore> props;
            if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &props)) && props) {
                PROPVARIANT varName;
                PropVariantInit(&varName);
                if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &varName)) &&
                    varName.vt == VT_LPWSTR && varName.pwszVal != nullptr) {
                    ep.friendlyName = WideToUtf8(varName.pwszVal);
                }
                PropVariantClear(&varName);
            }
        }

        ehr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(ep.captureClientAudio.GetAddressOf()));
        if (FAILED(ehr)) {
            openErr = "IMMDevice::Activate(IAudioClient) failed: " + FormatHResult(ehr);
            return false;
        }

        WAVEFORMATEX* rawMixFmt = nullptr;
        ehr = ep.captureClientAudio->GetMixFormat(&rawMixFmt);
        if (FAILED(ehr) || rawMixFmt == nullptr) {
            openErr = "IAudioClient::GetMixFormat failed: " + FormatHResult(ehr);
            return false;
        }
        ep.mixFmt.reset(rawMixFmt);

        ep.sampleKind = DetectSampleKind(ep.mixFmt.get());
        if (ep.sampleKind == SrcSampleKind::Unsupported) {
            openErr = "Unsupported WASAPI mix format (tag=" + std::to_string(ep.mixFmt->wFormatTag) +
                      ", bits=" + std::to_string(ep.mixFmt->wBitsPerSample) + ").";
            return false;
        }

        // Silent render client keepalive: keeps WASAPI loopback pumping continuous timestamps
        // even when no desktop app is currently outputting audio.
        if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                       reinterpret_cast<void**>(ep.silenceClient.GetAddressOf()))) &&
            ep.silenceClient) {
            if (SUCCEEDED(ep.silenceClient->Initialize(
                    AUDCLNT_SHAREMODE_SHARED, 0, 1'000'000LL, 0, ep.mixFmt.get(), nullptr))) {
                UINT32 bufFrames = 0;
                if (SUCCEEDED(ep.silenceClient->GetBufferSize(&bufFrames)) &&
                    SUCCEEDED(ep.silenceClient->GetService(IID_PPV_ARGS(&ep.silenceRender))) &&
                    ep.silenceRender) {
                    BYTE* pSilent = nullptr;
                    if (SUCCEEDED(ep.silenceRender->GetBuffer(bufFrames, &pSilent))) {
                        ep.silenceRender->ReleaseBuffer(bufFrames, AUDCLNT_BUFFERFLAGS_SILENT);
                        if (SUCCEEDED(ep.silenceClient->Start())) {
                            ep.silenceStarted = true;
                        }
                    }
                }
            }
        }

        constexpr REFERENCE_TIME kBufferDuration = 1'000'000LL; // 100 ms
        HANDLE aEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (aEv != nullptr) {
            ehr = ep.captureClientAudio->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                kBufferDuration,
                0,
                ep.mixFmt.get(),
                nullptr);
            if (SUCCEEDED(ehr) && SUCCEEDED(ep.captureClientAudio->SetEventHandle(aEv))) {
                ep.audioEvent.Reset(aEv);
                ep.useEventCallback = true;
            } else {
                CloseHandle(aEv);
                ep.captureClientAudio.Reset();
                ehr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                       reinterpret_cast<void**>(ep.captureClientAudio.GetAddressOf()));
                if (SUCCEEDED(ehr)) {
                    ehr = ep.captureClientAudio->Initialize(
                        AUDCLNT_SHAREMODE_SHARED,
                        AUDCLNT_STREAMFLAGS_LOOPBACK,
                        kBufferDuration,
                        0,
                        ep.mixFmt.get(),
                        nullptr);
                }
            }
        }

        if (FAILED(ehr)) {
            ep.Shutdown();
            openErr = "IAudioClient::Initialize(LOOPBACK) failed: " + FormatHResult(ehr);
            return false;
        }

        ehr = ep.captureClientAudio->GetService(IID_PPV_ARGS(&ep.captureClient));
        if (FAILED(ehr)) {
            ep.Shutdown();
            openErr = "IAudioClient::GetService(IAudioCaptureClient) failed: " + FormatHResult(ehr);
            return false;
        }

        ehr = ep.captureClientAudio->Start();
        if (FAILED(ehr)) {
            ep.Shutdown();
            openErr = "IAudioClient::Start failed: " + FormatHResult(ehr);
            return false;
        }

        {
            std::lock_guard<std::mutex> lk(deviceNameMutex_);
            deviceName_ = ep.friendlyName;
        }
        return true;
    };

    LoopbackEndpoint ep{};
    std::string initEpErr;
    if (!openDefaultEndpoint(ep, initEpErr)) {
        failInit(initEpErr);
        return;
    }

    running_.store(true, std::memory_order_release);
    initOk_.store(true, std::memory_order_release);
    SetEvent(readyEvent_.Get());

    CubicStereoResampler resampler;
    resampler.Configure(ep.mixFmt->nSamplesPerSec, kTargetSampleRate);

    uint16_t bytesPerSample = ep.mixFmt->wBitsPerSample / 8;
    uint16_t srcChannels = ep.mixFmt->nChannels;
    constexpr size_t kChunkFrames = 960; // 20.000 ms at 48 kHz
    constexpr size_t kChunkSamples = kChunkFrames * kTargetChannels;
    constexpr int64_t kChunkDuration100ns = 200'000LL;

    std::vector<float> stereoScratch;
    std::vector<int16_t> pcmAccum;
    pcmAccum.reserve(kChunkSamples * 4);

    // Sample-accurate continuous audio clock with gentle QPC drift guard (25 ms threshold)
    // to prevent audio micro-gaps or clicks in NLEs while staying locked to video QPC epoch.
    bool clockAnchored = false;
    int64_t nextAudioPts100ns = 0;

    while (!stopRequested_.load(std::memory_order_acquire)) {
        if (ep.useEventCallback) {
            HANDLE handles[2] = { stopEvent_.Get(), ep.audioEvent.Get() };
            DWORD waitRes = WaitForMultipleObjects(2, handles, FALSE, 25);
            if (waitRes == WAIT_OBJECT_0) {
                break;
            }
        } else {
            if (WaitForSingleObject(stopEvent_.Get(), 10) == WAIT_OBJECT_0) {
                break;
            }
        }

        bool deviceLost = false;
        for (;;) {
            UINT32 packetFrames = 0;
            hr = ep.captureClient->GetNextPacketSize(&packetFrames);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED ||
                hr == AUDCLNT_E_SERVICE_NOT_RUNNING ||
                hr == AUDCLNT_E_ENDPOINT_CREATE_FAILED) {
                deviceLost = true;
                break;
            }
            if (FAILED(hr) || packetFrames == 0) {
                break;
            }

            BYTE* dataPtr = nullptr;
            UINT32 numFrames = 0;
            DWORD flags = 0;
            UINT64 devicePos = 0;
            UINT64 qpcPos100ns = 0;

            hr = ep.captureClient->GetBuffer(&dataPtr, &numFrames, &flags, &devicePos, &qpcPos100ns);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                deviceLost = true;
                break;
            }
            if (FAILED(hr)) {
                break;
            }

            const int64_t now100ns = clock_.Now100ns();
            const int64_t pktDuration100ns =
                (static_cast<int64_t>(numFrames) * 10'000'000LL) / static_cast<int64_t>(ep.mixFmt->nSamplesPerSec);

            int64_t pktAbs100ns = now100ns - pktDuration100ns;
            if (qpcPos100ns > 0) {
                const int64_t qpcSigned = static_cast<int64_t>(qpcPos100ns);
                if (std::llabs(now100ns - qpcSigned) < 20'000'000LL) {
                    pktAbs100ns = qpcSigned;
                }
            }

            const int64_t relPts100ns = pktAbs100ns - sessionStart100ns_;
            if (relPts100ns + pktDuration100ns >= 0) {
                const int64_t clampedRel = std::max<int64_t>(0, relPts100ns);
                if (!clockAnchored) {
                    nextAudioPts100ns = clampedRel;
                    clockAnchored = true;
                } else {
                    const int64_t buffered100ns =
                        (static_cast<int64_t>(pcmAccum.size() / kTargetChannels) * 10'000'000LL) / kTargetSampleRate;
                    const int64_t expectedPktStart = nextAudioPts100ns + buffered100ns;
                    const int64_t drift = clampedRel - expectedPktStart;
                    if (std::llabs(drift) > 250'000LL) {
                        // Only re-sync on genuine audio discontinuities (>25 ms)
                        nextAudioPts100ns = std::max<int64_t>(nextAudioPts100ns, clampedRel - buffered100ns);
                    }
                }

                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || dataPtr == nullptr) {
                    stereoScratch.assign(static_cast<size_t>(numFrames) * 2, 0.0f);
                } else {
                    DownmixToStereoFloat(dataPtr, numFrames, srcChannels, bytesPerSample, ep.sampleKind, stereoScratch);
                }

                const size_t beforeSamples = pcmAccum.size();
                resampler.Process(stereoScratch, pcmAccum);
                capturedFrames_.fetch_add((pcmAccum.size() - beforeSamples) / kTargetChannels,
                                          std::memory_order_relaxed);
            }

            ep.captureClient->ReleaseBuffer(numFrames);

            while (pcmAccum.size() >= kChunkSamples) {
                callback_(
                    reinterpret_cast<const uint8_t*>(pcmAccum.data()),
                    kChunkSamples * sizeof(int16_t),
                    nextAudioPts100ns);

                pcmAccum.erase(pcmAccum.begin(), pcmAccum.begin() + static_cast<ptrdiff_t>(kChunkSamples));
                nextAudioPts100ns += kChunkDuration100ns;
            }
        }

        // Automatic wireless headset / default audio device disconnect recovery.
        if (deviceLost && !stopRequested_.load(std::memory_order_acquire)) {
            LogWarn("WASAPI audio device disconnected/changed; reconnecting to default audio output...");
            ep.Shutdown();
            while (!stopRequested_.load(std::memory_order_acquire)) {
                if (WaitForSingleObject(stopEvent_.Get(), 250) == WAIT_OBJECT_0) {
                    break;
                }
                std::string reconnErr;
                if (openDefaultEndpoint(ep, reconnErr)) {
                    resampler.Configure(ep.mixFmt->nSamplesPerSec, kTargetSampleRate);
                    bytesPerSample = ep.mixFmt->wBitsPerSample / 8;
                    srcChannels = ep.mixFmt->nChannels;
                    LogInfo("WASAPI audio reconnected -> [" + ep.friendlyName + "]");
                    break;
                }
            }
        }
    }

    if (!pcmAccum.empty() && callback_) {
        callback_(
            reinterpret_cast<const uint8_t*>(pcmAccum.data()),
            pcmAccum.size() * sizeof(int16_t),
            nextAudioPts100ns);
    }

    ep.Shutdown();
    running_.store(false, std::memory_order_release);
}

} // namespace dualamd
