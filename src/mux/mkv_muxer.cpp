#include "mux/mkv_muxer.hpp"
#include "common/hr_util.hpp"

#include <algorithm>
#include <cstring>

namespace dualamd {

namespace {

// EBML / Matroska Element IDs
constexpr uint32_t kIdEbml = 0x1A45DFA3;
constexpr uint32_t kIdEbmlVersion = 0x4286;
constexpr uint32_t kIdEbmlReadVersion = 0x42F7;
constexpr uint32_t kIdEbmlMaxIdLength = 0x42F2;
constexpr uint32_t kIdEbmlMaxSizeLength = 0x42F3;
constexpr uint32_t kIdDocType = 0x4282;
constexpr uint32_t kIdDocTypeVersion = 0x4287;
constexpr uint32_t kIdDocTypeReadVersion = 0x4285;

constexpr uint32_t kIdVoid = 0xEC;

constexpr uint32_t kIdSegment = 0x18538067;
constexpr uint32_t kIdSeekHead = 0x114D9B74;
constexpr uint32_t kIdSeek = 0x4DBB;
constexpr uint32_t kIdSeekId = 0x53AB;
constexpr uint32_t kIdSeekPosition = 0x53AC;

constexpr uint32_t kIdInfo = 0x1549A966;
constexpr uint32_t kIdTimestampScale = 0x2AD7B1;
constexpr uint32_t kIdMuxingApp = 0x4D80;
constexpr uint32_t kIdWritingApp = 0x5741;
constexpr uint32_t kIdDuration = 0x4489;

constexpr uint32_t kIdTracks = 0x1654AE6B;
constexpr uint32_t kIdTrackEntry = 0xAE;
constexpr uint32_t kIdTrackNumber = 0xD7;
constexpr uint32_t kIdTrackUid = 0x73C5;
constexpr uint32_t kIdTrackType = 0x83;
constexpr uint32_t kIdFlagLacing = 0x9C;
constexpr uint32_t kIdDefaultDuration = 0x23E383;
constexpr uint32_t kIdCodecId = 0x86;
constexpr uint32_t kIdCodecPrivate = 0x63A2;

constexpr uint32_t kIdVideo = 0xE0;
constexpr uint32_t kIdPixelWidth = 0xB0;
constexpr uint32_t kIdPixelHeight = 0xBA;
constexpr uint32_t kIdColour = 0x55B0;
constexpr uint32_t kIdMatrixCoefficients = 0x55B1;
constexpr uint32_t kIdRange = 0x55B9;
constexpr uint32_t kIdTransferCharacteristics = 0x55BA;
constexpr uint32_t kIdPrimaries = 0x55BB;

constexpr uint32_t kIdAudio = 0xE1;
constexpr uint32_t kIdSamplingFrequency = 0xB5;
constexpr uint32_t kIdChannels = 0x9F;
constexpr uint32_t kIdBitDepth = 0x6264;

constexpr uint32_t kIdCluster = 0x1F43B675;
constexpr uint32_t kIdClusterTimestamp = 0xE7;
constexpr uint32_t kIdSimpleBlock = 0xA3;

constexpr uint32_t kIdCues = 0x1C53BB6B;
constexpr uint32_t kIdCuePoint = 0xBB;
constexpr uint32_t kIdCueTime = 0xB3;
constexpr uint32_t kIdCueTrackPositions = 0xB7;
constexpr uint32_t kIdCueTrack = 0xF7;
constexpr uint32_t kIdCueClusterPosition = 0xF1;

// Convert 100ns units to 0.1 ms (100 us) MKV TimestampScale ticks with nearest rounding.
inline int64_t ToMkvTicks(int64_t pts100ns) {
    if (pts100ns <= 0) return 0;
    return (pts100ns + 500LL) / 1000LL;
}

void AppendElementId(std::vector<uint8_t>& buf, uint32_t id) {
    if (id > 0x00FFFFFFu) {
        buf.push_back(static_cast<uint8_t>((id >> 24) & 0xFF));
        buf.push_back(static_cast<uint8_t>((id >> 16) & 0xFF));
        buf.push_back(static_cast<uint8_t>((id >> 8) & 0xFF));
        buf.push_back(static_cast<uint8_t>(id & 0xFF));
    } else if (id > 0x0000FFFFu) {
        buf.push_back(static_cast<uint8_t>((id >> 16) & 0xFF));
        buf.push_back(static_cast<uint8_t>((id >> 8) & 0xFF));
        buf.push_back(static_cast<uint8_t>(id & 0xFF));
    } else if (id > 0x000000FFu) {
        buf.push_back(static_cast<uint8_t>((id >> 8) & 0xFF));
        buf.push_back(static_cast<uint8_t>(id & 0xFF));
    } else {
        buf.push_back(static_cast<uint8_t>(id & 0xFF));
    }
}

void AppendVintSize(std::vector<uint8_t>& buf, uint64_t val) {
    if (val < 0x7Fu) {
        buf.push_back(static_cast<uint8_t>(0x80u | val));
    } else if (val < 0x3FFFu) {
        buf.push_back(static_cast<uint8_t>(0x40u | ((val >> 8) & 0x3Fu)));
        buf.push_back(static_cast<uint8_t>(val & 0xFFu));
    } else if (val < 0x1FFFFFu) {
        buf.push_back(static_cast<uint8_t>(0x20u | ((val >> 16) & 0x1Fu)));
        buf.push_back(static_cast<uint8_t>((val >> 8) & 0xFFu));
        buf.push_back(static_cast<uint8_t>(val & 0xFFu));
    } else if (val < 0x0FFFFFFFu) {
        buf.push_back(static_cast<uint8_t>(0x10u | ((val >> 24) & 0x0Fu)));
        buf.push_back(static_cast<uint8_t>((val >> 16) & 0xFFu));
        buf.push_back(static_cast<uint8_t>((val >> 8) & 0xFFu));
        buf.push_back(static_cast<uint8_t>(val & 0xFFu));
    } else {
        uint64_t v = 0x0100000000000000ULL | (val & 0x00FFFFFFFFFFFFFFULL);
        for (int shift = 56; shift >= 0; shift -= 8) {
            buf.push_back(static_cast<uint8_t>((v >> shift) & 0xFFu));
        }
    }
}

void AppendBe64(std::vector<uint8_t>& buf, uint64_t v) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        buf.push_back(static_cast<uint8_t>((v >> shift) & 0xFFu));
    }
}

void AppendUIntElement(std::vector<uint8_t>& buf, uint32_t id, uint64_t val) {
    AppendElementId(buf, id);
    uint8_t tmp[8]{};
    int n = 0;
    do {
        tmp[n++] = static_cast<uint8_t>(val & 0xFFu);
        val >>= 8;
    } while (val > 0);
    AppendVintSize(buf, static_cast<uint64_t>(n));
    for (int i = n - 1; i >= 0; --i) {
        buf.push_back(tmp[i]);
    }
}

void AppendFloat64Element(std::vector<uint8_t>& buf, uint32_t id, double val) {
    AppendElementId(buf, id);
    AppendVintSize(buf, 8);
    uint64_t bits = 0;
    std::memcpy(&bits, &val, sizeof(bits));
    AppendBe64(buf, bits);
}

void AppendStringElement(std::vector<uint8_t>& buf, uint32_t id, const std::string& s) {
    AppendElementId(buf, id);
    AppendVintSize(buf, s.size());
    buf.insert(buf.end(), s.begin(), s.end());
}

void AppendBinaryElement(std::vector<uint8_t>& buf, uint32_t id, const uint8_t* data, size_t size) {
    AppendElementId(buf, id);
    AppendVintSize(buf, size);
    buf.insert(buf.end(), data, data + size);
}

void AppendMasterElement(std::vector<uint8_t>& buf, uint32_t id, const std::vector<uint8_t>& children) {
    AppendElementId(buf, id);
    AppendVintSize(buf, children.size());
    buf.insert(buf.end(), children.begin(), children.end());
}

std::vector<uint8_t> BuildSeekEntry(uint32_t targetId, uint64_t segmentRelativePos) {
    std::vector<uint8_t> seekIdBytes;
    AppendElementId(seekIdBytes, targetId);

    std::vector<uint8_t> entry;
    AppendBinaryElement(entry, kIdSeekId, seekIdBytes.data(), seekIdBytes.size());
    AppendUIntElement(entry, kIdSeekPosition, segmentRelativePos);

    std::vector<uint8_t> wrapped;
    AppendMasterElement(wrapped, kIdSeek, entry);
    return wrapped;
}

} // namespace

MkvMuxer::~MkvMuxer() {
    if (file_ != nullptr && !finalized_) {
        std::string ignoreErr;
        Finalize(ignoreErr);
    }
}

bool MkvMuxer::Open(const MkvMuxerConfig& config, std::string& errorOut) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_ != nullptr) {
        errorOut = "MkvMuxer is already open.";
        return false;
    }

    config_ = config;
    codecConfig_ = CodecConfigData{};
    headersWritten_ = false;
    finalized_ = false;
    hasActiveCluster_ = false;
    logicalFileOffset_ = 0;
    clusterBuf_.clear();
    earlyAudio_.clear();
    cues_.clear();
    maxTimestampTicks_ = 0;
    lastVideoPtsTicks_ = -1;
    lastAudioPtsTicks_ = -1;
    bytesWritten_.store(0, std::memory_order_relaxed);
    bufferedClusterBytes_.store(0, std::memory_order_relaxed);
    videoPackets_.store(0, std::memory_order_relaxed);
    audioPackets_.store(0, std::memory_order_relaxed);
    ioWriteFailed_.store(false, std::memory_order_release);

    const std::wstring widePath = Utf8ToWide(config_.filePath);
    if (_wfopen_s(&file_, widePath.c_str(), L"wb") != 0 || file_ == nullptr) {
        errorOut = "Failed to open output MKV file for writing: " + config_.filePath;
        return false;
    }

    // 512 KiB stdio buffer for smooth sequential SSD/HDD writes on the dedicated writer thread.
    setvbuf(file_, nullptr, _IOFBF, 512 * 1024);

    {
        std::lock_guard<std::mutex> ioLk(ioMutex_);
        ioQueue_.clear();
        ioStop_ = false;
    }
    writerThread_ = std::thread(&MkvMuxer::DiskWriterThreadMain, this);
    return true;
}

void MkvMuxer::DiskWriterThreadMain() {
    for (;;) {
        DiskChunk chunk{};
        {
            std::unique_lock<std::mutex> lk(ioMutex_);
            ioCv_.wait(lk, [&]() { return !ioQueue_.empty() || ioStop_; });
            if (ioQueue_.empty()) {
                if (ioStop_) break;
                continue;
            }
            chunk = std::move(ioQueue_.front());
            ioQueue_.pop_front();
        }

        if (file_ != nullptr && !chunk.bytes.empty() && !ioWriteFailed_.load(std::memory_order_acquire)) {
            if (std::fwrite(chunk.bytes.data(), 1, chunk.bytes.size(), file_) != chunk.bytes.size()) {
                ioWriteFailed_.store(true, std::memory_order_release);
            } else if (chunk.flushAfter) {
                std::fflush(file_);
            }
        }
    }
}

bool MkvMuxer::EnqueueDiskChunkLocked(std::vector<uint8_t>&& data, bool flushAfter) {
    if (file_ == nullptr || ioWriteFailed_.load(std::memory_order_acquire)) {
        return false;
    }
    if (data.empty()) {
        return true;
    }
    const size_t n = data.size();
    logicalFileOffset_ += static_cast<int64_t>(n);
    bytesWritten_.fetch_add(n, std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lk(ioMutex_);
        ioQueue_.push_back(DiskChunk{ std::move(data), flushAfter });
    }
    ioCv_.notify_one();
    return true;
}

bool MkvMuxer::WriteHeadersLocked(const std::vector<uint8_t>& codecPrivate) {
    std::vector<uint8_t> ebmlBody;
    AppendUIntElement(ebmlBody, kIdEbmlVersion, 1);
    AppendUIntElement(ebmlBody, kIdEbmlReadVersion, 1);
    AppendUIntElement(ebmlBody, kIdEbmlMaxIdLength, 4);
    AppendUIntElement(ebmlBody, kIdEbmlMaxSizeLength, 8);
    AppendStringElement(ebmlBody, kIdDocType, "matroska");
    AppendUIntElement(ebmlBody, kIdDocTypeVersion, 4);
    AppendUIntElement(ebmlBody, kIdDocTypeReadVersion, 2);

    std::vector<uint8_t> header;
    AppendMasterElement(header, kIdEbml, ebmlBody);

    // Segment Header with 8-byte UNKNOWN size (crash-safe during live recording)
    AppendElementId(header, kIdSegment);
    segmentSizeFieldOffset_ = static_cast<int64_t>(header.size());
    AppendBe64(header, 0x01FFFFFFFFFFFFFFULL);
    segmentDataStartOffset_ = static_cast<int64_t>(header.size());

    // Reserved Void space for SeekHead (patched on clean Finalize)
    seekHeadPlaceholderOffset_ = static_cast<int64_t>(header.size());
    constexpr size_t kSeekHeadReservePayload = 96;
    AppendElementId(header, kIdVoid);
    AppendVintSize(header, kSeekHeadReservePayload);
    header.insert(header.end(), kSeekHeadReservePayload, 0x00);
    seekHeadPlaceholderBytes_ = static_cast<size_t>(header.size()) - static_cast<size_t>(seekHeadPlaceholderOffset_);

    // Info Element (TimestampScale = 100,000 ns = 0.1 ms ticks!)
    infoOffset_ = static_cast<int64_t>(header.size());
    std::vector<uint8_t> infoBody;
    AppendUIntElement(infoBody, kIdTimestampScale, kTimestampScaleNs);
    AppendStringElement(infoBody, kIdMuxingApp, "DualAMDRec 2.1.0");
    const std::string writingApp =
        config_.writingApp.empty() ? "DualAMDRec 2.1.0 (DXGI + AMF)" : config_.writingApp;
    AppendStringElement(infoBody, kIdWritingApp, writingApp);
    const size_t durationFieldOffsetInInfo = infoBody.size();
    AppendFloat64Element(infoBody, kIdDuration, 0.0);

    std::vector<uint8_t> infoWrapped;
    AppendMasterElement(infoWrapped, kIdInfo, infoBody);
    const size_t infoHeaderOverhead = infoWrapped.size() - infoBody.size();
    durationValueOffset_ = infoOffset_ + static_cast<int64_t>(infoHeaderOverhead + durationFieldOffsetInInfo + 3);
    header.insert(header.end(), infoWrapped.begin(), infoWrapped.end());

    // Tracks Element
    tracksOffset_ = static_cast<int64_t>(header.size());
    std::vector<uint8_t> tracksBody;

    // Track 1: Video
    {
        std::vector<uint8_t> colourBody;
        AppendUIntElement(colourBody, kIdMatrixCoefficients, 1);      // BT.709
        AppendUIntElement(colourBody, kIdRange, 1);                   // Broadcast / Limited
        AppendUIntElement(colourBody, kIdTransferCharacteristics, 1); // BT.709
        AppendUIntElement(colourBody, kIdPrimaries, 1);               // BT.709

        std::vector<uint8_t> videoBody;
        AppendUIntElement(videoBody, kIdPixelWidth, config_.width);
        AppendUIntElement(videoBody, kIdPixelHeight, config_.height);
        AppendMasterElement(videoBody, kIdColour, colourBody);

        std::vector<uint8_t> track1;
        AppendUIntElement(track1, kIdTrackNumber, 1);
        AppendUIntElement(track1, kIdTrackUid, 1);
        AppendUIntElement(track1, kIdTrackType, 1);
        AppendUIntElement(track1, kIdFlagLacing, 0);
        if (config_.fps > 0) {
            AppendUIntElement(track1, kIdDefaultDuration, 1'000'000'000ULL / config_.fps);
        }
        AppendStringElement(track1, kIdCodecId,
            config_.codec == VideoCodec::HEVC ? "V_MPEGH/ISO/HEVC" : "V_MPEG4/ISO/AVC");
        if (!codecPrivate.empty()) {
            AppendBinaryElement(track1, kIdCodecPrivate, codecPrivate.data(), codecPrivate.size());
        }
        AppendMasterElement(track1, kIdVideo, videoBody);

        AppendMasterElement(tracksBody, kIdTrackEntry, track1);
    }

    // Track 2: Audio (48 kHz 16-bit little-endian stereo PCM)
    if (config_.hasAudio) {
        std::vector<uint8_t> audioBody;
        AppendFloat64Element(audioBody, kIdSamplingFrequency, static_cast<double>(config_.audioSampleRate));
        AppendUIntElement(audioBody, kIdChannels, config_.audioChannels);
        AppendUIntElement(audioBody, kIdBitDepth, config_.audioBitsPerSample);

        std::vector<uint8_t> track2;
        AppendUIntElement(track2, kIdTrackNumber, 2);
        AppendUIntElement(track2, kIdTrackUid, 2);
        AppendUIntElement(track2, kIdTrackType, 2);
        AppendUIntElement(track2, kIdFlagLacing, 0);
        AppendStringElement(track2, kIdCodecId, "A_PCM/INT/LIT");
        AppendMasterElement(track2, kIdAudio, audioBody);

        AppendMasterElement(tracksBody, kIdTrackEntry, track2);
    }

    AppendMasterElement(header, kIdTracks, tracksBody);

    if (!EnqueueDiskChunkLocked(std::move(header), true)) {
        return false;
    }
    headersWritten_ = true;
    return true;
}

void MkvMuxer::StartClusterLocked(int64_t timestampTicks, bool startsWithVideoKeyFrame) {
    clusterBuf_.clear();
    const int64_t clampedTs = std::max<int64_t>(0, timestampTicks);
    AppendUIntElement(clusterBuf_, kIdClusterTimestamp, static_cast<uint64_t>(clampedTs));
    hasActiveCluster_ = true;
    activeClusterTimestampTicks_ = clampedTs;
    activeClusterStartsWithVideoKey_ = startsWithVideoKeyFrame;
}

bool MkvMuxer::FlushClusterLocked() {
    if (!hasActiveCluster_ || clusterBuf_.empty()) {
        hasActiveCluster_ = false;
        clusterBuf_.clear();
        bufferedClusterBytes_.store(0, std::memory_order_relaxed);
        return true;
    }

    const int64_t clusterFilePos = logicalFileOffset_;
    if (activeClusterStartsWithVideoKey_ && clusterFilePos >= segmentDataStartOffset_) {
        cues_.push_back(CueRecord{
            activeClusterTimestampTicks_,
            static_cast<uint64_t>(clusterFilePos - segmentDataStartOffset_)
        });
    }

    std::vector<uint8_t> fullCluster;
    fullCluster.reserve(16 + clusterBuf_.size());
    AppendElementId(fullCluster, kIdCluster);
    AppendVintSize(fullCluster, clusterBuf_.size());
    fullCluster.insert(fullCluster.end(), clusterBuf_.begin(), clusterBuf_.end());

    hasActiveCluster_ = false;
    clusterBuf_.clear();
    bufferedClusterBytes_.store(0, std::memory_order_relaxed);

    // Hand completed cluster to async disk writer thread (0 ms blocking on encode/audio threads).
    return EnqueueDiskChunkLocked(std::move(fullCluster), true);
}

bool MkvMuxer::AppendSimpleBlockLocked(
    uint8_t trackNum,
    int64_t ptsTicks,
    bool keyFrame,
    const uint8_t* payload,
    size_t size) {
    ptsTicks = std::max<int64_t>(0, ptsTicks);

    // At 0.1 ms ticks, int16_t relative offset holds [-3.2768s, +3.2767s].
    // Start a new cluster on every video keyframe (~2.0s) or before exceeding 2.5s (25,000 ticks).
    const bool startNewForVideoKey = (trackNum == 1 && keyFrame && hasActiveCluster_);
    const int64_t relCheck = ptsTicks - activeClusterTimestampTicks_;
    const bool outOfClusterWindow = !hasActiveCluster_ || relCheck < -30000 || relCheck > 25000;

    if (startNewForVideoKey || outOfClusterWindow) {
        if (hasActiveCluster_) {
            if (!FlushClusterLocked()) {
                return false;
            }
        }
        StartClusterLocked(ptsTicks, trackNum == 1 && keyFrame);
    }

    int64_t rel = ptsTicks - activeClusterTimestampTicks_;
    rel = std::clamp<int64_t>(rel, -32768, 32767);
    const int16_t rel16 = static_cast<int16_t>(rel);

    const uint64_t blockSize = 4ULL + static_cast<uint64_t>(size);
    AppendElementId(clusterBuf_, kIdSimpleBlock);
    AppendVintSize(clusterBuf_, blockSize);

    clusterBuf_.push_back(static_cast<uint8_t>(0x80u | trackNum));
    clusterBuf_.push_back(static_cast<uint8_t>((static_cast<uint16_t>(rel16) >> 8) & 0xFFu));
    clusterBuf_.push_back(static_cast<uint8_t>(static_cast<uint16_t>(rel16) & 0xFFu));
    clusterBuf_.push_back(keyFrame ? 0x80u : 0x00u);
    clusterBuf_.insert(clusterBuf_.end(), payload, payload + size);
    bufferedClusterBytes_.store(clusterBuf_.size(), std::memory_order_relaxed);

    if (ptsTicks > maxTimestampTicks_) {
        maxTimestampTicks_ = ptsTicks;
    }
    return true;
}

bool MkvMuxer::WriteVideoPacket(
    const uint8_t* annexBData,
    size_t size,
    int64_t pts100ns,
    bool isKeyFrameHint) {
    if (annexBData == nullptr || size == 0) {
        return true;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (file_ == nullptr || finalized_) {
        return false;
    }

    if (!headersWritten_) {
        // Prefer parameter sets from the live bitstream (carries full runtime BT.709 VUI),
        // falling back to AMF Init() ExtraData for any missing parameter sets.
        ExtractParameterSets(config_.codec, annexBData, size, codecConfig_);
        if (!codecConfig_.IsComplete(config_.codec) && !config_.initialExtraData.empty()) {
            ExtractParameterSets(
                config_.codec,
                config_.initialExtraData.data(),
                config_.initialExtraData.size(),
                codecConfig_);
        }
        if (!codecConfig_.IsComplete(config_.codec)) {
            return true;
        }

        std::vector<uint8_t> codecPrivate;
        bool built = (config_.codec == VideoCodec::HEVC)
            ? BuildHevcDecoderConfig(codecConfig_, codecPrivate)
            : BuildAvcDecoderConfig(codecConfig_, codecPrivate);
        if (!built) {
            return false;
        }
        if (!WriteHeadersLocked(codecPrivate)) {
            return false;
        }
    }

    bool nalKeyFrame = false;
    std::vector<uint8_t> payload = AnnexBToLengthPrefixed(config_.codec, annexBData, size, &nalKeyFrame);
    if (payload.empty()) {
        return true;
    }
    const bool isKeyFrame = isKeyFrameHint || nalKeyFrame;

    int64_t ptsTicks = ToMkvTicks(pts100ns);
    if (ptsTicks <= lastVideoPtsTicks_) {
        ptsTicks = lastVideoPtsTicks_ + 1;
    }
    lastVideoPtsTicks_ = ptsTicks;

    if (!AppendSimpleBlockLocked(1, ptsTicks, isKeyFrame, payload.data(), payload.size())) {
        return false;
    }
    videoPackets_.fetch_add(1, std::memory_order_relaxed);

    if (!earlyAudio_.empty()) {
        for (const auto& ap : earlyAudio_) {
            int64_t aTicks = ap.ptsTicks;
            if (aTicks <= lastAudioPtsTicks_) {
                aTicks = lastAudioPtsTicks_ + 1;
            }
            lastAudioPtsTicks_ = aTicks;
            if (!AppendSimpleBlockLocked(2, aTicks, true, ap.data.data(), ap.data.size())) {
                return false;
            }
            audioPackets_.fetch_add(1, std::memory_order_relaxed);
        }
        earlyAudio_.clear();
    }

    return true;
}

bool MkvMuxer::WriteAudioPacket(
    const uint8_t* pcmData,
    size_t size,
    int64_t pts100ns) {
    if (!config_.hasAudio || pcmData == nullptr || size == 0) {
        return true;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (file_ == nullptr || finalized_) {
        return false;
    }

    int64_t ptsTicks = ToMkvTicks(pts100ns);

    if (!headersWritten_) {
        if (earlyAudio_.size() < 100) {
            PendingAudio pa{};
            pa.data.assign(pcmData, pcmData + size);
            pa.ptsTicks = ptsTicks;
            earlyAudio_.push_back(std::move(pa));
        }
        return true;
    }

    if (ptsTicks <= lastAudioPtsTicks_) {
        ptsTicks = lastAudioPtsTicks_ + 1;
    }
    lastAudioPtsTicks_ = ptsTicks;

    if (!AppendSimpleBlockLocked(2, ptsTicks, true, pcmData, size)) {
        return false;
    }
    audioPackets_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool MkvMuxer::Finalize(std::string& errorOut) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (finalized_) {
        return true;
    }
    finalized_ = true;

    if (file_ == nullptr) {
        return true;
    }

    // Flush active cluster into async writer queue before draining writer thread.
    bool flushOk = true;
    if (headersWritten_) {
        flushOk = FlushClusterLocked();
    }

    // Drain & stop async disk writer thread before seeking/patching headers.
    {
        std::lock_guard<std::mutex> ioLk(ioMutex_);
        ioStop_ = true;
    }
    ioCv_.notify_all();
    if (writerThread_.joinable()) {
        writerThread_.join();
    }

    if (!headersWritten_) {
        std::fclose(file_);
        file_ = nullptr;
        errorOut = "No video frames with codec parameter sets were received; MKV file has no tracks.";
        return false;
    }

    if (!flushOk || ioWriteFailed_.load(std::memory_order_acquire)) {
        std::fclose(file_);
        file_ = nullptr;
        errorOut = "Disk write error while writing MKV clusters.";
        return false;
    }

    // Write Cues element for instant O(1) seeking in VLC/MPV/Premiere
    int64_t cuesOffset = 0;
    if (!cues_.empty()) {
        cuesOffset = _ftelli64(file_);
        std::vector<uint8_t> cuesBody;
        for (const auto& c : cues_) {
            std::vector<uint8_t> trackPos;
            AppendUIntElement(trackPos, kIdCueTrack, 1);
            AppendUIntElement(trackPos, kIdCueClusterPosition, c.clusterSegmentPos);

            std::vector<uint8_t> cuePoint;
            AppendUIntElement(cuePoint, kIdCueTime, static_cast<uint64_t>(c.timestampTicks));
            AppendMasterElement(cuePoint, kIdCueTrackPositions, trackPos);

            AppendMasterElement(cuesBody, kIdCuePoint, cuePoint);
        }
        std::vector<uint8_t> cuesElem;
        AppendMasterElement(cuesElem, kIdCues, cuesBody);
        if (std::fwrite(cuesElem.data(), 1, cuesElem.size(), file_) == cuesElem.size()) {
            bytesWritten_.fetch_add(cuesElem.size(), std::memory_order_relaxed);
        }
    }

    std::fflush(file_);
    const int64_t fileEndOffset = _ftelli64(file_);

    // Patch Info::Duration (in 0.1 ms TimestampScale ticks)
    if (durationValueOffset_ > 0) {
        const double durationTicks = static_cast<double>(
            maxTimestampTicks_ + (config_.fps > 0 ? (10'000LL / config_.fps) : 167LL));
        uint64_t bits = 0;
        std::memcpy(&bits, &durationTicks, sizeof(bits));
        uint8_t be[8]{};
        for (int i = 0; i < 8; ++i) {
            be[i] = static_cast<uint8_t>((bits >> (56 - i * 8)) & 0xFFu);
        }
        if (_fseeki64(file_, durationValueOffset_, SEEK_SET) == 0) {
            std::fwrite(be, 1, 8, file_);
        }
    }

    // Patch SeekHead into the reserved placeholder
    if (seekHeadPlaceholderOffset_ > 0 && seekHeadPlaceholderBytes_ > 0) {
        std::vector<uint8_t> seekBody;
        auto sInfo = BuildSeekEntry(kIdInfo, static_cast<uint64_t>(infoOffset_ - segmentDataStartOffset_));
        auto sTracks = BuildSeekEntry(kIdTracks, static_cast<uint64_t>(tracksOffset_ - segmentDataStartOffset_));
        seekBody.insert(seekBody.end(), sInfo.begin(), sInfo.end());
        seekBody.insert(seekBody.end(), sTracks.begin(), sTracks.end());
        if (cuesOffset > segmentDataStartOffset_) {
            auto sCues = BuildSeekEntry(kIdCues, static_cast<uint64_t>(cuesOffset - segmentDataStartOffset_));
            seekBody.insert(seekBody.end(), sCues.begin(), sCues.end());
        }

        std::vector<uint8_t> seekHead;
        AppendMasterElement(seekHead, kIdSeekHead, seekBody);

        if (seekHead.size() <= seekHeadPlaceholderBytes_) {
            const size_t rem = seekHeadPlaceholderBytes_ - seekHead.size();
            if (rem >= 2) {
                AppendElementId(seekHead, kIdVoid);
                AppendVintSize(seekHead, rem - 2);
                seekHead.resize(seekHeadPlaceholderBytes_, 0x00);
            }
            if (seekHead.size() == seekHeadPlaceholderBytes_ &&
                _fseeki64(file_, seekHeadPlaceholderOffset_, SEEK_SET) == 0) {
                std::fwrite(seekHead.data(), 1, seekHead.size(), file_);
            }
        }
    }

    // Patch Segment 8-byte VINT size
    if (fileEndOffset > segmentDataStartOffset_ && segmentSizeFieldOffset_ > 0) {
        const uint64_t segPayloadSize = static_cast<uint64_t>(fileEndOffset - segmentDataStartOffset_);
        const uint64_t vint8 = 0x0100000000000000ULL | (segPayloadSize & 0x00FFFFFFFFFFFFFFULL);
        uint8_t be[8]{};
        for (int i = 0; i < 8; ++i) {
            be[i] = static_cast<uint8_t>((vint8 >> (56 - i * 8)) & 0xFFu);
        }
        if (_fseeki64(file_, segmentSizeFieldOffset_, SEEK_SET) == 0) {
            std::fwrite(be, 1, 8, file_);
        }
    }

    std::fflush(file_);
    std::fclose(file_);
    file_ = nullptr;
    return true;
}

} // namespace dualamd
