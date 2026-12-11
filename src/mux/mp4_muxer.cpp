#include "mux/mp4_muxer.hpp"
#include "common/hr_util.hpp"

#include <algorithm>
#include <cstring>

namespace dualamd {

namespace {

void AppendU8(std::vector<uint8_t>& b, uint8_t v) {
    b.push_back(v);
}

void AppendBe16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void AppendBe32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void AppendBe64(std::vector<uint8_t>& b, uint64_t v) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        b.push_back(static_cast<uint8_t>((v >> shift) & 0xFFu));
    }
}

void AppendFourCC(std::vector<uint8_t>& b, const char fourcc[4]) {
    b.push_back(static_cast<uint8_t>(fourcc[0]));
    b.push_back(static_cast<uint8_t>(fourcc[1]));
    b.push_back(static_cast<uint8_t>(fourcc[2]));
    b.push_back(static_cast<uint8_t>(fourcc[3]));
}

void AppendZeros(std::vector<uint8_t>& b, size_t count) {
    b.insert(b.end(), count, 0x00u);
}

void AppendUnityMatrix(std::vector<uint8_t>& b) {
    // 3x3 fixed-point identity matrix (36 bytes): { 0x00010000, 0, 0, 0, 0x00010000, 0, 0, 0, 0x40000000 }
    AppendBe32(b, 0x00010000u);
    AppendBe32(b, 0);
    AppendBe32(b, 0);
    AppendBe32(b, 0);
    AppendBe32(b, 0x00010000u);
    AppendBe32(b, 0);
    AppendBe32(b, 0);
    AppendBe32(b, 0);
    AppendBe32(b, 0x40000000u);
}

std::vector<uint8_t> WrapBox(const char fourcc[4], const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> out;
    out.reserve(8 + payload.size());
    AppendBe32(out, static_cast<uint32_t>(8 + payload.size()));
    AppendFourCC(out, fourcc);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::vector<uint8_t> WrapFullBox(
    const char fourcc[4],
    uint8_t version,
    uint32_t flags,
    const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> out;
    out.reserve(12 + payload.size());
    AppendBe32(out, static_cast<uint32_t>(12 + payload.size()));
    AppendFourCC(out, fourcc);
    AppendU8(out, version);
    AppendU8(out, static_cast<uint8_t>((flags >> 16) & 0xFFu));
    AppendU8(out, static_cast<uint8_t>((flags >> 8) & 0xFFu));
    AppendU8(out, static_cast<uint8_t>(flags & 0xFFu));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

void AppendBox(std::vector<uint8_t>& dst, const std::vector<uint8_t>& box) {
    dst.insert(dst.end(), box.begin(), box.end());
}

// ISO/IEC 14496-1 expandable descriptor length encoding (single-byte for <128, multi-byte otherwise).
void AppendDescrLength(std::vector<uint8_t>& b, size_t len) {
    if (len < 0x80) {
        b.push_back(static_cast<uint8_t>(len));
    } else if (len < 0x4000) {
        b.push_back(static_cast<uint8_t>(0x80u | ((len >> 7) & 0x7Fu)));
        b.push_back(static_cast<uint8_t>(len & 0x7Fu));
    } else {
        b.push_back(static_cast<uint8_t>(0x80u | ((len >> 14) & 0x7Fu)));
        b.push_back(static_cast<uint8_t>(0x80u | ((len >> 7) & 0x7Fu)));
        b.push_back(static_cast<uint8_t>(len & 0x7Fu));
    }
}

std::vector<uint8_t> BuildEsdsBox(
    const std::vector<uint8_t>& audioSpecificConfig,
    uint32_t bitrateBps) {
    const std::vector<uint8_t> asc =
        audioSpecificConfig.empty() ? std::vector<uint8_t>{ 0x11, 0x90 } : audioSpecificConfig;

    // DecoderSpecificInfo (tag 0x05)
    std::vector<uint8_t> dsi;
    AppendU8(dsi, 0x05);
    AppendDescrLength(dsi, asc.size());
    dsi.insert(dsi.end(), asc.begin(), asc.end());

    // DecoderConfigDescriptor (tag 0x04)
    std::vector<uint8_t> dcdBody;
    AppendU8(dcdBody, 0x40); // MPEG-4 Audio (ISO/IEC 14496-3)
    AppendU8(dcdBody, 0x15); // streamType=5 (AudioStream << 2) | reserved=1
    AppendU8(dcdBody, 0x00); // bufferSizeDB (24-bit)
    AppendU8(dcdBody, 0x00);
    AppendU8(dcdBody, 0x00);
    AppendBe32(dcdBody, bitrateBps); // maxBitrate
    AppendBe32(dcdBody, bitrateBps); // avgBitrate
    dcdBody.insert(dcdBody.end(), dsi.begin(), dsi.end());

    std::vector<uint8_t> dcd;
    AppendU8(dcd, 0x04);
    AppendDescrLength(dcd, dcdBody.size());
    dcd.insert(dcd.end(), dcdBody.begin(), dcdBody.end());

    // SLConfigDescriptor (tag 0x06)
    std::vector<uint8_t> slc = { 0x06, 0x01, 0x02 };

    // ES_Descriptor (tag 0x03)
    std::vector<uint8_t> esBody;
    AppendBe16(esBody, 0x0002); // ES_ID = track 2
    AppendU8(esBody, 0x00);     // streamDependence/URL/OCR flags = 0
    esBody.insert(esBody.end(), dcd.begin(), dcd.end());
    esBody.insert(esBody.end(), slc.begin(), slc.end());

    std::vector<uint8_t> es;
    AppendU8(es, 0x03);
    AppendDescrLength(es, esBody.size());
    es.insert(es.end(), esBody.begin(), esBody.end());

    return WrapFullBox("esds", 0, 0, es);
}

std::vector<uint8_t> BuildDinfBox() {
    // Self-contained data reference ('url ' with flag 0x000001)
    std::vector<uint8_t> urlBox = WrapFullBox("url ", 0, 0x000001u, {});
    std::vector<uint8_t> drefBody;
    AppendBe32(drefBody, 1); // entry_count = 1
    AppendBox(drefBody, urlBox);
    return WrapBox("dinf", WrapFullBox("dref", 0, 0, drefBody));
}

std::vector<uint8_t> BuildHdlrBox(const char handlerType[4], const char* name) {
    std::vector<uint8_t> body;
    AppendBe32(body, 0); // pre_defined
    AppendFourCC(body, handlerType);
    AppendZeros(body, 12); // reserved[3]
    for (const char* p = name; *p != '\0'; ++p) {
        body.push_back(static_cast<uint8_t>(*p));
    }
    body.push_back(0x00); // null-terminated UTF-8 string
    return WrapFullBox("hdlr", 0, 0, body);
}

std::vector<uint8_t> BuildEdtsBox(uint64_t delayMovieTicks, uint64_t trackDurationMovieTicks) {
    std::vector<uint8_t> body;
    if (delayMovieTicks > 0) {
        AppendBe32(body, 2); // 2 entries: empty delay edit + media playback edit
        // Entry 1: empty edit
        AppendBe64(body, delayMovieTicks);
        AppendBe64(body, static_cast<uint64_t>(-1LL)); // media_time = -1 (empty)
        AppendBe16(body, 1); // media_rate_integer
        AppendBe16(body, 0); // media_rate_fraction
    } else {
        AppendBe32(body, 1);
    }
    // Media playback entry
    AppendBe64(body, trackDurationMovieTicks);
    AppendBe64(body, 0); // media_time = 0
    AppendBe16(body, 1);
    AppendBe16(body, 0);
    return WrapBox("edts", WrapFullBox("elst", 1, 0, body));
}

std::vector<uint8_t> BuildUdtaWritingAppBox(const std::string& writingApp) {
    // udta -> meta (FullBox) -> hdlr('mdir','appl') + ilst -> ©too -> data(UTF-8)
    std::vector<uint8_t> hdlrBody;
    AppendBe32(hdlrBody, 0);
    AppendFourCC(hdlrBody, "mdir");
    AppendFourCC(hdlrBody, "appl");
    AppendZeros(hdlrBody, 8);
    AppendU8(hdlrBody, 0);
    std::vector<uint8_t> hdlr = WrapFullBox("hdlr", 0, 0, hdlrBody);

    std::vector<uint8_t> dataBody;
    AppendBe32(dataBody, 1); // type = 1 (UTF-8 string)
    AppendBe32(dataBody, 0); // locale = 0
    dataBody.insert(dataBody.end(), writingApp.begin(), writingApp.end());
    std::vector<uint8_t> dataBox = WrapBox("data", dataBody);

    const char cToo[4] = { '\xA9', 't', 'o', 'o' };
    std::vector<uint8_t> tooBox = WrapBox(cToo, dataBox);
    std::vector<uint8_t> ilstBox = WrapBox("ilst", tooBox);

    std::vector<uint8_t> metaBody;
    AppendBox(metaBody, hdlr);
    AppendBox(metaBody, ilstBox);
    return WrapBox("udta", WrapFullBox("meta", 0, 0, metaBody));
}

inline int64_t ToTicks(int64_t time100ns, uint32_t timescale) {
    if (time100ns <= 0) return 0;
    // Use 64-bit split arithmetic to avoid int64 overflow on very long (>28h) recordings.
    const int64_t secs = time100ns / 10'000'000LL;
    const int64_t rem = time100ns % 10'000'000LL;
    return secs * static_cast<int64_t>(timescale) +
           (rem * static_cast<int64_t>(timescale) + 5'000'000LL) / 10'000'000LL;
}

} // namespace

Mp4Muxer::~Mp4Muxer() {
    std::string ignored;
    Finalize(ignored);
}

bool Mp4Muxer::Open(const Mp4MuxerConfig& config, std::string& errorOut) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_ != nullptr) {
        errorOut = "Mp4Muxer is already open.";
        return false;
    }

    config_ = config;
    finalized_ = false;
    codecConfigReady_ = false;
    codecConfig_ = CodecConfigData{};
    videoDecoderConfig_.clear();
    mdatHeaderOffset_ = 0;
    mdatDataStartOffset_ = 0;
    logicalFileOffset_ = 0;
    videoSamples_.clear();
    audioSamples_.clear();
    videoSamples_.reserve(36000);
    audioSamples_.reserve(30000);
    bytesWritten_.store(0, std::memory_order_relaxed);
    videoPackets_.store(0, std::memory_order_relaxed);
    audioPackets_.store(0, std::memory_order_relaxed);
    ioWriteFailed_.store(false, std::memory_order_release);

    const std::wstring widePath = Utf8ToWide(config_.filePath);
    if (_wfopen_s(&file_, widePath.c_str(), L"wb") != 0 || file_ == nullptr) {
        errorOut = "Failed to open MP4 output file for writing: " + config_.filePath;
        return false;
    }
    setvbuf(file_, nullptr, _IOFBF, 512 * 1024);

    ioStop_ = false;
    ioQueue_.clear();
    writerThread_ = std::thread(&Mp4Muxer::WriterThreadMain, this);

    if (!WriteInitialHeaderLocked()) {
        errorOut = "Failed to write initial MP4 ftyp/mdat header.";
        return false;
    }
    return true;
}

void Mp4Muxer::WriterThreadMain() {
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

bool Mp4Muxer::EnqueueDiskChunkLocked(std::vector<uint8_t>&& data, bool flushAfter) {
    if (file_ == nullptr || ioWriteFailed_.load(std::memory_order_acquire)) {
        return false;
    }
    if (data.empty()) {
        return true;
    }
    const size_t n = data.size();
    logicalFileOffset_ += static_cast<uint64_t>(n);
    bytesWritten_.fetch_add(n, std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lk(ioMutex_);
        ioQueue_.push_back(DiskChunk{ std::move(data), flushAfter });
    }
    ioCv_.notify_one();
    return true;
}

bool Mp4Muxer::WriteInitialHeaderLocked() {
    std::vector<uint8_t> header;
    header.reserve(48);

    // ftyp box: isom / iso2 / (hvc1 | avc1) / mp41
    std::vector<uint8_t> ftypBody;
    AppendFourCC(ftypBody, "isom");
    AppendBe32(ftypBody, 0x00000200u);
    AppendFourCC(ftypBody, "isom");
    AppendFourCC(ftypBody, "iso2");
    AppendFourCC(ftypBody, (config_.codec == VideoCodec::HEVC) ? "hvc1" : "avc1");
    AppendFourCC(ftypBody, "mp41");
    AppendBox(header, WrapBox("ftyp", ftypBody));

    // 64-bit mdat header (size = 1, "mdat", uint64_t largesize patched on Finalize).
    // Supports arbitrarily large (>4 GB) recordings cleanly with zero container overflow.
    mdatHeaderOffset_ = static_cast<uint64_t>(header.size());
    AppendBe32(header, 1u);
    AppendFourCC(header, "mdat");
    AppendBe64(header, 16ULL); // patched in Finalize()
    mdatDataStartOffset_ = static_cast<uint64_t>(header.size());

    return EnqueueDiskChunkLocked(std::move(header), false);
}

bool Mp4Muxer::WriteVideoPacket(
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

    if (!codecConfigReady_) {
        // Prefer parameter sets from the live bitstream (includes runtime BT.709 VUI),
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
        const bool built = (config_.codec == VideoCodec::HEVC)
            ? BuildHevcDecoderConfig(codecConfig_, videoDecoderConfig_)
            : BuildAvcDecoderConfig(codecConfig_, videoDecoderConfig_);
        if (!built) {
            return false;
        }
        codecConfigReady_ = true;
    }

    bool nalKeyFrame = false;
    std::vector<uint8_t> payload = AnnexBToLengthPrefixed(config_.codec, annexBData, size, &nalKeyFrame);
    if (payload.empty()) {
        return true;
    }
    const bool isKeyFrame = isKeyFrameHint || nalKeyFrame;

    SampleRecord rec{};
    rec.offset = logicalFileOffset_;
    rec.size = static_cast<uint32_t>(payload.size());
    rec.pts100ns = std::max<int64_t>(0, pts100ns);
    rec.isKeyFrame = isKeyFrame;

    if (!EnqueueDiskChunkLocked(std::move(payload), isKeyFrame)) {
        return false;
    }

    videoSamples_.push_back(rec);
    videoPackets_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool Mp4Muxer::WriteAudioPacket(
    const uint8_t* aacData,
    size_t size,
    int64_t pts100ns) {
    if (!config_.hasAudio || aacData == nullptr || size == 0) {
        return true;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (file_ == nullptr || finalized_) {
        return false;
    }

    std::vector<uint8_t> payload(aacData, aacData + size);

    SampleRecord rec{};
    rec.offset = logicalFileOffset_;
    rec.size = static_cast<uint32_t>(payload.size());
    rec.pts100ns = std::max<int64_t>(0, pts100ns);
    rec.isKeyFrame = true;

    if (!EnqueueDiskChunkLocked(std::move(payload), false)) {
        return false;
    }

    audioSamples_.push_back(rec);
    audioPackets_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

std::vector<uint8_t> Mp4Muxer::BuildMoovBoxLocked() const {
    const uint32_t fps = std::max<uint32_t>(1u, config_.fps);
    const uint32_t defaultVideoDelta = std::max<uint32_t>(1u, kVideoTimescale / fps);
    const bool writeAudioTrack = config_.hasAudio && !audioSamples_.empty();

    // Shared t=0 timeline epoch across video and audio tracks for sub-millisecond A/V sync.
    int64_t basePts100ns = videoSamples_.front().pts100ns;
    if (writeAudioTrack) {
        basePts100ns = std::min(basePts100ns, audioSamples_.front().pts100ns);
    }

    // 1. Compute video stts deltas in 90 kHz ticks from monotonic PTS.
    struct SttsEntry {
        uint32_t count = 0;
        uint32_t delta = 0;
    };
    std::vector<SttsEntry> videoStts;
    std::vector<uint32_t> videoKeyIndices;
    uint64_t totalVideoTicks = 0;

    std::vector<int64_t> videoPtsTicks(videoSamples_.size());
    for (size_t i = 0; i < videoSamples_.size(); ++i) {
        int64_t t = ToTicks(videoSamples_[i].pts100ns - basePts100ns, kVideoTimescale);
        if (i > 0 && t <= videoPtsTicks[i - 1]) {
            t = videoPtsTicks[i - 1] + 1;
        }
        videoPtsTicks[i] = t;
        if (videoSamples_[i].isKeyFrame) {
            videoKeyIndices.push_back(static_cast<uint32_t>(i + 1)); // 1-based sample number
        }
    }

    for (size_t i = 0; i < videoSamples_.size(); ++i) {
        uint32_t delta = defaultVideoDelta;
        if (i + 1 < videoSamples_.size()) {
            const int64_t diff = videoPtsTicks[i + 1] - videoPtsTicks[i];
            delta = static_cast<uint32_t>(std::max<int64_t>(1LL, diff));
        }
        totalVideoTicks += delta;
        if (!videoStts.empty() && videoStts.back().delta == delta) {
            ++videoStts.back().count;
        } else {
            videoStts.push_back(SttsEntry{ 1u, delta });
        }
    }

    const uint64_t videoDelayTicks = static_cast<uint64_t>(std::max<int64_t>(0LL, videoPtsTicks.front()));
    const uint64_t videoTrackMovieDur = videoDelayTicks + totalVideoTicks;

    // 2. Compute audio stts deltas in 48 kHz sample ticks (sample-exact 1024 ticks per AAC-LC frame,
    //    only adjusting on >100 ms device-disconnect discontinuities).
    std::vector<SttsEntry> audioStts;
    uint64_t totalAudioTicks = 0;
    uint64_t audioDelayMovieTicks = 0;
    uint64_t audioTrackMovieDur = 0;
    const uint32_t audioTimescale = std::max<uint32_t>(1u, config_.audioSampleRate);

    if (writeAudioTrack) {
        audioDelayMovieTicks = static_cast<uint64_t>(
            std::max<int64_t>(0LL, ToTicks(audioSamples_.front().pts100ns - basePts100ns, kMovieTimescale)));

        for (size_t i = 0; i < audioSamples_.size(); ++i) {
            uint32_t delta = kAacFrameSamples;
            if (i + 1 < audioSamples_.size()) {
                const int64_t gap100ns = audioSamples_[i + 1].pts100ns - audioSamples_[i].pts100ns;
                if (gap100ns > 1'000'000LL) { // > 100 ms genuine headset-reconnect gap
                    const int64_t gapSamples = ToTicks(gap100ns, audioTimescale);
                    if (gapSamples > static_cast<int64_t>(kAacFrameSamples)) {
                        delta = static_cast<uint32_t>(gapSamples);
                    }
                }
            }
            totalAudioTicks += delta;
            if (!audioStts.empty() && audioStts.back().delta == delta) {
                ++audioStts.back().count;
            } else {
                audioStts.push_back(SttsEntry{ 1u, delta });
            }
        }

        const uint64_t audioPlaybackMovieTicks =
            (totalAudioTicks * kMovieTimescale + audioTimescale / 2) / audioTimescale;
        audioTrackMovieDur = audioDelayMovieTicks + audioPlaybackMovieTicks;
    }

    const uint64_t movieDuration = std::max(videoTrackMovieDur, audioTrackMovieDur);

    // --- mvhd (version 1) ---
    std::vector<uint8_t> mvhdBody;
    AppendBe64(mvhdBody, 0); // creation_time
    AppendBe64(mvhdBody, 0); // modification_time
    AppendBe32(mvhdBody, kMovieTimescale);
    AppendBe64(mvhdBody, movieDuration);
    AppendBe32(mvhdBody, 0x00010000u); // rate = 1.0
    AppendBe16(mvhdBody, 0x0100u);     // volume = 1.0
    AppendZeros(mvhdBody, 10);         // reserved
    AppendUnityMatrix(mvhdBody);
    AppendZeros(mvhdBody, 24);         // pre_defined
    AppendBe32(mvhdBody, writeAudioTrack ? 3u : 2u); // next_track_ID
    std::vector<uint8_t> mvhdBox = WrapFullBox("mvhd", 1, 0, mvhdBody);

    // --- Video trak (ID = 1) ---
    std::vector<uint8_t> vTkhdBody;
    AppendBe64(vTkhdBody, 0); // creation_time
    AppendBe64(vTkhdBody, 0); // modification_time
    AppendBe32(vTkhdBody, 1u); // track_ID
    AppendBe32(vTkhdBody, 0u); // reserved
    AppendBe64(vTkhdBody, videoTrackMovieDur);
    AppendZeros(vTkhdBody, 8); // reserved
    AppendBe16(vTkhdBody, 0);  // layer
    AppendBe16(vTkhdBody, 0);  // alternate_group
    AppendBe16(vTkhdBody, 0);  // volume (video = 0)
    AppendBe16(vTkhdBody, 0);  // reserved
    AppendUnityMatrix(vTkhdBody);
    AppendBe32(vTkhdBody, config_.width << 16);
    AppendBe32(vTkhdBody, config_.height << 16);
    std::vector<uint8_t> vTkhdBox = WrapFullBox("tkhd", 1, 0x000003u, vTkhdBody);

    std::vector<uint8_t> vMdhdBody;
    AppendBe64(vMdhdBody, 0);
    AppendBe64(vMdhdBody, 0);
    AppendBe32(vMdhdBody, kVideoTimescale);
    AppendBe64(vMdhdBody, totalVideoTicks);
    AppendBe16(vMdhdBody, 0x55C4u); // "und"
    AppendBe16(vMdhdBody, 0);
    std::vector<uint8_t> vMdhdBox = WrapFullBox("mdhd", 1, 0, vMdhdBody);

    std::vector<uint8_t> vHdlrBox = BuildHdlrBox("vide", "VideoHandler");

    std::vector<uint8_t> vmhdBody(8, 0);
    std::vector<uint8_t> vmhdBox = WrapFullBox("vmhd", 0, 0x000001u, vmhdBody);

    // VisualSampleEntry: hvc1 or avc1 + hvcC/avcC + colr(BT.709 limited) + pasp(1:1)
    std::vector<uint8_t> vEntryBody;
    AppendZeros(vEntryBody, 6);
    AppendBe16(vEntryBody, 1); // data_reference_index
    AppendZeros(vEntryBody, 16);
    AppendBe16(vEntryBody, static_cast<uint16_t>(config_.width));
    AppendBe16(vEntryBody, static_cast<uint16_t>(config_.height));
    AppendBe32(vEntryBody, 0x00480000u); // 72 dpi
    AppendBe32(vEntryBody, 0x00480000u);
    AppendBe32(vEntryBody, 0);
    AppendBe16(vEntryBody, 1); // frame_count
    AppendZeros(vEntryBody, 32); // compressorname
    AppendBe16(vEntryBody, 0x0018u); // depth = 24
    AppendBe16(vEntryBody, 0xFFFFu); // pre_defined = -1

    AppendBox(vEntryBody, WrapBox((config_.codec == VideoCodec::HEVC) ? "hvcC" : "avcC", videoDecoderConfig_));

    // colr (nclx BT.709 limited-range TV)
    std::vector<uint8_t> colrBody;
    AppendFourCC(colrBody, "nclx");
    AppendBe16(colrBody, 1); // colour_primaries = BT.709
    AppendBe16(colrBody, 1); // transfer_characteristics = BT.709
    AppendBe16(colrBody, 1); // matrix_coefficients = BT.709
    AppendU8(colrBody, 0x00); // full_range_flag = 0 (limited range)
    AppendBox(vEntryBody, WrapBox("colr", colrBody));

    // pasp (1:1 square pixel aspect ratio)
    std::vector<uint8_t> paspBody;
    AppendBe32(paspBody, 1);
    AppendBe32(paspBody, 1);
    AppendBox(vEntryBody, WrapBox("pasp", paspBody));

    std::vector<uint8_t> vStsdBody;
    AppendBe32(vStsdBody, 1);
    AppendBox(vStsdBody, WrapBox((config_.codec == VideoCodec::HEVC) ? "hvc1" : "avc1", vEntryBody));
    std::vector<uint8_t> vStsdBox = WrapFullBox("stsd", 0, 0, vStsdBody);

    std::vector<uint8_t> vSttsBody;
    AppendBe32(vSttsBody, static_cast<uint32_t>(videoStts.size()));
    for (const auto& e : videoStts) {
        AppendBe32(vSttsBody, e.count);
        AppendBe32(vSttsBody, e.delta);
    }
    std::vector<uint8_t> vSttsBox = WrapFullBox("stts", 0, 0, vSttsBody);

    std::vector<uint8_t> vStssBox;
    if (!videoKeyIndices.empty()) {
        std::vector<uint8_t> vStssBody;
        AppendBe32(vStssBody, static_cast<uint32_t>(videoKeyIndices.size()));
        for (uint32_t idx : videoKeyIndices) {
            AppendBe32(vStssBody, idx);
        }
        vStssBox = WrapFullBox("stss", 0, 0, vStssBody);
    }

    std::vector<uint8_t> stscBody;
    AppendBe32(stscBody, 1);
    AppendBe32(stscBody, 1); // first_chunk
    AppendBe32(stscBody, 1); // samples_per_chunk
    AppendBe32(stscBody, 1); // sample_description_index
    std::vector<uint8_t> stscBox = WrapFullBox("stsc", 0, 0, stscBody);

    std::vector<uint8_t> vStszBody;
    vStszBody.reserve(8 + videoSamples_.size() * 4);
    AppendBe32(vStszBody, 0); // variable sample sizes
    AppendBe32(vStszBody, static_cast<uint32_t>(videoSamples_.size()));
    for (const auto& s : videoSamples_) {
        AppendBe32(vStszBody, s.size);
    }
    std::vector<uint8_t> vStszBox = WrapFullBox("stsz", 0, 0, vStszBody);

    std::vector<uint8_t> vCo64Body;
    vCo64Body.reserve(4 + videoSamples_.size() * 8);
    AppendBe32(vCo64Body, static_cast<uint32_t>(videoSamples_.size()));
    for (const auto& s : videoSamples_) {
        AppendBe64(vCo64Body, s.offset);
    }
    std::vector<uint8_t> vCo64Box = WrapFullBox("co64", 0, 0, vCo64Body);

    std::vector<uint8_t> vStblBody;
    AppendBox(vStblBody, vStsdBox);
    AppendBox(vStblBody, vSttsBox);
    if (!vStssBox.empty()) AppendBox(vStblBody, vStssBox);
    AppendBox(vStblBody, stscBox);
    AppendBox(vStblBody, vStszBox);
    AppendBox(vStblBody, vCo64Box);

    std::vector<uint8_t> vMinfBody;
    AppendBox(vMinfBody, vmhdBox);
    AppendBox(vMinfBody, BuildDinfBox());
    AppendBox(vMinfBody, WrapBox("stbl", vStblBody));

    std::vector<uint8_t> vMdiaBody;
    AppendBox(vMdiaBody, vMdhdBox);
    AppendBox(vMdiaBody, vHdlrBox);
    AppendBox(vMdiaBody, WrapBox("minf", vMinfBody));

    std::vector<uint8_t> vTrakBody;
    AppendBox(vTrakBody, vTkhdBox);
    if (videoDelayTicks > 0) {
        AppendBox(vTrakBody, BuildEdtsBox(videoDelayTicks, totalVideoTicks));
    }
    AppendBox(vTrakBody, WrapBox("mdia", vMdiaBody));
    std::vector<uint8_t> vTrakBox = WrapBox("trak", vTrakBody);

    // --- Assemble moov ---
    std::vector<uint8_t> moovBody;
    AppendBox(moovBody, mvhdBox);
    AppendBox(moovBody, vTrakBox);

    // --- Audio trak (ID = 2, AAC-LC) ---
    if (writeAudioTrack) {
        std::vector<uint8_t> aTkhdBody;
        AppendBe64(aTkhdBody, 0);
        AppendBe64(aTkhdBody, 0);
        AppendBe32(aTkhdBody, 2u); // track_ID
        AppendBe32(aTkhdBody, 0u);
        AppendBe64(aTkhdBody, audioTrackMovieDur);
        AppendZeros(aTkhdBody, 8);
        AppendBe16(aTkhdBody, 0);
        AppendBe16(aTkhdBody, 1); // alternate_group = 1
        AppendBe16(aTkhdBody, 0x0100u); // volume = 1.0
        AppendBe16(aTkhdBody, 0);
        AppendUnityMatrix(aTkhdBody);
        AppendBe32(aTkhdBody, 0); // width
        AppendBe32(aTkhdBody, 0); // height
        std::vector<uint8_t> aTkhdBox = WrapFullBox("tkhd", 1, 0x000003u, aTkhdBody);

        std::vector<uint8_t> aMdhdBody;
        AppendBe64(aMdhdBody, 0);
        AppendBe64(aMdhdBody, 0);
        AppendBe32(aMdhdBody, audioTimescale);
        AppendBe64(aMdhdBody, totalAudioTicks);
        AppendBe16(aMdhdBody, 0x55C4u); // "und"
        AppendBe16(aMdhdBody, 0);
        std::vector<uint8_t> aMdhdBox = WrapFullBox("mdhd", 1, 0, aMdhdBody);

        std::vector<uint8_t> aHdlrBox = BuildHdlrBox("soun", "SoundHandler");

        std::vector<uint8_t> smhdBody(4, 0);
        std::vector<uint8_t> smhdBox = WrapFullBox("smhd", 0, 0, smhdBody);

        std::vector<uint8_t> mp4aBody;
        AppendZeros(mp4aBody, 6);
        AppendBe16(mp4aBody, 1); // data_reference_index
        AppendZeros(mp4aBody, 8);
        AppendBe16(mp4aBody, config_.audioChannels);
        AppendBe16(mp4aBody, 16); // sampleSize
        AppendBe16(mp4aBody, 0);  // pre_defined
        AppendBe16(mp4aBody, 0);  // reserved
        AppendBe32(mp4aBody, audioTimescale << 16);
        AppendBox(mp4aBody, BuildEsdsBox(config_.audioSpecificConfig, config_.audioBitrateBps));

        std::vector<uint8_t> aStsdBody;
        AppendBe32(aStsdBody, 1);
        AppendBox(aStsdBody, WrapBox("mp4a", mp4aBody));
        std::vector<uint8_t> aStsdBox = WrapFullBox("stsd", 0, 0, aStsdBody);

        std::vector<uint8_t> aSttsBody;
        AppendBe32(aSttsBody, static_cast<uint32_t>(audioStts.size()));
        for (const auto& e : audioStts) {
            AppendBe32(aSttsBody, e.count);
            AppendBe32(aSttsBody, e.delta);
        }
        std::vector<uint8_t> aSttsBox = WrapFullBox("stts", 0, 0, aSttsBody);

        std::vector<uint8_t> aStszBody;
        aStszBody.reserve(8 + audioSamples_.size() * 4);
        AppendBe32(aStszBody, 0);
        AppendBe32(aStszBody, static_cast<uint32_t>(audioSamples_.size()));
        for (const auto& s : audioSamples_) {
            AppendBe32(aStszBody, s.size);
        }
        std::vector<uint8_t> aStszBox = WrapFullBox("stsz", 0, 0, aStszBody);

        std::vector<uint8_t> aCo64Body;
        aCo64Body.reserve(4 + audioSamples_.size() * 8);
        AppendBe32(aCo64Body, static_cast<uint32_t>(audioSamples_.size()));
        for (const auto& s : audioSamples_) {
            AppendBe64(aCo64Body, s.offset);
        }
        std::vector<uint8_t> aCo64Box = WrapFullBox("co64", 0, 0, aCo64Body);

        std::vector<uint8_t> aStblBody;
        AppendBox(aStblBody, aStsdBox);
        AppendBox(aStblBody, aSttsBox);
        AppendBox(aStblBody, stscBox);
        AppendBox(aStblBody, aStszBox);
        AppendBox(aStblBody, aCo64Box);

        std::vector<uint8_t> aMinfBody;
        AppendBox(aMinfBody, smhdBox);
        AppendBox(aMinfBody, BuildDinfBox());
        AppendBox(aMinfBody, WrapBox("stbl", aStblBody));

        std::vector<uint8_t> aMdiaBody;
        AppendBox(aMdiaBody, aMdhdBox);
        AppendBox(aMdiaBody, aHdlrBox);
        AppendBox(aMdiaBody, WrapBox("minf", aMinfBody));

        std::vector<uint8_t> aTrakBody;
        AppendBox(aTrakBody, aTkhdBox);
        if (audioDelayMovieTicks > 0) {
            const uint64_t audioPlayMovieTicks =
                (totalAudioTicks * kMovieTimescale + audioTimescale / 2) / audioTimescale;
            AppendBox(aTrakBody, BuildEdtsBox(audioDelayMovieTicks, audioPlayMovieTicks));
        }
        AppendBox(aTrakBody, WrapBox("mdia", aMdiaBody));
        AppendBox(moovBody, WrapBox("trak", aTrakBody));
    }

    // --- udta / meta / ©too writing tool metadata ---
    const std::string writingApp =
        config_.writingApp.empty() ? "DualAMDRec 2.1.0 (DXGI + AMF)" : config_.writingApp;
    AppendBox(moovBody, BuildUdtaWritingAppBox(writingApp));

    return WrapBox("moov", moovBody);
}

bool Mp4Muxer::Finalize(std::string& errorOut) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (finalized_) {
        return true;
    }
    finalized_ = true;

    if (file_ == nullptr) {
        return true;
    }

    // Drain & stop async disk writer thread before patching mdat size and appending moov.
    {
        std::lock_guard<std::mutex> ioLk(ioMutex_);
        ioStop_ = true;
    }
    ioCv_.notify_all();
    if (writerThread_.joinable()) {
        writerThread_.join();
    }

    if (ioWriteFailed_.load(std::memory_order_acquire)) {
        std::fclose(file_);
        file_ = nullptr;
        errorOut = "Disk write error while writing MP4 media data.";
        return false;
    }

    if (!codecConfigReady_ || videoSamples_.empty()) {
        std::fclose(file_);
        file_ = nullptr;
        errorOut = "No video frames with codec parameter sets were received; MP4 file has no tracks.";
        return false;
    }

    // Compute exact 64-bit mdat box size and write moov box right after mdat.
    std::fflush(file_);
    const int64_t mdatEndOffset = _ftelli64(file_);
    if (mdatEndOffset < static_cast<int64_t>(mdatDataStartOffset_)) {
        std::fclose(file_);
        file_ = nullptr;
        errorOut = "Invalid MP4 file offset during finalization.";
        return false;
    }

    const uint64_t mdatBoxSize = static_cast<uint64_t>(mdatEndOffset) - mdatHeaderOffset_;
    std::vector<uint8_t> moov = BuildMoovBoxLocked();

    bool writeOk = (std::fwrite(moov.data(), 1, moov.size(), file_) == moov.size());
    if (writeOk) {
        bytesWritten_.fetch_add(moov.size(), std::memory_order_relaxed);
    }

    // Patch 64-bit mdat largesize field at mdatHeaderOffset_ + 8
    if (writeOk && _fseeki64(file_, static_cast<int64_t>(mdatHeaderOffset_ + 8), SEEK_SET) == 0) {
        std::vector<uint8_t> sz8;
        AppendBe64(sz8, mdatBoxSize);
        writeOk = (std::fwrite(sz8.data(), 1, sz8.size(), file_) == sz8.size());
    } else {
        writeOk = false;
    }

    std::fflush(file_);
    std::fclose(file_);
    file_ = nullptr;

    if (!writeOk) {
        errorOut = "Failed to finalize MP4 moov/mdat headers.";
        return false;
    }
    return true;
}

} // namespace dualamd
