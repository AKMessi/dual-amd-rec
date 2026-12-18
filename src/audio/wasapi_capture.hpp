#pragma once

#include "common/hr_util.hpp"
#include "common/timer.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace dualamd {

struct AudioOutputDeviceInfo {
    uint32_t index = 0;
    std::wstring id;
    std::string name;
    bool isDefault = false;
    uint32_t sampleRate = 0;
    uint16_t channels = 0;
};

// Dedicated-thread WASAPI desktop audio loopback capture (Game + Discord).
// Converts any Windows render mix format to 48 kHz stereo float32 with:
//  - Explicit playback device selection OR automatic Windows Default Device tracking (IMMNotificationClient)
//  - Continuous silent-render keepalive refill so WDM virtual/USB drivers never stall loopback
//  - Automatic headset disconnect/reconnect & discontinuity recovery
class WasapiLoopbackCapture {
public:
    static constexpr uint32_t kTargetSampleRate = 48000;
    static constexpr uint16_t kTargetChannels = 2;
    static constexpr uint16_t kTargetBitsPerSample = 16;

    using FloatAudioCallback = std::function<void(const float* stereoFrames, size_t frameCount)>;

    WasapiLoopbackCapture() = default;
    ~WasapiLoopbackCapture();

    WasapiLoopbackCapture(const WasapiLoopbackCapture&) = delete;
    WasapiLoopbackCapture& operator=(const WasapiLoopbackCapture&) = delete;

    static bool EnumerateDevices(std::vector<AudioOutputDeviceInfo>& outDevices, std::string& errorOut);
    static void PrintDeviceList(
        const std::vector<AudioOutputDeviceInfo>& devices,
        const std::optional<uint32_t>& selectedIndex = std::nullopt,
        std::ostream& os = std::cout);

    bool Start(
        const std::optional<uint32_t>& deviceIndex,
        FloatAudioCallback callback,
        std::string& errorOut);
    void Stop();

    bool IsRunning() const { return running_.load(std::memory_order_acquire); }
    std::string DeviceName() const {
        std::lock_guard<std::mutex> lk(deviceNameMutex_);
        return deviceName_;
    }
    uint64_t CapturedFrames() const { return capturedFrames_.load(std::memory_order_relaxed); }

private:
    void CaptureThreadMain();

    std::optional<uint32_t> requestedIndex_;
    std::wstring preferredDeviceId_;
    FloatAudioCallback callback_;

    ScopedHandle stopEvent_;
    ScopedHandle readyEvent_;
    std::atomic<bool> stopRequested_{ false };
    std::atomic<bool> running_{ false };
    std::atomic<bool> initOk_{ false };
    std::string initError_;
    mutable std::mutex deviceNameMutex_;
    std::string deviceName_;

    std::thread thread_;
    std::atomic<uint64_t> capturedFrames_{ 0 };
};

} // namespace dualamd
