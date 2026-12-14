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

    rawOnly_ = opts.rawOnly;
    useMp4_ = !opts.rawOnly && (ResolveOutputFormat(opts) == OutputFormat::Mp4);
    codec_ = opts.codec;
    outputPath_ = outputFilePath;
    {
        std::error_code ec;
        std::filesystem::path absPath = std::filesystem::absolute(Utf8ToWide(outputFilePath), ec);
        outputDirWide_ = (!ec && absPath.has_parent_path()) ? absPath.parent_path().wstring() : L".";
    }
    lowSpaceWarned_ = false;
    autoStopTriggered_ = false;
    autoStopReason_.clear();
    audioActive_ = false;
    rawWroteInitialHeaders_ = false;
    rawWriteFailed_.store(false, std::memory_order_release);
    rawBytesWritten_.store(0, std::memory_order_relaxed);
    frameQueue_.Reset();

    uint64_t initialFreeBytes = 0;
    const bool hasDiskInfo = QueryFreeDiskBytes(outputDirWide_, initialFreeBytes);
    if (hasDiskInfo && initialFreeBytes < kAutoStopMinFreeBytes) {
        errorOut = "Insufficient free disk space on output drive (< 250 MB free). Free up space before recording.";
        return false;
    }

    prevCapFrames_ = 0;
    prevEncFrames_ = 0;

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
    encCfg.isVegaEncodeGpu = selectedGpus.encodeInfo.isVega;

    auto onVideoPacket = [this](EncodedVideoPacket&& pkt) {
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

    // 3. Open output container (raw Annex-B stream, MP4 + AAC-LC, OR crash-safe Matroska .mkv)
    const std::string writingApp = "DualAMDRec 2.3.0 (" +
                                   WideToUtf8(captureDevice.info.description) + " DXGI + " +
                                   WideToUtf8(encodeDevice.info.description) + " AMF)";

    if (rawOnly_) {
        const std::wstring wideOut = Utf8ToWide(outputPath_);
        if (_wfopen_s(&rawFile_, wideOut.c_str(), L"wb") != 0 || rawFile_ == nullptr) {
            errorOut = "Failed to open raw output file: " + outputPath_;
            encoder_.reset();
            capture_.reset();
            return false;
        }
        setvbuf(rawFile_, nullptr, _IOFBF, 256 * 1024);
    } else if (useMp4_) {
        bool wantAudio = !opts.noAudio;
        if (wantAudio) {
            aacEncoder_ = std::make_unique<AacEncoder>();
            std::string aacErr;
            if (!aacEncoder_->Initialize(AacEncoder::kDefaultBitrateBps, aacErr)) {
                LogWarn("Windows AAC-LC encoder unavailable (" + aacErr + "); continuing MP4 video-only.");
                aacEncoder_.reset();
                wantAudio = false;
            }
        }

        mp4Muxer_ = std::make_unique<Mp4Muxer>();
        Mp4MuxerConfig mp4Cfg{};
        mp4Cfg.filePath = outputPath_;
        mp4Cfg.codec = opts.codec;
        mp4Cfg.width = outW;
        mp4Cfg.height = outH;
        mp4Cfg.fps = opts.fps;
        mp4Cfg.hasAudio = wantAudio;
        mp4Cfg.audioSampleRate = AacEncoder::kSampleRate;
        mp4Cfg.audioChannels = AacEncoder::kChannels;
        mp4Cfg.audioBitrateBps = aacEncoder_ ? aacEncoder_->BitrateBps() : AacEncoder::kDefaultBitrateBps;
        if (aacEncoder_) {
            mp4Cfg.audioSpecificConfig = aacEncoder_->AudioSpecificConfig();
        }
        mp4Cfg.initialExtraData = encoder_->ExtraData();
        mp4Cfg.writingApp = writingApp;

        if (!mp4Muxer_->Open(mp4Cfg, errorOut)) {
            if (aacEncoder_) { aacEncoder_->Shutdown(); aacEncoder_.reset(); }
            mp4Muxer_.reset();
            encoder_.reset();
            capture_.reset();
            return false;
        }

        if (wantAudio && aacEncoder_) {
            audio_ = std::make_unique<WasapiLoopbackCapture>();
            std::string audioErr;
            auto onAudioPacket = [this](const uint8_t* pcm, size_t bytes, int64_t pts100ns) {
                if (aacEncoder_ && mp4Muxer_) {
                    aacEncoder_->EncodePcm(
                        pcm,
                        bytes,
                        pts100ns,
                        [this](const uint8_t* aac, size_t aacBytes, int64_t aacPts100ns) {
                            if (mp4Muxer_) {
                                mp4Muxer_->WriteAudioPacket(aac, aacBytes, aacPts100ns);
                            }
                        });
                }
            };
            if (audio_->Start(sessionStart100ns_, std::move(onAudioPacket), audioErr)) {
                audioActive_ = true;
            } else {
                LogWarn("WASAPI loopback unavailable (" + audioErr + "); continuing MP4 video-only.");
                audio_.reset();
                aacEncoder_->Shutdown();
                aacEncoder_.reset();
                audioActive_ = false;
            }
        }
    } else {
        // Start WASAPI loopback capture (if enabled) before finalizing track layout in MKV headers.
        bool wantAudio = !opts.noAudio;
        if (wantAudio) {
            audio_ = std::make_unique<WasapiLoopbackCapture>();
            std::string audioErr;
            auto onAudioPacket = [this](const uint8_t* pcm, size_t bytes, int64_t pts100ns) {
                if (mkvMuxer_) {
                    mkvMuxer_->WriteAudioPacket(pcm, bytes, pts100ns);
                }
            };
            if (audio_->Start(sessionStart100ns_, std::move(onAudioPacket), audioErr)) {
                audioActive_ = true;
            } else {
                LogWarn("WASAPI loopback unavailable (" + audioErr + "); continuing video-only.");
                audio_.reset();
                audioActive_ = false;
            }
        }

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
            if (audio_) {
                audio_->Stop();
                audio_.reset();
            }
            mkvMuxer_.reset();
            encoder_.reset();
            capture_.reset();
            return false;
        }
    }

    // 4. Launch async encode threads, then start paced capture on capture GPU
    if (!encoder_->Start(errorOut)) {
        if (audio_) { audio_->Stop(); audio_.reset(); }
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
        if (audio_) { audio_->Stop(); audio_.reset(); }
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
    banner << "Recording started -> " << outputPath_ << "\n"
           << "  Capture: " << capture_->SourceWidth() << "x" << capture_->SourceHeight()
           << " -> NV12 " << outW << "x" << outH << " @ " << opts.fps << " fps"
           << ((capture_->SourceWidth() != outW || capture_->SourceHeight() != outH)
                   ? (std::string(" [") + FilterName(opts.scaleFilter) + "]")
                   : " [1:1 exact]")
           << (opts.enableDither ? " [dither]" : "")
           << (opts.captureCursor && !opts.testPattern ? " [cursor]" : "")
           << " (" << WideToUtf8(captureDevice.info.description) << ")\n"
           << "  Encode:  " << CodecName(opts.codec) << " [" << PresetName(opts.preset) << "] ";
    if (opts.bitrateKbps.has_value()) {
        banner << "VBR " << *opts.bitrateKbps << " kbps + VBAQ";
    } else {
        banner << "CQP " << opts.qp << " (I=" << std::max<int32_t>(0, opts.qp - 2) << "/P=" << opts.qp << ", 2-ref)";
    }
    banner << " (" << WideToUtf8(encodeDevice.info.description) << ", "
           << encoder_->UploadPathName()
           << (encoder_->VcnClockBoostActive() ? ", VCN 959MHz Boost" : "") << ")\n"
           << "  Format:  " << (rawOnly_ ? "Raw Annex-B" : (useMp4_ ? "MP4 (ISO BMFF 64-bit, hvc1/avc1 + AAC-LC)" : "MKV (Crash-Safe Matroska, 0.1ms)")) << "\n"
           << "  Audio:   "
           << (rawOnly_ ? "disabled (--raw-only)"
                        : (audioActive_
                               ? ((useMp4_ ? "WASAPI Loopback 48kHz 192kbps AAC-LC Stereo ["
                                           : "WASAPI Loopback 48kHz 16-bit PCM Stereo [") +
                                  audio_->DeviceName() + "]")
                               : "disabled"));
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
    line << "\rCap FPS: " << std::fixed << std::setprecision(1) << capFps
         << " | Enc FPS: " << std::setprecision(1) << encFps
         << " | Dropped: " << capStats.droppedFrames
         << " | Copy+Map: " << std::setprecision(2) << capStats.avgCopyMapMs << " ms"
         << " | Output: " << std::setprecision(2) << outMb << " MB      ";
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
            autoStopReason_ = "AMF hardware encoder reported an error — finalizing recording cleanly.";
        } else {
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
    LogInfo("Stopping recording and draining AMF hardware encoder...");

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

    // 3. Stop WASAPI loopback capture and drain AAC encoder (if MP4)
    uint64_t audioFrames = 0;
    if (audio_) {
        audio_->Stop();
        audioFrames = audio_->CapturedFrames();
        audio_.reset();
    }
    if (aacEncoder_) {
        if (mp4Muxer_) {
            aacEncoder_->Flush([this](const uint8_t* aac, size_t aacBytes, int64_t aacPts100ns) {
                if (mp4Muxer_) {
                    mp4Muxer_->WriteAudioPacket(aac, aacBytes, aacPts100ns);
                }
            });
        }
        aacEncoder_->Shutdown();
        aacEncoder_.reset();
    }

    // 4. Finalize output file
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

    outSummary.outputPath = outputPath_;
    outSummary.elapsedSeconds = elapsed;
    outSummary.capturedFrames = capStats.capturedFrames;
    outSummary.uniqueFrames = capStats.uniqueFrames;
    outSummary.encodedFrames = encStats.encodedFrames;
    outSummary.droppedFrames = capStats.droppedFrames;
    outSummary.accessLostRecoveries = capStats.accessLostRecoveries;
    outSummary.audioFrames = audioFrames;
    outSummary.avgCopyMapMs = capStats.avgCopyMapMs;
    outSummary.outputBytes = finalBytes;
    return ok;
}

} // namespace dualamd
