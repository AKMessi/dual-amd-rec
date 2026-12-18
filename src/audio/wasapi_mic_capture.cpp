#include "audio/wasapi_mic_capture.hpp"
#include "audio/audio_dsp.hpp"
#include "audio/wasapi_device_watcher.hpp"

#include <initguid.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <propkeydef.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <memory>

namespace dualamd {

namespace {

std::wstring QueryDeviceId(IMMDevice* device) {
    if (device == nullptr) return {};
    LPWSTR rawId = nullptr;
    if (FAILED(device->GetId(&rawId)) || rawId == nullptr) {
        return {};
    }
    std::wstring id(rawId);
    CoTaskMemFree(rawId);
    return id;
}

std::string QueryDeviceFriendlyName(IMMDevice* device) {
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

bool WasapiMicCapture::EnumerateDevices(std::vector<MicDeviceInfo>& outDevices, std::string& errorOut) {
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
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &defDev)) && defDev) {
            defaultConsoleId = QueryDeviceId(defDev.Get());
        }
    }
    std::wstring defaultCommId;
    {
        Microsoft::WRL::ComPtr<IMMDevice> commDev;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &commDev)) && commDev) {
            defaultCommId = QueryDeviceId(commDev.Get());
        }
    }

    Microsoft::WRL::ComPtr<IMMDeviceCollection> collection;
    hr = enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection);
    if (FAILED(hr) || !collection) {
        errorOut = "IMMDeviceEnumerator::EnumAudioEndpoints(eCapture) failed: " + FormatHResult(hr);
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

        MicDeviceInfo info{};
        info.index = static_cast<uint32_t>(outDevices.size());
        info.id = QueryDeviceId(dev.Get());
        info.name = QueryDeviceFriendlyName(dev.Get());
        if (info.name.empty()) {
            info.name = "Microphone " + std::to_string(info.index);
        }
        info.isDefault = (!defaultConsoleId.empty() && info.id == defaultConsoleId);
        info.isCommunicationsDefault = (!defaultCommId.empty() && info.id == defaultCommId);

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

void WasapiMicCapture::PrintDeviceList(
    const std::vector<MicDeviceInfo>& devices,
    const std::optional<uint32_t>& selectedIndex,
    std::ostream& os) {
    os << "Active Windows Microphones (WASAPI Capture Endpoints):\n"
       << "------------------------------------------------------------------------\n";
    if (devices.empty()) {
        os << "  (No active microphone capture devices found)\n"
           << "------------------------------------------------------------------------\n";
        return;
    }
    for (const auto& d : devices) {
        os << "  [" << d.index << "] " << d.name;
        if (d.sampleRate > 0) {
            os << " (" << d.sampleRate << " Hz, "
               << (d.channels == 1 ? "mono" : (std::to_string(d.channels) + " ch")) << ")";
        }
        if (d.isDefault) {
            os << "  *DEFAULT*";
        } else if (d.isCommunicationsDefault) {
            os << "  *COMM DEFAULT*";
        }
        if (selectedIndex.has_value() && *selectedIndex == d.index) {
            os << "  <-- SELECTED";
        }
        os << "\n";
    }
    os << "------------------------------------------------------------------------\n";
}

WasapiMicCapture::~WasapiMicCapture() {
    Stop();
}

bool WasapiMicCapture::Start(
    int64_t sessionStart100ns,
    const std::optional<uint32_t>& deviceIndex,
    MicAudioCallback callback,
    std::string& errorOut) {
    Stop();

    if (!callback) {
        errorOut = "WasapiMicCapture::Start received empty callback.";
        return false;
    }

    sessionStart100ns_ = sessionStart100ns;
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
        errorOut = "Failed to create WASAPI microphone synchronization events.";
        return false;
    }
    stopEvent_.Reset(stopEv);
    readyEvent_.Reset(readyEv);

    thread_ = std::thread(&WasapiMicCapture::CaptureThreadMain, this);
    WaitForSingleObject(readyEvent_.Get(), 5000);

    if (!initOk_.load(std::memory_order_acquire)) {
        errorOut = initError_.empty() ? "WASAPI microphone initialization timed out." : initError_;
        Stop();
        return false;
    }

    return true;
}

void WasapiMicCapture::Stop() {
    stopRequested_.store(true, std::memory_order_release);
    if (stopEvent_) {
        SetEvent(stopEvent_.Get());
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    running_.store(false, std::memory_order_release);
}

void WasapiMicCapture::CaptureThreadMain() {
    ScopedComInit comInit(COINIT_MULTITHREADED);
    ScopedMmcss mmcss(L"Pro Audio");

    auto failInit = [&](const std::string& msg) {
        initError_ = msg;
        initOk_.store(false, std::memory_order_release);
        SetEvent(readyEvent_.Get());
    };

    if (!comInit.Ok()) {
        failInit("CoInitializeEx on WASAPI mic thread failed: " + FormatHResult(comInit.Result()));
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
    watcher.Attach(new WasapiDefaultDeviceWatcher(eCapture, watchState));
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

    struct MicEndpoint {
        Microsoft::WRL::ComPtr<IAudioClient> audioClient;
        Microsoft::WRL::ComPtr<IAudioCaptureClient> captureClient;
        ScopedHandle audioEvent;
        bool useEventCallback = false;
        std::unique_ptr<WAVEFORMATEX, CoTaskMemDeleter> mixFmt;
        SrcSampleKind sampleKind = SrcSampleKind::Unsupported;
        std::wstring deviceId;
        std::string friendlyName;

        void Shutdown() {
            if (audioClient) {
                audioClient->Stop();
            }
            captureClient.Reset();
            audioClient.Reset();
            audioEvent.Reset();
            useEventCallback = false;
            mixFmt.reset();
            deviceId.clear();
        }
    };

    auto openMicEndpoint = [&](MicEndpoint& ep, bool allowDefaultFallback, std::string& openErr) -> bool {
        ep.Shutdown();

        Microsoft::WRL::ComPtr<IMMDevice> device;
        HRESULT ehr = E_FAIL;

        if (!preferredDeviceId_.empty()) {
            ehr = enumerator->GetDevice(preferredDeviceId_.c_str(), &device);
            if (FAILED(ehr) && !allowDefaultFallback) {
                openErr = "Requested microphone device is currently unavailable.";
                return false;
            }
        } else if (requestedIndex_.has_value()) {
            Microsoft::WRL::ComPtr<IMMDeviceCollection> collection;
            ehr = enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection);
            if (FAILED(ehr) || !collection) {
                openErr = "EnumAudioEndpoints(eCapture) failed: " + FormatHResult(ehr);
                return false;
            }
            UINT count = 0;
            collection->GetCount(&count);
            if (*requestedIndex_ >= count) {
                openErr = "Requested --mic-device " + std::to_string(*requestedIndex_) +
                          " out of range (" + std::to_string(count) +
                          " active microphone(s) found). Run --list-mics to see valid indices.";
                return false;
            }
            ehr = collection->Item(*requestedIndex_, &device);
            if (SUCCEEDED(ehr) && device) {
                preferredDeviceId_ = QueryDeviceId(device.Get());
            }
        }

        if (!device) {
            ehr = enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &device);
            if (FAILED(ehr) || !device) {
                ehr = enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &device);
            }
            if (FAILED(ehr) || !device) {
                openErr = "No active Windows microphone found (GetDefaultAudioEndpoint(eCapture) failed: " +
                          FormatHResult(ehr) + ").";
                return false;
            }
        }

        ep.deviceId = QueryDeviceId(device.Get());
        ep.friendlyName = QueryDeviceFriendlyName(device.Get());
        if (ep.friendlyName.empty()) {
            ep.friendlyName = "Default Microphone";
        }

        ehr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(ep.audioClient.GetAddressOf()));
        if (FAILED(ehr)) {
            openErr = "IMMDevice::Activate(IAudioClient) for mic failed: " + FormatHResult(ehr);
            return false;
        }

        WAVEFORMATEX* rawMixFmt = nullptr;
        ehr = ep.audioClient->GetMixFormat(&rawMixFmt);
        if (FAILED(ehr) || rawMixFmt == nullptr) {
            openErr = "IAudioClient::GetMixFormat for mic failed: " + FormatHResult(ehr);
            return false;
        }
        ep.mixFmt.reset(rawMixFmt);

        ep.sampleKind = DetectSampleKind(ep.mixFmt.get());
        if (ep.sampleKind == SrcSampleKind::Unsupported) {
            openErr = "Unsupported microphone WASAPI mix format (tag=" + std::to_string(ep.mixFmt->wFormatTag) +
                      ", bits=" + std::to_string(ep.mixFmt->wBitsPerSample) + ").";
            return false;
        }

        constexpr REFERENCE_TIME kBufferDuration = 1'000'000LL; // 100 ms
        HANDLE aEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (aEv != nullptr) {
            ehr = ep.audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                kBufferDuration,
                0,
                ep.mixFmt.get(),
                nullptr);
            if (SUCCEEDED(ehr) && SUCCEEDED(ep.audioClient->SetEventHandle(aEv))) {
                ep.audioEvent.Reset(aEv);
                ep.useEventCallback = true;
            } else {
                CloseHandle(aEv);
                ep.audioClient.Reset();
                ehr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                       reinterpret_cast<void**>(ep.audioClient.GetAddressOf()));
                if (SUCCEEDED(ehr)) {
                    ehr = ep.audioClient->Initialize(
                        AUDCLNT_SHAREMODE_SHARED,
                        0,
                        kBufferDuration,
                        0,
                        ep.mixFmt.get(),
                        nullptr);
                }
            }
        } else {
            ehr = ep.audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                0,
                kBufferDuration,
                0,
                ep.mixFmt.get(),
                nullptr);
        }

        if (FAILED(ehr)) {
            ep.Shutdown();
            openErr = "IAudioClient::Initialize(eCapture) failed: " + FormatHResult(ehr);
            return false;
        }

        ehr = ep.audioClient->GetService(IID_PPV_ARGS(&ep.captureClient));
        if (FAILED(ehr)) {
            ep.Shutdown();
            openErr = "IAudioClient::GetService(IAudioCaptureClient) for mic failed: " + FormatHResult(ehr);
            return false;
        }

        ehr = ep.audioClient->Start();
        if (FAILED(ehr)) {
            ep.Shutdown();
            openErr = "IAudioClient::Start for mic failed: " + FormatHResult(ehr);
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

    MicEndpoint ep{};
    std::string initEpErr;
    if (!openMicEndpoint(ep, false, initEpErr)) {
        failInit(initEpErr);
        return;
    }

    running_.store(true, std::memory_order_release);
    initOk_.store(true, std::memory_order_release);
    SetEvent(readyEvent_.Get());

    CubicStereoResampler resampler;
    resampler.Configure(ep.mixFmt->nSamplesPerSec, kTargetSampleRate);

    HighPassFilterStereo hpFilter;
    hpFilter.Configure(kTargetSampleRate, 80.0f);

    uint16_t bytesPerSample = ep.mixFmt->wBitsPerSample / 8;
    uint16_t srcChannels = ep.mixFmt->nChannels;

    std::vector<float> stereoScratch;
    std::vector<float> resampledStereo;
    resampledStereo.reserve(4096);

    while (!stopRequested_.load(std::memory_order_acquire)) {
        if (ep.useEventCallback) {
            HANDLE handles[3] = { stopEvent_.Get(), deviceChangeEvent.Get(), ep.audioEvent.Get() };
            DWORD waitRes = WaitForMultipleObjects(3, handles, FALSE, 25);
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
                    hpFilter.Reset();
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
                const int64_t relPts100ns = std::max<int64_t>(0, pktAbs100ns - sessionStart100ns_);

                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || dataPtr == nullptr) {
                    stereoScratch.assign(static_cast<size_t>(numFrames) * 2, 0.0f);
                } else {
                    DownmixMicToCenteredStereoFloat(
                        dataPtr, numFrames, srcChannels, bytesPerSample, ep.sampleKind, stereoScratch);
                }

                ep.captureClient->ReleaseBuffer(numFrames);

                resampledStereo.clear();
                resampler.ProcessToFloat(stereoScratch, resampledStereo);
                const size_t outFrames = resampledStereo.size() / 2;
                if (outFrames > 0) {
                    hpFilter.ProcessInPlace(resampledStereo.data(), outFrames);
                    capturedFrames_.fetch_add(outFrames, std::memory_order_relaxed);
                    callback_(resampledStereo.data(), outFrames, relPts100ns);
                }
            }
        }

        // Seamless Windows default mic switch OR wireless headset/USB mic disconnect recovery.
        if ((deviceLost || defaultSwitched) && !stopRequested_.load(std::memory_order_acquire)) {
            if (defaultSwitched && !deviceLost) {
                std::cout << "\n";
                LogInfo("Windows default microphone changed; switching mic capture...");
            } else {
                std::cout << "\n";
                LogWarn("WASAPI microphone disconnected/changed; reconnecting...");
            }
            ep.Shutdown();
            hpFilter.Reset();
            while (!stopRequested_.load(std::memory_order_acquire)) {
                std::string reconnErr;
                if (openMicEndpoint(ep, true, reconnErr)) {
                    resampler.Configure(ep.mixFmt->nSamplesPerSec, kTargetSampleRate);
                    bytesPerSample = ep.mixFmt->wBitsPerSample / 8;
                    srcChannels = ep.mixFmt->nChannels;
                    LogInfo("Microphone active -> [" + ep.friendlyName + "]");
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
