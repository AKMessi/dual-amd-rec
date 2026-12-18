#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace dualamd {

// Ultra-lightweight, drift-locked, clickless real-time stereo audio mixer (48 kHz).
// Mixes desktop loopback PCM16 (game + Discord) with live toggleable WASAPI microphone
// float32 capture, applying a 10 ms clickless mute/unmute ramp, adjustable mic gain,
// automatic crystal-drift locking, and a transparent soft-knee peak limiter.
class AudioMixer {
public:
    static constexpr uint32_t kSampleRate = 48000;
    static constexpr uint16_t kChannels = 2;
    static constexpr size_t kChunkFrames = 960; // 20.000 ms @ 48 kHz
    static constexpr int64_t kChunkDuration100ns = 200'000LL;

    using OutputCallback = std::function<void(const uint8_t* pcm16Data, size_t byteCount, int64_t pts100ns)>;

    AudioMixer() = default;

    void Initialize(OutputCallback outputCallback, float micGainDb = 0.0f, bool micMuted = false);
    void Reset();

    void SetMicActive(bool active);
    bool IsMicActive() const { return micActive_.load(std::memory_order_acquire); }

    void SetMicMuted(bool muted);
    bool ToggleMicMuted();
    bool IsMicMuted() const { return micMuted_.load(std::memory_order_acquire); }

    void SetMicGainDb(float db);
    float MicGainDb() const { return micGainDb_.load(std::memory_order_relaxed); }

    // Called by WasapiMicCapture thread in Desktop+Mic mode.
    void PushMicFloat(const float* stereoFrames, size_t frameCount);

    // Called by WasapiLoopbackCapture thread every 20 ms in Desktop+Mic mode.
    void ProcessDesktopPcm16(const uint8_t* pcm16Data, size_t byteCount, int64_t pts100ns);

    // Called by WasapiMicCapture thread in Mic-Only mode (--no-audio --mic).
    void ProcessMicOnlyFloat(const float* stereoFrames, size_t frameCount, int64_t pts100ns);
    void FlushMicOnly();

    uint64_t EmittedFrames() const { return emittedFrames_.load(std::memory_order_relaxed); }

private:
    static constexpr size_t kRingCapacityFrames = 19200; // 400 ms @ 48 kHz
    static constexpr size_t kLowWaterFrames = 1200;      // 25 ms
    static constexpr size_t kTargetBufferFrames = 2400;  // 50 ms (centered in 25..75 ms lock window)
    static constexpr size_t kHighWaterFrames = 3600;     // 75 ms
    static constexpr size_t kHardResetFrames = 7680;     // 160 ms
    static constexpr float kMuteRampStep = 1.0f / 480.0f; // 10 ms clickless fade @ 48 kHz

    size_t PopMicFramesLocked(float* dstStereo, size_t wantFrames, bool& outWasTrimmed);

    OutputCallback outputCallback_;

    std::atomic<bool> micActive_{ false };
    std::atomic<bool> micMuted_{ false };
    std::atomic<float> micGainDb_{ 0.0f };
    std::atomic<float> micGainLinear_{ 1.0f };
    std::atomic<uint64_t> emittedFrames_{ 0 };

    // Mic ring buffer (interleaved stereo floats: L, R)
    std::mutex ringMutex_;
    std::vector<float> ring_;
    size_t ringRead_ = 0;
    size_t ringWrite_ = 0;
    size_t ringCount_ = 0;
    bool micPrimed_ = false;

    // Desktop-thread scratch buffers & envelope state
    float muteEnv_ = 0.0f;
    std::vector<float> micScratch_;
    std::vector<float> micRawScratch_;
    std::vector<int16_t> mixedOut_;

    // Mic-only pacing state
    bool micOnlyClockAnchored_ = false;
    int64_t micOnlyNextPts100ns_ = 0;
    std::vector<int16_t> micOnlyAccum_;
};

} // namespace dualamd
