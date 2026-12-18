#pragma once

#include <mftransform.h>
#include <wrl/client.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace dualamd {

// Lightweight zero-dependency Windows Media Foundation AAC-LC encoder (CLSID_AACMFTEncoder).
// Encodes 48 kHz 16-bit stereo PCM from WasapiLoopbackCapture into raw AAC-LC frames (1024 samples/frame)
// suitable for ISO BMFF MP4 muxing with AudioSpecificConfig (esds).
class AacEncoder {
public:
    static constexpr uint32_t kSampleRate = 48000;
    static constexpr uint16_t kChannels = 2;
    static constexpr uint16_t kBitsPerSample = 16;
    static constexpr uint32_t kDefaultBitrateBps = 192000; // 192 kbps stereo (max supported by Win11 AAC MFT)
    static constexpr uint32_t kFrameSamples = 1024;

    using AacPacketCallback = std::function<void(const uint8_t* aacData, size_t bytes, int64_t pts100ns)>;

    AacEncoder() = default;
    ~AacEncoder();

    AacEncoder(const AacEncoder&) = delete;
    AacEncoder& operator=(const AacEncoder&) = delete;

    bool Initialize(uint32_t bitrateBps, std::string& errorOut);
    void Shutdown();

    bool EncodePcm(
        const uint8_t* pcmData,
        size_t pcmBytes,
        int64_t pts100ns,
        const AacPacketCallback& callback);

    bool Flush(const AacPacketCallback& callback);

    const std::vector<uint8_t>& AudioSpecificConfig() const { return audioSpecificConfig_; }
    uint32_t BitrateBps() const { return bitrateBps_; }
    bool IsInitialized() const { return initialized_; }

private:
    void ShutdownLocked();
    bool DrainOutputsLocked(const AacPacketCallback& callback);
    bool SubmitExactFrameLocked(const uint8_t* frameData, size_t frameBytes, int64_t pts100ns, const AacPacketCallback& callback);

    std::mutex mutex_;
    bool initialized_ = false;
    bool mfStarted_ = false;
    bool comInitialized_ = false;

    uint32_t bitrateBps_ = kDefaultBitrateBps;
    bool mftProvidesOutputSamples_ = false;
    DWORD outputBufferSize_ = 8192;
    std::vector<uint8_t> audioSpecificConfig_;
    std::vector<uint8_t> outputScratch_;

    // Exact 1024-sample AAC frame accumulator + monotonic sample-counted output PTS
    std::vector<uint8_t> pcmAccum_;
    bool ptsAnchored_ = false;
    int64_t basePts100ns_ = 0;
    uint64_t submittedFrames_ = 0;
    uint64_t emittedAacFrames_ = 0;

    Microsoft::WRL::ComPtr<IMFTransform> mft_;
};

} // namespace dualamd
