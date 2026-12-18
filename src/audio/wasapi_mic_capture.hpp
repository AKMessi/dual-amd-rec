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

struct MicDeviceInfo {
    uint32_t index = 0;
    std::wstring id;
    std::string name;
    bool isDefault = false;
    bool isCommunicationsDefault = false;
    uint32_t sampleRate = 0;
    uint16_t channels = 0;
};

// Lightweight, zero-dependency WASAPI microphone capture (eCapture).
// Converts any Windows mic format (mono/stereo/float/PCM, 16..192 kHz) to 48 kHz
// stereo float32 with an 80 Hz DC/rumble high-pass filter and automatic reconnect
// for wireless gaming headsets.
class WasapiMicCapture {
public:
    static constexpr uint32_t kTargetSampleRate = 48000;
    static constexpr uint16_t kTargetChannels = 2;

    using MicAudioCallback = std::function<void(const float* stereoFrames, size_t frameCount, int64_t pts100ns)>;

    WasapiMicCapture() = default;
    ~WasapiMicCapture();

    WasapiMicCapture(const WasapiMicCapture&) = delete;
    WasapiMicCapture& operator=(const WasapiMicCapture&) = delete;

    static bool EnumerateDevices(std::vector<MicDeviceInfo>& outDevices, std::string& errorOut);
    static void PrintDeviceList(
        const std::vector<MicDeviceInfo>& devices,
        const std::optional<uint32_t>& selectedIndex = std::nullopt,
        std::ostream& os = std::cout);

    bool Start(
        int64_t sessionStart100ns,
        const std::optional<uint32_t>& deviceIndex,
        MicAudioCallback callback,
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

    int64_t sessionStart100ns_ = 0;
    std::optional<uint32_t> requestedIndex_;
    std::wstring preferredDeviceId_;
    MicAudioCallback callback_;
    QpcClock clock_;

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
