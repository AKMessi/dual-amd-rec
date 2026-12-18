#pragma once

#include "common/hr_util.hpp"
#include "common/timer.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dualamd {

struct AudioMixerTelemetry {
    int32_t desktopPeakDbfs = -96; // -96 = silence, 0 = full scale
    int32_t micPeakDbfs = -96;
    uint64_t desktopUnderruns = 0;
    uint64_t micUnderruns = 0;
    uint64_t emittedFrames = 0;
};

// Broadcast-grade, master-clock decoupled real-time 48 kHz stereo audio mixer.
//
// Runs a dedicated MMCSS "Pro Audio" clock thread paced by a high-resolution waitable timer
// emitting exact 1024-sample (21.3333 ms) stereo PCM16 frames — matching AAC-LC's native frame
// size 1:1 with sample-exact QPC-anchored monotonic timestamps.
//
// Desktop loopback (Game + Discord) and Microphone capture push asynchronously into two
// independent, drift-locked float32 ring buffers (30..80 ms lock window, 50 ms target cushion).
// Neither device can ever stall, desync, or corrupt the other — even across silent scenes,
// Alt-Tabs, wireless headset reconnects, or Windows default-device switches.
class AudioMixer {
public:
    static constexpr uint32_t kSampleRate = 48000;
    static constexpr uint16_t kChannels = 2;
    static constexpr size_t kOutputFramesPerTick = 1024; // Exact AAC-LC frame (21.3333 ms @ 48 kHz)

    using OutputCallback = std::function<void(const uint8_t* pcm16Data, size_t byteCount, int64_t pts100ns)>;

    AudioMixer() = default;
    ~AudioMixer();

    AudioMixer(const AudioMixer&) = delete;
    AudioMixer& operator=(const AudioMixer&) = delete;

    bool Start(
        int64_t sessionStart100ns,
        OutputCallback outputCallback,
        float micGainDb,
        bool micMuted,
        std::string& errorOut);
    void Stop();

    void SetDesktopActive(bool active);
    bool IsDesktopActive() const { return desktopActive_.load(std::memory_order_acquire); }

    void SetMicActive(bool active);
    bool IsMicActive() const { return micActive_.load(std::memory_order_acquire); }

    void SetMicMuted(bool muted);
    bool ToggleMicMuted();
    bool IsMicMuted() const { return micMuted_.load(std::memory_order_acquire); }

    void SetMicGainDb(float db);
    float MicGainDb() const { return micGainDb_.load(std::memory_order_relaxed); }

    // Called asynchronously from WasapiLoopbackCapture thread (48 kHz stereo float32).
    void PushDesktopFloat(const float* stereoFrames, size_t frameCount);

    // Called asynchronously from WasapiMicCapture thread (48 kHz stereo float32).
    void PushMicFloat(const float* stereoFrames, size_t frameCount);

    uint64_t EmittedFrames() const { return emittedFrames_.load(std::memory_order_relaxed); }
    AudioMixerTelemetry GetTelemetry() const;

private:
    struct ChannelRing {
        static constexpr size_t kCapacityFrames = 24000;  // 500 ms @ 48 kHz
        static constexpr size_t kLowWaterFrames = 960;    // 20 ms
        static constexpr size_t kTargetFrames = 1920;     // 40 ms (tight <25 ms A/V sync + 2-packet cushion)
        static constexpr size_t kHighWaterFrames = 3120;  // 65 ms
        static constexpr size_t kHardResetFrames = 7680;  // 160 ms

        std::mutex mutex;
        std::vector<float> ring;
        size_t readPos = 0;
        size_t writePos = 0;
        size_t count = 0;
        bool primed = false;
        bool needsFadeIn = false;
        uint64_t underruns = 0;
        std::vector<float> rawScratch;

        void Reset();
        void ClearLocked();
        void Push(const float* stereoFrames, size_t frameCount);
        // Reads wantFrames into dstStereo (always zero-filled/faded cleanly on underrun).
        // Returns true if valid audio samples were produced.
        bool PopDriftLocked(float* dstStereo, size_t wantFrames);
    };

    void MixerThreadMain();

    static constexpr float kMuteRampStep = 1.0f / 480.0f; // 10 ms clickless fade @ 48 kHz

    int64_t sessionStart100ns_ = 0;
    OutputCallback outputCallback_;
    QpcClock clock_;
    ScopedHandle stopEvent_;
    std::atomic<bool> stopRequested_{ false };
    std::atomic<bool> running_{ false };
    std::thread mixerThread_;

    std::atomic<bool> desktopActive_{ false };
    std::atomic<bool> micActive_{ false };
    std::atomic<bool> micMuted_{ false };
    std::atomic<float> micGainDb_{ 0.0f };
    std::atomic<float> micGainLinear_{ 1.0f };

    ChannelRing desktopRing_;
    ChannelRing micRing_;

    // Live level & telemetry state
    std::atomic<uint64_t> emittedFrames_{ 0 };
    std::atomic<int32_t> desktopPeakDbfs_{ -96 };
    std::atomic<int32_t> micPeakDbfs_{ -96 };
    std::atomic<uint64_t> desktopUnderruns_{ 0 };
    std::atomic<uint64_t> micUnderruns_{ 0 };
};

} // namespace dualamd
