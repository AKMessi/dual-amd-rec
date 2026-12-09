#pragma once

#include "common/hr_util.hpp"
#include "common/timer.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dualamd {

// Dedicated-thread WASAPI desktop audio loopback capture.
// Converts any Windows render mix format to 48 kHz, 16-bit signed stereo PCM
// with QPC-aligned 100ns timestamps.
class WasapiLoopbackCapture {
public:
    static constexpr uint32_t kTargetSampleRate = 48000;
    static constexpr uint16_t kTargetChannels = 2;
    static constexpr uint16_t kTargetBitsPerSample = 16;

    using AudioCallback = std::function<void(const uint8_t* pcmData, size_t byteCount, int64_t pts100ns)>;

    WasapiLoopbackCapture() = default;
    ~WasapiLoopbackCapture();

    WasapiLoopbackCapture(const WasapiLoopbackCapture&) = delete;
    WasapiLoopbackCapture& operator=(const WasapiLoopbackCapture&) = delete;

    bool Start(int64_t sessionStart100ns, AudioCallback callback, std::string& errorOut);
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
    AudioCallback callback_;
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
