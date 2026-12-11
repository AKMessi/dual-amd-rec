#pragma once

#include "common/cli_options.hpp"
#include "mux/nal_parser.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dualamd {

struct Mp4MuxerConfig {
    std::string filePath;
    VideoCodec codec = VideoCodec::HEVC;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;

    bool hasAudio = true;
    uint32_t audioSampleRate = 48000;
    uint16_t audioChannels = 2;
    uint32_t audioBitrateBps = 192000;
    std::vector<uint8_t> audioSpecificConfig; // ISO 14496-3 AudioSpecificConfig (e.g. 0x11, 0x90)

    // Optional Annex-B ExtraData from AMF encoder Init(); live IDR parameter sets are preferred.
    std::vector<uint8_t> initialExtraData;

    // Optional MP4 udta/meta/ilst ©too metadata string (auto-populated with detected GPUs).
    std::string writingApp;
};

// Self-contained ISO/IEC 14496-12 MP4 muxer with:
//  - Dedicated async disk writer thread (512 KiB stdio buffer, never stalls encode/capture)
//  - 64-bit mdat largesize + co64 chunk offsets (fully >4 GB safe for long recordings)
//  - Universal hvc1 / avc1 sample entries + nclx BT.709 colr + pasp + AAC-LC mp4a/esds
//  - Exact 90 kHz video timescale + 48 kHz sample-exact audio timescale + edts/elst A/V sync
class Mp4Muxer {
public:
    static constexpr uint32_t kVideoTimescale = 90000;
    static constexpr uint32_t kMovieTimescale = 90000;
    static constexpr uint32_t kAacFrameSamples = 1024;

    Mp4Muxer() = default;
    ~Mp4Muxer();

    Mp4Muxer(const Mp4Muxer&) = delete;
    Mp4Muxer& operator=(const Mp4Muxer&) = delete;

    bool Open(const Mp4MuxerConfig& config, std::string& errorOut);

    bool WriteVideoPacket(
        const uint8_t* annexBData,
        size_t size,
        int64_t pts100ns,
        bool isKeyFrameHint);

    bool WriteAudioPacket(
        const uint8_t* aacData,
        size_t size,
        int64_t pts100ns);

    bool Finalize(std::string& errorOut);

    uint64_t BytesWritten() const {
        return bytesWritten_.load(std::memory_order_relaxed);
    }

    bool HasWriteError() const {
        return ioWriteFailed_.load(std::memory_order_acquire);
    }

    uint64_t VideoPacketCount() const { return videoPackets_.load(std::memory_order_relaxed); }
    uint64_t AudioPacketCount() const { return audioPackets_.load(std::memory_order_relaxed); }

private:
    struct SampleRecord {
        uint64_t offset = 0;
        uint32_t size = 0;
        int64_t pts100ns = 0;
        bool isKeyFrame = false;
    };

    struct DiskChunk {
        std::vector<uint8_t> bytes;
        bool flushAfter = false;
    };

    void WriterThreadMain();
    bool EnqueueDiskChunkLocked(std::vector<uint8_t>&& data, bool flushAfter);
    bool WriteInitialHeaderLocked();
    std::vector<uint8_t> BuildMoovBoxLocked() const;

    Mp4MuxerConfig config_{};
    FILE* file_ = nullptr;
    std::mutex mutex_;
    bool finalized_ = false;
    bool codecConfigReady_ = false;

    CodecConfigData codecConfig_{};
    std::vector<uint8_t> videoDecoderConfig_;

    uint64_t mdatHeaderOffset_ = 0;
    uint64_t mdatDataStartOffset_ = 0;
    uint64_t logicalFileOffset_ = 0;

    std::vector<SampleRecord> videoSamples_;
    std::vector<SampleRecord> audioSamples_;

    // Async disk I/O worker state
    std::mutex ioMutex_;
    std::condition_variable ioCv_;
    std::deque<DiskChunk> ioQueue_;
    bool ioStop_ = false;
    std::atomic<bool> ioWriteFailed_{ false };
    std::thread writerThread_;

    std::atomic<uint64_t> bytesWritten_{ 0 };
    std::atomic<uint64_t> videoPackets_{ 0 };
    std::atomic<uint64_t> audioPackets_{ 0 };
};

} // namespace dualamd
