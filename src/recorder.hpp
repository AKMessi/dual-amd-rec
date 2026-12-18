#pragma once

#include "amf/amf_encoder.hpp"
#include "amf/amf_runtime.hpp"
#include "audio/aac_encoder.hpp"
#include "audio/audio_mixer.hpp"
#include "audio/wasapi_capture.hpp"
#include "audio/wasapi_mic_capture.hpp"
#include "capture/desktop_capture.hpp"
#include "common/cli_options.hpp"
#include "common/frame_pool.hpp"
#include "common/timer.hpp"
#include "gpu/gpu_enumerator.hpp"
#include "mux/mkv_muxer.hpp"
#include "mux/mp4_muxer.hpp"
#include "net/rtmp_publisher.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

namespace dualamd {

struct RecordingSummary {
    std::string outputPath;
    double elapsedSeconds = 0.0;
    uint64_t capturedFrames = 0;
    uint64_t uniqueFrames = 0;
    uint64_t encodedFrames = 0;
    uint64_t droppedFrames = 0;
    uint64_t accessLostRecoveries = 0;
    uint64_t audioFrames = 0;
    uint64_t micFrames = 0;
    double avgCopyMapMs = 0.0;
    uint64_t outputBytes = 0;

    bool streamed = false;
    std::string streamEndpointMasked;
    uint64_t streamBytesSent = 0;
    uint64_t streamDroppedVideo = 0;
    uint32_t streamReconnects = 0;
};

class RecordingSession {
public:
    RecordingSession() = default;
    ~RecordingSession();

    RecordingSession(const RecordingSession&) = delete;
    RecordingSession& operator=(const RecordingSession&) = delete;

    bool Start(
        const CliOptions& opts,
        const SelectedGpus& selectedGpus,
        const D3D11DeviceBundle& captureDevice,
        const D3D11DeviceBundle& encodeDevice,
        AmfRuntime& amfRuntime,
        const std::string& outputFilePath,
        std::string& errorOut);

    // Prints single-line telemetry if >= 2 seconds have elapsed since the previous status line.
    void PollTelemetry();

    // Returns true if disk-full protection, disk I/O error, or encoder error requires clean auto-stop.
    bool AutoStopRequested(std::string& reasonOut) const;

    bool Stop(RecordingSummary& outSummary, std::string& errorOut);
    bool IsRunning() const { return running_; }
    double ElapsedSeconds() const;

    // Live F10 toggle: mutes/unmutes active mic, or hot-enables mic mid-recording if desktop audio is active.
    bool ToggleMic(std::string& statusMsgOut);
    bool IsMicActive() const { return micActive_; }
    bool IsMicMuted() const { return audioMixer_.IsMicMuted(); }
    bool IsStreaming() const { return streaming_; }

private:
    bool running_ = false;
    bool streaming_ = false;
    bool saveLocalFile_ = true;
    bool rawOnly_ = false;
    bool useMp4_ = false;
    bool audioActive_ = false;
    bool desktopAudioActive_ = false;
    bool micActive_ = false;
    std::optional<uint32_t> micDeviceIndex_;
    float micGainDb_ = 0.0f;
    std::atomic<bool> muxerReady_{ false };
    VideoCodec codec_ = VideoCodec::HEVC;
    std::string outputPath_;
    std::wstring outputDirWide_;
    bool lowSpaceWarned_ = false;
    bool autoStopTriggered_ = false;
    std::string autoStopReason_;

    QpcClock clock_;
    int64_t sessionStart100ns_ = 0;
    int64_t lastTelemetry100ns_ = 0;
    uint64_t prevCapFrames_ = 0;
    uint64_t prevEncFrames_ = 0;
    uint64_t prevStreamBytes_ = 0;

    Nv12FramePool framePool_;
    Nv12FrameQueue frameQueue_;

    std::unique_ptr<DesktopCapture> capture_;
    std::unique_ptr<AmfEncoder> encoder_;
    AudioMixer audioMixer_;
    std::unique_ptr<WasapiLoopbackCapture> audio_;
    std::unique_ptr<WasapiMicCapture> mic_;
    std::unique_ptr<AacEncoder> aacEncoder_;
    std::unique_ptr<RtmpPublisher> rtmpPublisher_;
    std::unique_ptr<MkvMuxer> mkvMuxer_;
    std::unique_ptr<Mp4Muxer> mp4Muxer_;

    FILE* rawFile_ = nullptr;
    bool rawWroteInitialHeaders_ = false;
    std::atomic<bool> rawWriteFailed_{ false };
    std::atomic<uint64_t> rawBytesWritten_{ 0 };
};

} // namespace dualamd
