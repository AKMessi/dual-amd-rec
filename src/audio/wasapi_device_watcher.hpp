#pragma once

#include <mmdeviceapi.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

namespace dualamd {

// Thread-safe COM IMMNotificationClient that detects Windows Default Audio Device changes
// (e.g., turning on a wireless headset or switching playback/mic in Windows Sound Settings)
// and device removal/state changes, waking the capture thread cleanly without dangling pointers.
class WasapiDefaultDeviceWatcher final : public IMMNotificationClient {
public:
    struct State {
        std::atomic<bool> defaultChanged{ false };
        std::atomic<bool> pinnedDeviceLost{ false };
        std::mutex wakeMutex;
        HANDLE wakeEvent = nullptr;
        std::wstring watchedDeviceId;
        bool followDefault = true;
    };

    WasapiDefaultDeviceWatcher(EDataFlow targetFlow, std::shared_ptr<State> state)
        : targetFlow_(targetFlow), state_(std::move(state)) {}

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = static_cast<ULONG>(refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (n == 0) {
            delete this;
        }
        return n;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (ppvObject == nullptr) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppvObject = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == targetFlow_ && role == eConsole && state_) {
            std::lock_guard<std::mutex> lk(state_->wakeMutex);
            if (state_->followDefault) {
                state_->defaultChanged.store(true, std::memory_order_release);
                if (state_->wakeEvent != nullptr) {
                    SetEvent(state_->wakeEvent);
                }
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR pwstrDeviceId, DWORD dwNewState) override {
        if (pwstrDeviceId != nullptr && dwNewState != DEVICE_STATE_ACTIVE && state_) {
            std::lock_guard<std::mutex> lk(state_->wakeMutex);
            if (!state_->watchedDeviceId.empty() && state_->watchedDeviceId == pwstrDeviceId) {
                state_->pinnedDeviceLost.store(true, std::memory_order_release);
                if (state_->wakeEvent != nullptr) {
                    SetEvent(state_->wakeEvent);
                }
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR pwstrDeviceId) override {
        if (pwstrDeviceId != nullptr && state_) {
            std::lock_guard<std::mutex> lk(state_->wakeMutex);
            if (!state_->watchedDeviceId.empty() && state_->watchedDeviceId == pwstrDeviceId) {
                state_->pinnedDeviceLost.store(true, std::memory_order_release);
                if (state_->wakeEvent != nullptr) {
                    SetEvent(state_->wakeEvent);
                }
            }
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    std::atomic<long> refCount_{ 1 };
    EDataFlow targetFlow_ = eRender;
    std::shared_ptr<State> state_;
};

} // namespace dualamd
