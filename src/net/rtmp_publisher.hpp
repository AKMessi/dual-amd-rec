#pragma once

#include "common/cli_options.hpp"
#include "mux/nal_parser.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dualamd {

struct RtmpPublisherConfig {
    std::string serverUrl;   // e.g. "rtmp://a.rtmp.youtube.com/live2" or "rtmps://a.rtmps.youtube.com/live2"
    std::string streamKey;   // YouTube stream key (never printed or logged)
    VideoCodec codec = VideoCodec::HEVC;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    uint32_t videoBitrateKbps = 8000;

    bool hasAudio = true;
    uint32_t audioSampleRate = 48000;
    uint16_t audioChannels = 2;
    uint32_t audioBitrateBps = 192000;
    std::vector<uint8_t> audioSpecificConfig;

    // Optional Annex-B ExtraData from AMF Init(); live IDR parameter sets are preferred.
    std::vector<uint8_t> initialExtraData;
    std::string encoderName = "DualAMDRec 2.4.1";
};

struct RtmpStatsSnapshot {
    bool connected = false;
    bool reconnecting = false;
    uint64_t bytesSent = 0;
    uint64_t videoPacketsSent = 0;
    uint64_t audioPacketsSent = 0;
    uint64_t droppedVideoPackets = 0;
    uint32_t reconnectCount = 0;
    size_t queuedPackets = 0;
};

// Self-contained zero-dependency RTMP 1.0 + RTMPS (Windows Schannel TLS) + Enhanced RTMP (HEVC hvc1)
// live stream publisher. Uses a dedicated async network thread with bounded congestion dropping
// (drops to next IDR keyframe without stalling capture/encode) and automatic reconnect.
class RtmpPublisher {
public:
    RtmpPublisher() = default;
    ~RtmpPublisher();

    RtmpPublisher(const RtmpPublisher&) = delete;
    RtmpPublisher& operator=(const RtmpPublisher&) = delete;

    // Parses an RTMP/RTMPS URL (and optional separate streamKey) and returns a safe masked display string.
    static bool ValidateAndMaskEndpoint(
        const std::string& serverUrl,
        const std::string& streamKey,
        std::string& outMasked,
        std::string& errorOut);

    // Starts the async publisher thread and verifies initial connection + RTMP publish handshake.
    bool Start(const RtmpPublisherConfig& config, std::string& errorOut);

    // Non-blocking enqueue from AMF output thread.
    void EnqueueVideo(
        const uint8_t* annexBData,
        size_t size,
        int64_t pts100ns,
        bool isKeyFrameHint);

    // Non-blocking enqueue from AAC encoder callback.
    void EnqueueAudio(
        const uint8_t* aacData,
        size_t size,
        int64_t pts100ns);

    // Gracefully flushes short tail, sends FCUnpublish/deleteStream, and closes connection.
    void Stop();

    RtmpStatsSnapshot GetStats() const;
    std::string MaskedEndpoint() const { return maskedEndpoint_; }
    bool HasFatalError(std::string& errorOut) const;

private:
    struct QueuedPacket {
        bool isVideo = true;
        bool isKeyFrame = false;
        int64_t pts100ns = 0;
        std::vector<uint8_t> payload; // Length-prefixed NALUs (video) or raw AAC frame (audio)
    };

    void NetworkThreadMain();
    void DropVideoAndSyncAudioLocked();

    RtmpPublisherConfig config_{};
    std::string host_;
    uint16_t port_ = 1935;
    bool useTls_ = false;
    std::string app_;
    std::string tcUrl_;
    std::string publishName_;
    std::string maskedEndpoint_;

    CodecConfigData codecConfig_{};
    std::vector<uint8_t> videoDecoderConfig_; // avcC or hvcC

    mutable std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::deque<QueuedPacket> videoQueue_;
    std::deque<QueuedPacket> audioQueue_;
    bool stopRequested_ = false;
    bool initialConnectDone_ = false;
    bool initialConnectOk_ = false;
    std::string initialConnectError_;
    bool fatalError_ = false;
    std::string fatalErrorMsg_;

    std::atomic<bool> connected_{ false };
    std::atomic<bool> reconnecting_{ false };
    std::atomic<uint64_t> bytesSent_{ 0 };
    std::atomic<uint64_t> videoPacketsSent_{ 0 };
    std::atomic<uint64_t> audioPacketsSent_{ 0 };
    std::atomic<uint64_t> droppedVideoPackets_{ 0 };
    std::atomic<uint32_t> reconnectCount_{ 0 };

    std::thread netThread_;
};

} // namespace dualamd
