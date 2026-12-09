#pragma once

#include "common/cli_options.hpp"
#include "mux/nal_parser.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dualamd {

struct MkvMuxerConfig {
    std::string filePath;
    VideoCodec codec = VideoCodec::HEVC;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;

    bool hasAudio = true;
    uint32_t audioSampleRate = 48000;
    uint16_t audioChannels = 2;
    uint16_t audioBitsPerSample = 16;

    // Optional Annex-B ExtraData from AMF encoder Init(); live IDR parameter sets are preferred.
    std::vector<uint8_t> initialExtraData;

    // Optional Matroska Info.WritingApp metadata (auto-populated with detected capture/encode GPUs).
    std::string writingApp;
};

// Self-contained, crash-safe EBML/Matroska (.mkv) muxer with:
//  - 0.1 ms (100 us) TimestampScale precision for butter-smooth 60fps / 50fps / 100fps playback
//  - Dedicated async disk writer thread so SSD/HDD flushes NEVER stall video encode or audio capture
//  - Unknown-size Segment during live recording + per-keyframe flushed Clusters (crash-safe)
//  - Clean Finalize(): drains writer thread, writes Cues, patches Duration, SeekHead, and Segment size
class MkvMuxer {
public:
    static constexpr uint64_t kTimestampScaleNs = 100'000ULL; // 0.1 ms (100 us) per MKV tick

    MkvMuxer() = default;
    ~MkvMuxer();

    MkvMuxer(const MkvMuxer&) = delete;
    MkvMuxer& operator=(const MkvMuxer&) = delete;

    bool Open(const MkvMuxerConfig& config, std::string& errorOut);

    bool WriteVideoPacket(
        const uint8_t* annexBData,
        size_t size,
        int64_t pts100ns,
        bool isKeyFrameHint);

    bool WriteAudioPacket(
        const uint8_t* pcmData,
        size_t size,
        int64_t pts100ns);

    bool Finalize(std::string& errorOut);

    uint64_t BytesWritten() const {
        return bytesWritten_.load(std::memory_order_relaxed) +
               bufferedClusterBytes_.load(std::memory_order_relaxed);
    }
    uint64_t VideoPacketsWritten() const { return videoPackets_.load(std::memory_order_relaxed); }
    uint64_t AudioPacketsWritten() const { return audioPackets_.load(std::memory_order_relaxed); }
    bool HasWriteError() const { return ioWriteFailed_.load(std::memory_order_acquire); }

private:
    struct PendingAudio {
        std::vector<uint8_t> data;
        int64_t ptsTicks = 0;
    };

    struct CueRecord {
        int64_t timestampTicks = 0;
        uint64_t clusterSegmentPos = 0;
    };

    struct DiskChunk {
        std::vector<uint8_t> bytes;
        bool flushAfter = false;
    };

    bool WriteHeadersLocked(const std::vector<uint8_t>& codecPrivate);
    void StartClusterLocked(int64_t timestampTicks, bool startsWithVideoKeyFrame);
    bool FlushClusterLocked();
    bool AppendSimpleBlockLocked(uint8_t trackNum, int64_t ptsTicks, bool keyFrame, const uint8_t* payload, size_t size);
    bool EnqueueDiskChunkLocked(std::vector<uint8_t>&& data, bool flushAfter);
    void DiskWriterThreadMain();

    MkvMuxerConfig config_{};
    CodecConfigData codecConfig_{};
    FILE* file_ = nullptr;
    bool headersWritten_ = false;
    bool finalized_ = false;

    int64_t logicalFileOffset_ = 0;
    int64_t segmentSizeFieldOffset_ = 0;
    int64_t segmentDataStartOffset_ = 0;
    int64_t seekHeadPlaceholderOffset_ = 0;
    size_t seekHeadPlaceholderBytes_ = 0;
    int64_t infoOffset_ = 0;
    int64_t tracksOffset_ = 0;
    int64_t durationValueOffset_ = 0;

    bool hasActiveCluster_ = false;
    int64_t activeClusterTimestampTicks_ = 0;
    bool activeClusterStartsWithVideoKey_ = false;
    std::vector<uint8_t> clusterBuf_;

    int64_t maxTimestampTicks_ = 0;
    int64_t lastVideoPtsTicks_ = -1;
    int64_t lastAudioPtsTicks_ = -1;

    std::vector<PendingAudio> earlyAudio_;
    std::vector<CueRecord> cues_;

    // Async disk writer state
    std::mutex ioMutex_;
    std::condition_variable ioCv_;
    std::deque<DiskChunk> ioQueue_;
    bool ioStop_ = false;
    std::atomic<bool> ioWriteFailed_{ false };
    std::thread writerThread_;

    mutable std::mutex mutex_;
    std::atomic<uint64_t> bytesWritten_{ 0 };
    std::atomic<uint64_t> bufferedClusterBytes_{ 0 };
    std::atomic<uint64_t> videoPackets_{ 0 };
    std::atomic<uint64_t> audioPackets_{ 0 };
};

} // namespace dualamd
