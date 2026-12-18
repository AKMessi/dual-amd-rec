#include "audio/wasapi_capture.hpp"
#include "audio/audio_dsp.hpp"
#include "audio/wasapi_device_watcher.hpp"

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
#include <memory>

namespace dualamd {

namespace {

std::wstring QueryRenderDeviceId(IMMDevice* device) {
    if (device == nullptr) return {};
    LPWSTR rawId = nullptr;
    if (FAILED(device->GetId(&rawId)) || rawId == nullptr) {
        return {};
    }
    std::wstring id(rawId);
    CoTaskMemFree(rawId);
    return id;
}

std::string QueryRenderDeviceName(IMMDevice* device) {
    if (device == nullptr) return {};
    Microsoft::WRL::ComPtr<IPropertyStore> props;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &props)) || !props) {
        return {};
    }
    PROPVARIANT varName;
    PropVariantInit(&varName);
    std::string name;
    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &varName)) &&
        varName.vt == VT_LPWSTR && varName.pwszVal != nullptr) {
        name = WideToUtf8(varName.pwszVal);
    }
    PropVariantClear(&varName);
    return name;
}

} // namespace

bool WasapiLoopbackCapture::EnumerateDevices(std::vector<AudioOutputDeviceInfo>& outDevices, std::string& errorOut) {
    outDevices.clear();

    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr)) {
        errorOut = "CoCreateInstance(MMDeviceEnumerator) failed: " + FormatHResult(hr);
        return false;
    }

    std::wstring defaultConsoleId;
    {
        Microsoft::WRL::ComPtr<IMMDevice> defDev;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &defDev)) && defDev) {
            defaultConsoleId = QueryRenderDeviceId(defDev.Get());
        }
    }

    Microsoft::WRL::ComPtr<IMMDeviceCollection> collection;
    hr = enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection);
    if (FAILED(hr) || !collection) {
        errorOut = "IMMDeviceEnumerator::EnumAudioEndpoints(eRender) failed: " + FormatHResult(hr);
        return false;
    }

    UINT count = 0;
    hr = collection->GetCount(&count);
    if (FAILED(hr)) {
        errorOut = "IMMDeviceCollection::GetCount failed: " + FormatHResult(hr);
        return false;
    }

    outDevices.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        Microsoft::WRL::ComPtr<IMMDevice> dev;
        if (FAILED(collection->Item(i, &dev)) || !dev) {
            continue;
        }

        AudioOutputDeviceInfo info{};
        info.index = static_cast<uint32_t>(outDevices.size());
        info.id = QueryRenderDeviceId(dev.Get());
        info.name = QueryRenderDeviceName(dev.Get());
        if (info.name.empty()) {
            info.name = "Audio Output " + std::to_string(info.index);
        }
        info.isDefault = (!defaultConsoleId.empty() && info.id == defaultConsoleId);

        Microsoft::WRL::ComPtr<IAudioClient> client;
        if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(client.GetAddressOf()))) &&
            client) {
            WAVEFORMATEX* rawFmt = nullptr;
            if (SUCCEEDED(client->GetMixFormat(&rawFmt)) && rawFmt != nullptr) {
                info.sampleRate = rawFmt->nSamplesPerSec;
                info.channels = rawFmt->nChannels;
                CoTaskMemFree(rawFmt);
            }
        }

        outDevices.push_back(std::move(info));
    }

    return true;
}

void WasapiLoopbackCapture::PrintDeviceList(
    const std::vector<AudioOutputDeviceInfo>& devices,
    const std::optional<uint32_t>& selectedIndex,
    std::ostream& os) {
    os << "Active Windows Playback Devices (Desktop / Game / Discord Loopback):\n"
       << "------------------------------------------------------------------------\n";
    if (devices.empty()) {
        os << "  (No active playback devices found)\n"
           << "------------------------------------------------------------------------\n";
        return;
    }
    for (const auto& d : devices) {
        os << "  [" << d.index << "] " << d.name;
        if (d.sampleRate > 0) {
            os << " (" << d.sampleRate << " Hz, " << d.channels << " ch)";
        }
        if (d.isDefault) {
            os << "  *DEFAULT*";
        }
        if (selectedIndex.has_value() && *selectedIndex == d.index) {
            os << "  <-- SELECTED";
        }
        os << "\n";
    }
    os << "------------------------------------------------------------------------\n";
}

WasapiLoopbackCapture::~WasapiLoopbackCapture() {
    Stop();
}

bool WasapiLoopbackCapture::Start(
    const std::optional<uint32_t>& deviceIndex,
    FloatAudioCallback callback,
    std::string& errorOut) {
    Stop();

    if (!callback) {
        errorOut = "WasapiLoopbackCapture::Start received empty callback.";
        return false;
    }

    requestedIndex_ = deviceIndex;
    preferredDeviceId_.clear();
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

    ScopedHandle deviceChangeEvent(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    auto watchState = std::make_shared<WasapiDefaultDeviceWatcher::State>();
    watchState->followDefault = !requestedIndex_.has_value();
    watchState->wakeEvent = deviceChangeEvent.Get();

    Microsoft::WRL::ComPtr<IMMNotificationClient> watcher;
    watcher.Attach(new WasapiDefaultDeviceWatcher(eRender, watchState));
    const bool watcherRegistered = SUCCEEDED(enumerator->RegisterEndpointNotificationCallback(watcher.Get()));

    struct WatcherCleanup {
        IMMDeviceEnumerator* en = nullptr;
        IMMNotificationClient* cl = nullptr;
        bool registered = false;
        std::shared_ptr<WasapiDefaultDeviceWatcher::State> st;
        ~WatcherCleanup() {
            if (st) {
                std::lock_guard<std::mutex> lk(st->wakeMutex);
                st->wakeEvent = nullptr;
            }
            if (registered && en != nullptr && cl != nullptr) {
                en->UnregisterEndpointNotificationCallback(cl);
            }
        }
    } watcherGuard{ enumerator.Get(), watcher.Get(), watcherRegistered, watchState };

    struct LoopbackEndpoint {
        Microsoft::WRL::ComPtr<IAudioClient> captureClientAudio;
        Microsoft::WRL::ComPtr<IAudioCaptureClient> captureClient;
        Microsoft::WRL::ComPtr<IAudioClient> silenceClient;
        Microsoft::WRL::ComPtr<IAudioRenderClient> silenceRender;
        UINT32 silenceBufferFrames = 0;
        bool silenceStarted = false;
        ScopedHandle audioEvent;
        bool useEventCallback = false;
        std::unique_ptr<WAVEFORMATEX, CoTaskMemDeleter> mixFmt;
        SrcSampleKind sampleKind = SrcSampleKind::Unsupported;
        std::wstring deviceId;
        std::string friendlyName;

        void PumpSilenceKeepalive() {
            if (!silenceStarted || !silenceClient || !silenceRender || silenceBufferFrames == 0) {
                return;
            }
            UINT32 padding = 0;
            if (FAILED(silenceClient->GetCurrentPadding(&padding))) {
                return;
            }
            if (padding < silenceBufferFrames / 2) {
                const UINT32 toWrite = silenceBufferFrames - padding;
                BYTE* pSilent = nullptr;
                if (SUCCEEDED(silenceRender->GetBuffer(toWrite, &pSilent))) {
                    silenceRender->ReleaseBuffer(toWrite, AUDCLNT_BUFFERFLAGS_SILENT);
                }
            }
        }

        void Shutdown() {
            if (captureClientAudio) {
                captureClientAudio->Stop();
            }
            if (silenceStarted && silenceClient) {
                silenceClient->Stop();
            }
            silenceStarted = false;
            silenceBufferFrames = 0;
            captureClient.Reset();
            captureClientAudio.Reset();
            silenceRender.Reset();
            silenceClient.Reset();
            audioEvent.Reset();
            useEventCallback = false;
            mixFmt.reset();
            deviceId.clear();
        }
    };

    auto openEndpoint = [&](LoopbackEndpoint& ep, bool allowDefaultFallback, std::string& openErr) -> bool {
        ep.Shutdown();

        Microsoft::WRL::ComPtr<IMMDevice> device;
        HRESULT ehr = E_FAIL;

        if (!preferredDeviceId_.empty()) {
            ehr = enumerator->GetDevice(preferredDeviceId_.c_str(), &device);
            if (FAILED(ehr) && !allowDefaultFallback) {
                openErr = "Requested playback device is currently unavailable.";
                return false;
            }
        } else if (requestedIndex_.has_value()) {
            Microsoft::WRL::ComPtr<IMMDeviceCollection> collection;
            ehr = enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection);
            if (FAILED(ehr) || !collection) {
                openErr = "EnumAudioEndpoints(eRender) failed: " + FormatHResult(ehr);
                return false;
            }
            UINT count = 0;
            collection->GetCount(&count);
            if (*requestedIndex_ >= count) {
                openErr = "Requested --audio-device " + std::to_string(*requestedIndex_) +
                          " out of range (" + std::to_string(count) +
                          " active playback device(s) found). Run --list-audio to see valid indices.";
                return false;
            }
            ehr = collection->Item(*requestedIndex_, &device);
            if (SUCCEEDED(ehr) && device) {
                preferredDeviceId_ = QueryRenderDeviceId(device.Get());
            }
        }

        if (!device) {
            ehr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
            if (FAILED(ehr) || !device) {
                openErr = "IMMDeviceEnumerator::GetDefaultAudioEndpoint(eRender) failed: " + FormatHResult(ehr);
                return false;
            }
        }

        ep.deviceId = QueryRenderDeviceId(device.Get());
        ep.friendlyName = QueryRenderDeviceName(device.Get());
        if (ep.friendlyName.empty()) {
            ep.friendlyName = "Default Playback Device";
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

        // Silent render client keepalive (actively refilled on each wait cycle):
        // guarantees WASAPI loopback keeps pumping packets even on quiet menus or WDM virtual drivers.
        if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                       reinterpret_cast<void**>(ep.silenceClient.GetAddressOf()))) &&
            ep.silenceClient) {
            if (SUCCEEDED(ep.silenceClient->Initialize(
                    AUDCLNT_SHAREMODE_SHARED, 0, 1'000'000LL, 0, ep.mixFmt.get(), nullptr))) {
                UINT32 bufFrames = 0;
                if (SUCCEEDED(ep.silenceClient->GetBufferSize(&bufFrames)) && bufFrames > 0 &&
                    SUCCEEDED(ep.silenceClient->GetService(IID_PPV_ARGS(&ep.silenceRender))) &&
                    ep.silenceRender) {
                    BYTE* pSilent = nullptr;
                    if (SUCCEEDED(ep.silenceRender->GetBuffer(bufFrames, &pSilent))) {
                        ep.silenceRender->ReleaseBuffer(bufFrames, AUDCLNT_BUFFERFLAGS_SILENT);
                        if (SUCCEEDED(ep.silenceClient->Start())) {
                            ep.silenceBufferFrames = bufFrames;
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
            std::lock_guard<std::mutex> lk(watchState->wakeMutex);
            watchState->watchedDeviceId = ep.deviceId;
            watchState->defaultChanged.store(false, std::memory_order_release);
            watchState->pinnedDeviceLost.store(false, std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> lk(deviceNameMutex_);
            deviceName_ = ep.friendlyName;
        }
        return true;
    };

    LoopbackEndpoint ep{};
    std::string initEpErr;
    if (!openEndpoint(ep, false, initEpErr)) {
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

    std::vector<float> stereoScratch;
    std::vector<float> resampledStereo;
    resampledStereo.reserve(4096);

    while (!stopRequested_.load(std::memory_order_acquire)) {
        if (ep.useEventCallback) {
            HANDLE handles[3] = { stopEvent_.Get(), deviceChangeEvent.Get(), ep.audioEvent.Get() };
            DWORD waitRes = WaitForMultipleObjects(3, handles, FALSE, 20);
            if (waitRes == WAIT_OBJECT_0) {
                break;
            }
        } else {
            HANDLE handles[2] = { stopEvent_.Get(), deviceChangeEvent.Get() };
            DWORD waitRes = WaitForMultipleObjects(2, handles, FALSE, 10);
            if (waitRes == WAIT_OBJECT_0) {
                break;
            }
        }

        // Top up silent render client so WASAPI loopback never stalls during silence.
        ep.PumpSilenceKeepalive();

        bool deviceLost = watchState->pinnedDeviceLost.exchange(false, std::memory_order_acq_rel);
        bool defaultSwitched = watchState->defaultChanged.exchange(false, std::memory_order_acq_rel);

        if (!deviceLost && !defaultSwitched) {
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

                if ((flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0) {
                    resampler.Configure(ep.mixFmt->nSamplesPerSec, kTargetSampleRate);
                }

                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || dataPtr == nullptr) {
                    stereoScratch.assign(static_cast<size_t>(numFrames) * 2, 0.0f);
                } else {
                    DownmixToStereoFloat(dataPtr, numFrames, srcChannels, bytesPerSample, ep.sampleKind, stereoScratch);
                }

                ep.captureClient->ReleaseBuffer(numFrames);

                resampledStereo.clear();
                resampler.ProcessToFloat(stereoScratch, resampledStereo);
                const size_t outFrames = resampledStereo.size() / 2;
                if (outFrames > 0) {
                    capturedFrames_.fetch_add(outFrames, std::memory_order_relaxed);
                    callback_(resampledStereo.data(), outFrames);
                }
            }
        }

        // Seamless Windows default playback device switch OR wireless headset disconnect recovery.
        if ((deviceLost || defaultSwitched) && !stopRequested_.load(std::memory_order_acquire)) {
            if (defaultSwitched && !deviceLost) {
                std::cout << "\n";
                LogInfo("Windows default playback device changed; switching desktop audio capture...");
            } else {
                std::cout << "\n";
                LogWarn("WASAPI desktop audio device disconnected/changed; reconnecting...");
            }
            ep.Shutdown();
            while (!stopRequested_.load(std::memory_order_acquire)) {
                std::string reconnErr;
                if (openEndpoint(ep, true, reconnErr)) {
                    resampler.Configure(ep.mixFmt->nSamplesPerSec, kTargetSampleRate);
                    bytesPerSample = ep.mixFmt->wBitsPerSample / 8;
                    srcChannels = ep.mixFmt->nChannels;
                    LogInfo("Desktop audio active -> [" + ep.friendlyName + "]");
                    break;
                }
                if (WaitForSingleObject(stopEvent_.Get(), 250) == WAIT_OBJECT_0) {
                    break;
                }
            }
        }
    }

    ep.Shutdown();
    running_.store(false, std::memory_order_release);
}

} // namespace dualamd
