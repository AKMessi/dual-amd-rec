#include "recorder.hpp"
#include "common/hr_util.hpp"
#include "mux/nal_parser.hpp"

#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>

namespace dualamd {

namespace {

constexpr uint64_t kAutoStopMinFreeBytes = 250ULL * 1024ULL * 1024ULL; // 250 MiB safety reserve for Cues/Finalize
constexpr uint64_t kWarnLowFreeBytes = 1024ULL * 1024ULL * 1024ULL;    // 1.0 GiB warning

bool QueryFreeDiskBytes(const std::wstring& dirPath, uint64_t& outFreeBytes) {
    ULARGE_INTEGER freeAvail{};
    const wchar_t* queryPath = dirPath.empty() ? L"." : dirPath.c_str();
    if (!GetDiskFreeSpaceExW(queryPath, &freeAvail, nullptr, nullptr)) {
        return false;
    }
    outFreeBytes = freeAvail.QuadPart;
    return true;
}

} // namespace

RecordingSession::~RecordingSession() {
    if (running_) {
        RecordingSummary ignored{};
        std::string ignoredErr;
        Stop(ignored, ignoredErr);
    }
}

bool RecordingSession::Start(
    const CliOptions& opts,
    const SelectedGpus& selectedGpus,
    const D3D11DeviceBundle& captureDevice,
    const D3D11DeviceBundle& encodeDevice,
    AmfRuntime& amfRuntime,
    const std::string& outputFilePath,
    std::string& errorOut) {
    if (running_) {
        errorOut = "RecordingSession is already running.";
        return false;
    }

    streaming_ = dualamd::IsStreaming(opts);
    saveLocalFile_ = !streaming_ || opts.alsoRecord || !opts.outputPath.empty();
    rawOnly_ = !streaming_ && opts.rawOnly;
    useMp4_ = saveLocalFile_ && !rawOnly_ && (ResolveOutputFormat(opts) == OutputFormat::Mp4);
    codec_ = opts.codec;
    outputPath_ = saveLocalFile_ ? outputFilePath : std::string{};
    outputDirWide_.clear();
    if (saveLocalFile_ && !outputPath_.empty()) {
        std::error_code ec;
        std::filesystem::path absPath = std::filesystem::absolute(Utf8ToWide(outputPath_), ec);
        outputDirWide_ = (!ec && absPath.has_parent_path()) ? absPath.parent_path().wstring() : L".";
    }
    lowSpaceWarned_ = false;
    autoStopTriggered_ = false;
    autoStopReason_.clear();
    audioActive_ = false;
    desktopAudioActive_ = false;
    micActive_ = false;
    micDeviceIndex_ = opts.micDeviceIndex;
    micGainDb_ = opts.micGainDb;
    muxerReady_.store(false, std::memory_order_release);
    rawWroteInitialHeaders_ = false;
    rawWriteFailed_.store(false, std::memory_order_release);
    rawBytesWritten_.store(0, std::memory_order_relaxed);
    frameQueue_.Reset();

    uint64_t initialFreeBytes = 0;
    const bool hasDiskInfo = saveLocalFile_ && QueryFreeDiskBytes(outputDirWide_, initialFreeBytes);
    if (hasDiskInfo && initialFreeBytes < kAutoStopMinFreeBytes) {
        errorOut = "Insufficient free disk space on output drive (< 250 MB free). Free up space before recording.";
        return false;
    }

    prevCapFrames_ = 0;
    prevEncFrames_ = 0;
    prevStreamBytes_ = 0;

    // 1. Initialize DXGI Desktop Duplication + BGRA->NV12 compute shader + 3-slot staging ring on RX 6400
    capture_ = std::make_unique<DesktopCapture>();
    DesktopCaptureConfig capCfg{};
    capCfg.outputIndex = selectedGpus.captureOutputIndex;
    capCfg.outWidth = opts.width;
    capCfg.outHeight = opts.height;
    capCfg.fps = opts.fps;
    capCfg.sessionStart100ns = 0;
    capCfg.scaleFilter = opts.scaleFilter;
    capCfg.enableDither = opts.enableDither;
    capCfg.captureCursor = opts.captureCursor;
    capCfg.useTestPattern = opts.testPattern;

    // Pre-allocate frame pool after DesktopCapture resolves native or scaled output dimensions.
    if (!capture_->Initialize(captureDevice, capCfg, &framePool_, &frameQueue_, errorOut)) {
        capture_.reset();
        return false;
    }

    const uint32_t outW = capture_->OutputWidth();
    const uint32_t outH = capture_->OutputHeight();
    // 16 frames at 4K (~199 MB) keeps RAM modest on 16 GB systems while preserving the full 12-frame queue.
    const size_t poolFrames = (outW >= 3840u || outH >= 2160u) ? 16u : 20u;
    framePool_.Initialize(poolFrames, outW, outH);

    // 2. Initialize Vega 8 AMF hardware encoder
    encoder_ = std::make_unique<AmfEncoder>();
    EncoderConfig encCfg{};
    encCfg.codec = opts.codec;
    encCfg.preset = opts.preset;
    encCfg.width = outW;
    encCfg.height = outH;
    encCfg.fps = opts.fps;
    encCfg.qp = opts.qp;
    encCfg.bitrateKbps = opts.bitrateKbps;
    encCfg.useCbr = opts.useCbr || streaming_;
    encCfg.isVegaEncodeGpu = selectedGpus.encodeInfo.isVega;

    auto onVideoPacket = [this](EncodedVideoPacket&& pkt) {
        if (rtmpPublisher_) {
            rtmpPublisher_->EnqueueVideo(pkt.data.data(), pkt.data.size(), pkt.pts100ns, pkt.isKeyFrame);
        }
        if (rawOnly_) {
            if (rawFile_ != nullptr && !pkt.data.empty()) {
                if (!rawWroteInitialHeaders_) {
                    CodecConfigData probeCfg{};
                    ExtractParameterSets(codec_, pkt.data.data(), pkt.data.size(), probeCfg);
                    if (!probeCfg.IsComplete(codec_) && encoder_ && !encoder_->ExtraData().empty()) {
                        const auto& ed = encoder_->ExtraData();
                        if (std::fwrite(ed.data(), 1, ed.size(), rawFile_) == ed.size()) {
                            rawBytesWritten_.fetch_add(ed.size(), std::memory_order_relaxed);
                        }
                    }
                    rawWroteInitialHeaders_ = true;
                }
                if (std::fwrite(pkt.data.data(), 1, pkt.data.size(), rawFile_) == pkt.data.size()) {
                    rawBytesWritten_.fetch_add(pkt.data.size(), std::memory_order_relaxed);
                } else {
                    rawWriteFailed_.store(true, std::memory_order_release);
                }
            }
        } else if (mp4Muxer_) {
            mp4Muxer_->WriteVideoPacket(pkt.data.data(), pkt.data.size(), pkt.pts100ns, pkt.isKeyFrame);
        } else if (mkvMuxer_) {
            mkvMuxer_->WriteVideoPacket(pkt.data.data(), pkt.data.size(), pkt.pts100ns, pkt.isKeyFrame);
        }
    };

    if (!encoder_->Initialize(
            amfRuntime,
            encodeDevice.device.Get(),
            encodeDevice.context.Get(),
            encCfg,
            &framePool_,
            &frameQueue_,
            std::move(onVideoPacket),
            errorOut)) {
        encoder_.reset();
        capture_.reset();
        return false;
    }

    // Anchor session A/V epoch AFTER shader/AMF initialization so Frame 0 and Audio 0 both start at t=0.
    sessionStart100ns_ = clock_.Now100ns();
    lastTelemetry100ns_ = sessionStart100ns_;

    // 3. Connect live RTMP/RTMPS stream (if streaming) & open optional local container (.mkv/.mp4/raw)
    const std::string writingApp = "DualAMDRec 2.4.1 (" +
                                   WideToUtf8(captureDevice.info.description) + " DXGI + " +
                                   WideToUtf8(encodeDevice.info.description) + " AMF)";

    auto stopAudioInputs = [&]() {
        muxerReady_.store(false, std::memory_order_release);
        if (mic_) {
            mic_->Stop();
            mic_.reset();
        }
        if (audio_) {
            audio_->Stop();
            audio_.reset();
        }
        audioMixer_.SetDesktopActive(false);
        audioMixer_.SetMicActive(false);
        audioMixer_.Stop();
        desktopAudioActive_ = false;
        micActive_ = false;
        audioActive_ = false;
    };

    auto startAudioInputs = [&](bool wantDesktop, bool wantMic, AudioMixer::OutputCallback outCb) {
        if (wantDesktop) {
            audio_ = std::make_unique<WasapiLoopbackCapture>();
            std::string audioErr;
            auto onDesktopFloat = [this](const float* frames, size_t count) {
                audioMixer_.PushDesktopFloat(frames, count);
            };
            if (audio_->Start(opts.audioDeviceIndex, std::move(onDesktopFloat), audioErr)) {
                desktopAudioActive_ = true;
            } else {
                LogWarn("WASAPI desktop loopback unavailable (" + audioErr + "); continuing without desktop audio.");
                audio_.reset();
                desktopAudioActive_ = false;
            }
        }

        if (wantMic) {
            mic_ = std::make_unique<WasapiMicCapture>();
            std::string micErr;
            auto onMicFloat = [this](const float* frames, size_t count, int64_t) {
                audioMixer_.PushMicFloat(frames, count);
            };
            if (mic_->Start(sessionStart100ns_, opts.micDeviceIndex, std::move(onMicFloat), micErr)) {
                micActive_ = true;
            } else {
                LogWarn("WASAPI microphone unavailable (" + micErr + "); continuing without microphone.");
                mic_.reset();
                micActive_ = false;
            }
        }

        audioActive_ = desktopAudioActive_ || micActive_;
        if (audioActive_) {
            std::string mixErr;
            if (!audioMixer_.Start(sessionStart100ns_, std::move(outCb), opts.micGainDb, opts.micStartMuted, mixErr)) {
                LogWarn("AudioMixer failed to start (" + mixErr + "); disabling audio.");
                stopAudioInputs();
                return;
            }
            audioMixer_.SetDesktopActive(desktopAudioActive_);
            audioMixer_.SetMicActive(micActive_);
        }
    };

    if (rawOnly_) {
        const std::wstring wideOut = Utf8ToWide(outputPath_);
        if (_wfopen_s(&rawFile_, wideOut.c_str(), L"wb") != 0 || rawFile_ == nullptr) {
            errorOut = "Failed to open raw output file: " + outputPath_;
            encoder_.reset();
            capture_.reset();
            return false;
        }
        setvbuf(rawFile_, nullptr, _IOFBF, 256 * 1024);
    } else {
        const bool wantDesktop = !opts.noAudio;
        const bool wantMic = opts.enableMic;
        const bool wantAnyAudio = wantDesktop || wantMic;
        const bool needAac = wantAnyAudio && (streaming_ || useMp4_);

        if (needAac) {
            aacEncoder_ = std::make_unique<AacEncoder>();
            std::string aacErr;
            if (!aacEncoder_->Initialize(AacEncoder::kDefaultBitrateBps, aacErr)) {
                LogWarn("Windows AAC-LC encoder unavailable (" + aacErr + "); continuing without AAC audio.");
                aacEncoder_.reset();
            }
        }

        // Connect RTMP/RTMPS BEFORE anchoring sessionStart100ns_ and opening local files so handshake
        // failures abort cleanly without creating empty files and A/V timestamps start cleanly at t=0.
        if (streaming_) {
            RtmpPublisherConfig rtmpCfg{};
            rtmpCfg.serverUrl = opts.streamUrl;
            rtmpCfg.streamKey = opts.streamKey;
            rtmpCfg.codec = opts.codec;
            rtmpCfg.width = outW;
            rtmpCfg.height = outH;
            rtmpCfg.fps = opts.fps;
            rtmpCfg.videoBitrateKbps = opts.bitrateKbps.value_or(8000u);
            rtmpCfg.hasAudio = (aacEncoder_ != nullptr);
            rtmpCfg.audioSampleRate = AacEncoder::kSampleRate;
            rtmpCfg.audioChannels = AacEncoder::kChannels;
            rtmpCfg.audioBitrateBps = aacEncoder_ ? aacEncoder_->BitrateBps() : AacEncoder::kDefaultBitrateBps;
            if (aacEncoder_) {
                rtmpCfg.audioSpecificConfig = aacEncoder_->AudioSpecificConfig();
            }
            rtmpCfg.initialExtraData = encoder_->ExtraData();
            rtmpCfg.encoderName = writingApp;

            rtmpPublisher_ = std::make_unique<RtmpPublisher>();
            LogInfo("Connecting to live ingest server...");
            if (!rtmpPublisher_->Start(rtmpCfg, errorOut)) {
                rtmpPublisher_.reset();
                if (aacEncoder_) { aacEncoder_->Shutdown(); aacEncoder_.reset(); }
                encoder_.reset();
                capture_.reset();
                return false;
            }

            // Re-anchor A/V epoch right after RTMP handshake succeeds.
            sessionStart100ns_ = clock_.Now100ns();
            lastTelemetry100ns_ = sessionStart100ns_;
        }

        const bool localUsesMkv = saveLocalFile_ && !useMp4_;
        const bool localUsesMp4 = saveLocalFile_ && useMp4_;

        if (wantAnyAudio && (aacEncoder_ != nullptr || localUsesMkv)) {
            startAudioInputs(wantDesktop, wantMic, [this](const uint8_t* pcm, size_t bytes, int64_t pts100ns) {
                if (!muxerReady_.load(std::memory_order_acquire)) {
                    return;
                }
                if (mkvMuxer_) {
                    mkvMuxer_->WriteAudioPacket(pcm, bytes, pts100ns);
                }
                if (aacEncoder_ && (rtmpPublisher_ || mp4Muxer_)) {
                    aacEncoder_->EncodePcm(
                        pcm,
                        bytes,
                        pts100ns,
                        [this](const uint8_t* aac, size_t aacBytes, int64_t aacPts100ns) {
                            if (rtmpPublisher_) {
                                rtmpPublisher_->EnqueueAudio(aac, aacBytes, aacPts100ns);
                            }
                            if (mp4Muxer_) {
                                mp4Muxer_->WriteAudioPacket(aac, aacBytes, aacPts100ns);
                            }
                        });
                }
            });
            if (!audioActive_ && aacEncoder_) {
                aacEncoder_->Shutdown();
                aacEncoder_.reset();
            }
        }

        if (localUsesMp4) {
            mp4Muxer_ = std::make_unique<Mp4Muxer>();
            Mp4MuxerConfig mp4Cfg{};
            mp4Cfg.filePath = outputPath_;
            mp4Cfg.codec = opts.codec;
            mp4Cfg.width = outW;
            mp4Cfg.height = outH;
            mp4Cfg.fps = opts.fps;
            mp4Cfg.hasAudio = audioActive_ && (aacEncoder_ != nullptr);
            mp4Cfg.audioSampleRate = AacEncoder::kSampleRate;
            mp4Cfg.audioChannels = AacEncoder::kChannels;
            mp4Cfg.audioBitrateBps = aacEncoder_ ? aacEncoder_->BitrateBps() : AacEncoder::kDefaultBitrateBps;
            if (aacEncoder_) {
                mp4Cfg.audioSpecificConfig = aacEncoder_->AudioSpecificConfig();
            }
            mp4Cfg.initialExtraData = encoder_->ExtraData();
            mp4Cfg.writingApp = writingApp;

            if (!mp4Muxer_->Open(mp4Cfg, errorOut)) {
                stopAudioInputs();
                if (rtmpPublisher_) { rtmpPublisher_->Stop(); rtmpPublisher_.reset(); }
                if (aacEncoder_) { aacEncoder_->Shutdown(); aacEncoder_.reset(); }
                mp4Muxer_.reset();
                encoder_.reset();
                capture_.reset();
                return false;
            }
        } else if (localUsesMkv) {
            mkvMuxer_ = std::make_unique<MkvMuxer>();
            MkvMuxerConfig mkvCfg{};
            mkvCfg.filePath = outputPath_;
            mkvCfg.codec = opts.codec;
            mkvCfg.width = outW;
            mkvCfg.height = outH;
            mkvCfg.fps = opts.fps;
            mkvCfg.hasAudio = audioActive_;
            mkvCfg.audioSampleRate = WasapiLoopbackCapture::kTargetSampleRate;
            mkvCfg.audioChannels = WasapiLoopbackCapture::kTargetChannels;
            mkvCfg.audioBitsPerSample = WasapiLoopbackCapture::kTargetBitsPerSample;
            mkvCfg.initialExtraData = encoder_->ExtraData();
            mkvCfg.writingApp = writingApp;

            if (!mkvMuxer_->Open(mkvCfg, errorOut)) {
                stopAudioInputs();
                if (rtmpPublisher_) { rtmpPublisher_->Stop(); rtmpPublisher_.reset(); }
                if (aacEncoder_) { aacEncoder_->Shutdown(); aacEncoder_.reset(); }
                mkvMuxer_.reset();
                encoder_.reset();
                capture_.reset();
                return false;
            }
        }
        muxerReady_.store(true, std::memory_order_release);
    }

    // 4. Launch async encode threads, then start paced capture on capture GPU
    if (!encoder_->Start(errorOut)) {
        stopAudioInputs();
        if (rtmpPublisher_) { rtmpPublisher_->Stop(); rtmpPublisher_.reset(); }
        if (aacEncoder_) { aacEncoder_->Shutdown(); aacEncoder_.reset(); }
        if (mp4Muxer_) { std::string ig; mp4Muxer_->Finalize(ig); mp4Muxer_.reset(); }
        if (mkvMuxer_) { std::string ig; mkvMuxer_->Finalize(ig); mkvMuxer_.reset(); }
        if (rawFile_ != nullptr) { std::fclose(rawFile_); rawFile_ = nullptr; }
        encoder_.reset();
        capture_.reset();
        return false;
    }

    if (!capture_->Start(sessionStart100ns_, errorOut)) {
        encoder_->WaitAndShutdown();
        stopAudioInputs();
        if (rtmpPublisher_) { rtmpPublisher_->Stop(); rtmpPublisher_.reset(); }
        if (aacEncoder_) { aacEncoder_->Shutdown(); aacEncoder_.reset(); }
        if (mp4Muxer_) { std::string ig; mp4Muxer_->Finalize(ig); mp4Muxer_.reset(); }
        if (mkvMuxer_) { std::string ig; mkvMuxer_->Finalize(ig); mkvMuxer_.reset(); }
        if (rawFile_ != nullptr) { std::fclose(rawFile_); rawFile_ = nullptr; }
        encoder_.reset();
        capture_.reset();
        return false;
    }

    running_ = true;
    lastTelemetry100ns_ = clock_.Now100ns();

    std::ostringstream banner;
    if (streaming_) {
        banner << "LIVE STREAM STARTED -> " << (rtmpPublisher_ ? rtmpPublisher_->MaskedEndpoint() : opts.streamUrl) << "\n";
        if (saveLocalFile_) {
            banner << "  Local:   Simultaneous save -> " << outputPath_ << "\n";
        }
    } else {
        banner << "Recording started -> " << outputPath_ << "\n";
    }
    banner << "  Capture: " << capture_->SourceWidth() << "x" << capture_->SourceHeight()
           << " -> NV12 " << outW << "x" << outH << " @ " << opts.fps << " fps"
           << ((capture_->SourceWidth() != outW || capture_->SourceHeight() != outH)
                   ? (std::string(" [") + FilterName(opts.scaleFilter) + "]")
                   : " [1:1 exact]")
           << (opts.enableDither ? " [dither]" : "")
           << (opts.captureCursor && !opts.testPattern ? " [cursor]" : "")
           << " (" << WideToUtf8(captureDevice.info.description) << ")\n"
           << "  Encode:  " << CodecName(opts.codec) << " [" << PresetName(opts.preset) << "] ";
    if (opts.bitrateKbps.has_value()) {
        if (encCfg.useCbr) {
            banner << "CBR " << *opts.bitrateKbps << " kbps (YouTube/RTMP steady rate)";
        } else {
            banner << "VBR " << *opts.bitrateKbps << " kbps + VBAQ";
        }
    } else {
        banner << "CQP " << opts.qp << " (I=" << std::max<int32_t>(0, opts.qp - 2) << "/P=" << opts.qp << ", 2-ref)";
    }
    banner << " (" << WideToUtf8(encodeDevice.info.description) << ", "
           << encoder_->UploadPathName()
           << (encoder_->VcnClockBoostActive() ? ", VCN 959MHz Boost" : "") << ")\n"
           << "  Format:  ";
    if (streaming_) {
        banner << (opts.codec == VideoCodec::HEVC ? "Enhanced RTMP (hvc1 HEVC + 192 kbps AAC-LC)"
                                                  : "Standard RTMP (avc1 H.264 + 192 kbps AAC-LC)");
        if (saveLocalFile_) {
            banner << (useMp4_ ? " + Local MP4" : " + Local Crash-Safe MKV");
        }
    } else {
        banner << (rawOnly_ ? "Raw Annex-B" : (useMp4_ ? "MP4 (ISO BMFF 64-bit, hvc1/avc1 + AAC-LC)" : "MKV (Crash-Safe Matroska, 0.1ms)"));
    }
    banner << "\n  Audio:   ";
    if (rawOnly_) {
        banner << "disabled (--raw-only)";
    } else if (desktopAudioActive_) {
        banner << ((useMp4_ || streaming_) ? "Desktop + Discord 48kHz 192kbps AAC-LC Stereo ["
                                           : "Desktop + Discord 48kHz 16-bit PCM Stereo [")
               << audio_->DeviceName() << "]";
    } else if (micActive_) {
        banner << ((useMp4_ || streaming_) ? "Mic-Only 48kHz 192kbps AAC-LC Stereo"
                                           : "Mic-Only 48kHz 16-bit PCM Stereo");
    } else {
        banner << "disabled";
    }
    if (!rawOnly_) {
        banner << "\n  Mic:     ";
        if (micActive_ && mic_) {
            banner << (audioMixer_.IsMicMuted() ? "MUTED" : "LIVE")
                   << " [" << mic_->DeviceName() << "] ("
                   << std::showpos << std::fixed << std::setprecision(1) << micGainDb_ << std::noshowpos
                   << " dB, press F10 to " << (audioMixer_.IsMicMuted() ? "unmute" : "mute") << ")";
        } else if (desktopAudioActive_) {
            banner << "OFF (press F10 anytime to enable live)";
        } else {
            banner << "disabled";
        }
    }
    if (hasDiskInfo) {
        const double freeGb = static_cast<double>(initialFreeBytes) / (1024.0 * 1024.0 * 1024.0);
        banner << "\n  Storage: " << std::fixed << std::setprecision(2) << freeGb
               << " GB free on output drive (auto-finalizes cleanly below 250 MB)";
    }
    LogInfo(banner.str());
    if (hasDiskInfo && initialFreeBytes < (2ULL * 1024ULL * 1024ULL * 1024ULL)) {
        LogWarn("Output drive has less than 2.0 GB free! Recording will auto-finalize cleanly at 250 MB free.");
    }
    return true;
}

bool RecordingSession::AutoStopRequested(std::string& reasonOut) const {
    if (!autoStopTriggered_) {
        return false;
    }
    reasonOut = autoStopReason_;
    return true;
}

double RecordingSession::ElapsedSeconds() const {
    if (!running_) return 0.0;
    return static_cast<double>(clock_.Now100ns() - sessionStart100ns_) / 10'000'000.0;
}

bool RecordingSession::ToggleMic(std::string& statusMsgOut) {
    if (!running_) {
        statusMsgOut = "No active recording session.";
        return false;
    }
    if (rawOnly_) {
        statusMsgOut = "Microphone unavailable in --raw-only mode.";
        return false;
    }

    if (mic_ && mic_->IsRunning()) {
        const bool nowMuted = audioMixer_.ToggleMicMuted();
        if (nowMuted) {
            statusMsgOut = "Microphone: MUTED [" + mic_->DeviceName() + "] (press F10 to unmute)";
        } else {
            statusMsgOut = "Microphone: LIVE [" + mic_->DeviceName() + "] (press F10 to mute)";
        }
        return true;
    }

    if (!desktopAudioActive_) {
        statusMsgOut = "Cannot enable microphone on a video-only recording (--no-audio). Start with --mic or remove --no-audio.";
        return false;
    }

    // Hot-enable microphone mid-recording into the active desktop audio mix.
    auto newMic = std::make_unique<WasapiMicCapture>();
    std::string micErr;
    auto onMicFloat = [this](const float* frames, size_t count, int64_t) {
        audioMixer_.PushMicFloat(frames, count);
    };
    if (!newMic->Start(sessionStart100ns_, micDeviceIndex_, std::move(onMicFloat), micErr)) {
        statusMsgOut = "Could not enable microphone: " + micErr;
        return false;
    }

    mic_ = std::move(newMic);
    audioMixer_.SetMicMuted(false);
    audioMixer_.SetMicActive(true);
    micActive_ = true;
    statusMsgOut = "Microphone: LIVE [" + mic_->DeviceName() + "] (hot-enabled; press F10 to mute)";
    return true;
}

void RecordingSession::PollTelemetry() {
    if (!running_ || !capture_ || !encoder_) {
        return;
    }

    const int64_t now100ns = clock_.Now100ns();
    const int64_t dt100ns = now100ns - lastTelemetry100ns_;
    if (dt100ns < 20'000'000LL) { // 2.0 seconds
        return;
    }

    const double dtSec = static_cast<double>(dt100ns) / 10'000'000.0;
    const auto capStats = capture_->GetStats();
    const auto encStats = encoder_->GetStats();

    const double capFps = static_cast<double>(capStats.capturedFrames - prevCapFrames_) / dtSec;
    const double encFps = static_cast<double>(encStats.encodedFrames - prevEncFrames_) / dtSec;
    const uint64_t outBytes = rawOnly_
        ? rawBytesWritten_.load(std::memory_order_relaxed)
        : (mp4Muxer_ ? mp4Muxer_->BytesWritten()
                     : (mkvMuxer_ ? mkvMuxer_->BytesWritten() : 0));
    const double outMb = static_cast<double>(outBytes) / (1024.0 * 1024.0);

    std::ostringstream line;
    const auto audioTel = audioActive_ ? audioMixer_.GetTelemetry() : AudioMixerTelemetry{};
    auto fmtLevel = [](int32_t dbfs) -> std::string {
        if (dbfs <= -70) return "--";
        return std::to_string(dbfs) + "dB";
    };

    if (streaming_ && rtmpPublisher_) {
        const auto rtmpStats = rtmpPublisher_->GetStats();
        const double upKbps = (static_cast<double>(rtmpStats.bytesSent - prevStreamBytes_) * 8.0) / (dtSec * 1000.0);
        prevStreamBytes_ = rtmpStats.bytesSent;

        line << "\r" << (rtmpStats.reconnecting ? "RECONN" : (rtmpStats.connected ? "LIVE  " : "WAIT  "))
             << " | Cap:" << std::fixed << std::setprecision(1) << capFps
             << " | Enc:" << std::setprecision(1) << encFps
             << " | Drop:" << capStats.droppedFrames
             << " | Up:" << std::setprecision(0) << upKbps << "k"
             << " | ND:" << rtmpStats.droppedVideoPackets;
        if (saveLocalFile_) {
            line << " | File:" << std::setprecision(1) << outMb << "MB";
        }
        if (desktopAudioActive_) {
            line << " | D:" << fmtLevel(audioTel.desktopPeakDbfs);
        }
        if (micActive_) {
            line << " | M:" << (audioMixer_.IsMicMuted() ? "MUTE" : fmtLevel(audioTel.micPeakDbfs));
        }
        line << "    ";
    } else {
        line << "\rCap FPS: " << std::fixed << std::setprecision(1) << capFps
             << " | Enc FPS: " << std::setprecision(1) << encFps
             << " | Dropped: " << capStats.droppedFrames
             << " | Copy+Map: " << std::setprecision(2) << capStats.avgCopyMapMs << " ms"
             << " | Output: " << std::setprecision(2) << outMb << " MB";
        if (micActive_) {
            line << " | Mic: " << (audioMixer_.IsMicMuted() ? "MUTE" : fmtLevel(audioTel.micPeakDbfs));
        }
        line << "      ";
    }
    std::cout << line.str() << std::flush;

    lastTelemetry100ns_ = now100ns;
    prevCapFrames_ = capStats.capturedFrames;
    prevEncFrames_ = encStats.encodedFrames;

    // Live health & low-disk-space protection so recordings always finalize with a valid seek index.
    if (!autoStopTriggered_) {
        if ((mp4Muxer_ && mp4Muxer_->HasWriteError()) ||
            (mkvMuxer_ && mkvMuxer_->HasWriteError()) ||
            rawWriteFailed_.load(std::memory_order_acquire)) {
            autoStopTriggered_ = true;
            autoStopReason_ = "Disk write failed (drive full or I/O error) — finalizing cleanly to preserve footage.";
        } else if (encoder_ && encoder_->HasError()) {
            autoStopTriggered_ = true;
            autoStopReason_ = "AMF hardware encoder reported an error — finalizing session cleanly.";
        } else if (saveLocalFile_) {
            uint64_t freeBytes = 0;
            if (QueryFreeDiskBytes(outputDirWide_, freeBytes)) {
                if (freeBytes < kAutoStopMinFreeBytes) {
                    autoStopTriggered_ = true;
                    autoStopReason_ = "Output drive reached < 250 MB free — auto-stopping cleanly so container index is saved.";
                } else if (!lowSpaceWarned_ && freeBytes < kWarnLowFreeBytes) {
                    lowSpaceWarned_ = true;
                    std::cout << "\n";
                    LogWarn("Output drive is below 1.0 GB free! DualAMDRec will auto-finalize cleanly at 250 MB.");
                }
            }
        }
    }
}

bool RecordingSession::Stop(RecordingSummary& outSummary, std::string& errorOut) {
    if (!running_) {
        return true;
    }

    const double elapsed = ElapsedSeconds();
    std::cout << "\n";
    LogInfo(streaming_ ? "Stopping live stream and draining AMF hardware encoder..."
                       : "Stopping recording and draining AMF hardware encoder...");

    // 1. Stop capture first (flushes remaining in-flight staging slots and closes SPSC queue)
    CaptureStatsSnapshot capStats{};
    if (capture_) {
        capture_->Stop();
        capStats = capture_->GetStats();
    }

    // 2. Drain AMF encoder submit & output threads until AMF_EOF
    EncoderStatsSnapshot encStats{};
    if (encoder_) {
        encoder_->WaitAndShutdown();
        encStats = encoder_->GetStats();
    }

    // 3. Stop WASAPI mic & desktop loopback capture, stop master-clock mixer, flush AAC encoder
    uint64_t micFrames = 0;
    if (mic_) {
        mic_->Stop();
        micFrames = mic_->CapturedFrames();
        mic_.reset();
    }
    if (audio_) {
        audio_->Stop();
        audio_.reset();
    }
    audioMixer_.SetDesktopActive(false);
    audioMixer_.SetMicActive(false);
    audioMixer_.Stop();
    const uint64_t audioFrames = audioMixer_.EmittedFrames();
    muxerReady_.store(false, std::memory_order_release);
    desktopAudioActive_ = false;
    micActive_ = false;
    audioActive_ = false;

    if (aacEncoder_) {
        if (rtmpPublisher_ || mp4Muxer_) {
            aacEncoder_->Flush([this](const uint8_t* aac, size_t aacBytes, int64_t aacPts100ns) {
                if (rtmpPublisher_) {
                    rtmpPublisher_->EnqueueAudio(aac, aacBytes, aacPts100ns);
                }
                if (mp4Muxer_) {
                    mp4Muxer_->WriteAudioPacket(aac, aacBytes, aacPts100ns);
                }
            });
        }
        aacEncoder_->Shutdown();
        aacEncoder_.reset();
    }

    // 4. Gracefully disconnect live RTMP/RTMPS stream (if streaming)
    RtmpStatsSnapshot rtmpStats{};
    std::string streamMasked;
    const bool wasStreaming = streaming_;
    if (rtmpPublisher_) {
        streamMasked = rtmpPublisher_->MaskedEndpoint();
        rtmpPublisher_->Stop();
        rtmpStats = rtmpPublisher_->GetStats();
        rtmpPublisher_.reset();
    }

    // 5. Finalize local output file (if enabled)
    bool ok = true;
    uint64_t finalBytes = 0;
    if (rawOnly_) {
        if (rawFile_ != nullptr) {
            std::fflush(rawFile_);
            std::fclose(rawFile_);
            rawFile_ = nullptr;
        }
        finalBytes = rawBytesWritten_.load(std::memory_order_relaxed);
    } else if (mp4Muxer_) {
        ok = mp4Muxer_->Finalize(errorOut);
        finalBytes = mp4Muxer_->BytesWritten();
        mp4Muxer_.reset();
    } else if (mkvMuxer_) {
        ok = mkvMuxer_->Finalize(errorOut);
        finalBytes = mkvMuxer_->BytesWritten();
        mkvMuxer_.reset();
    }

    encoder_.reset();
    capture_.reset();
    framePool_.Clear();
    running_ = false;
    streaming_ = false;
    saveLocalFile_ = true;

    outSummary.outputPath = outputPath_;
    outSummary.elapsedSeconds = elapsed;
    outSummary.capturedFrames = capStats.capturedFrames;
    outSummary.uniqueFrames = capStats.uniqueFrames;
    outSummary.encodedFrames = encStats.encodedFrames;
    outSummary.droppedFrames = capStats.droppedFrames;
    outSummary.accessLostRecoveries = capStats.accessLostRecoveries;
    outSummary.audioFrames = audioFrames;
    outSummary.micFrames = micFrames;
    outSummary.avgCopyMapMs = capStats.avgCopyMapMs;
    outSummary.outputBytes = finalBytes;
    outSummary.streamed = wasStreaming;
    outSummary.streamEndpointMasked = streamMasked;
    outSummary.streamBytesSent = rtmpStats.bytesSent;
    outSummary.streamDroppedVideo = rtmpStats.droppedVideoPackets;
    outSummary.streamReconnects = rtmpStats.reconnectCount;
    return ok;
}

} // namespace dualamd
