#include "audio/wasapi_capture.hpp"
#include "audio/audio_dsp.hpp"

#include <initguid.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <ksmedia.h>
#include <propkeydef.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace dualamd {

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
