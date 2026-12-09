#include "mux/nal_parser.hpp"

#include <algorithm>
#include <cstring>

namespace dualamd {

namespace {

class BitReader {
public:
    BitReader(const uint8_t* data, size_t size) : data_(data), bitSize_(size * 8) {}

    bool HasBits(size_t n) const { return bitPos_ + n <= bitSize_; }

    uint32_t ReadBit() {
        if (bitPos_ >= bitSize_) return 0;
        uint32_t val = (data_[bitPos_ >> 3] >> (7 - (bitPos_ & 7))) & 1u;
        ++bitPos_;
        return val;
    }

    uint64_t ReadBits(size_t n) {
        uint64_t val = 0;
        for (size_t i = 0; i < n; ++i) {
            val = (val << 1) | ReadBit();
        }
        return val;
    }

    void SkipBits(size_t n) {
        bitPos_ = std::min(bitSize_, bitPos_ + n);
    }

    uint32_t ReadUE() {
        size_t zeros = 0;
        while (bitPos_ < bitSize_ && ReadBit() == 0) {
            ++zeros;
            if (zeros > 31) return 0;
        }
        if (zeros == 0) return 0;
        uint32_t suffix = static_cast<uint32_t>(ReadBits(zeros));
        return ((1u << zeros) - 1u) + suffix;
    }

private:
    const uint8_t* data_ = nullptr;
    size_t bitSize_ = 0;
    size_t bitPos_ = 0;
};

struct HevcSpsInfo {
    uint8_t generalProfileSpace = 0;
    uint8_t generalTierFlag = 0;
    uint8_t generalProfileIdc = 1; // Main
    uint32_t generalProfileCompatibilityFlags = 0x60000000u;
    uint8_t generalConstraintIndicatorFlags[6] = { 0x90, 0x00, 0x00, 0x00, 0x00, 0x00 };
    uint8_t generalLevelIdc = 123; // Level 4.1
    uint8_t chromaFormatIdc = 1;   // 4:2:0
    uint8_t bitDepthLumaMinus8 = 0;
    uint8_t bitDepthChromaMinus8 = 0;
    uint8_t maxSubLayersMinus1 = 0;
    uint8_t temporalIdNested = 1;
};

bool ParseHevcSps(const std::vector<uint8_t>& spsNal, HevcSpsInfo& info) {
    if (spsNal.size() < 4) {
        return false;
    }
    // Skip 2-byte HEVC NAL unit header before removing emulation prevention bytes.
    std::vector<uint8_t> rbsp = RemoveEmulationPrevention(spsNal.data() + 2, spsNal.size() - 2);
    BitReader br(rbsp.data(), rbsp.size());
    if (!br.HasBits(8 + 96)) {
        return false;
    }

    br.SkipBits(4); // sps_video_parameter_set_id
    info.maxSubLayersMinus1 = static_cast<uint8_t>(br.ReadBits(3));
    info.temporalIdNested = static_cast<uint8_t>(br.ReadBit());

    // profile_tier_level(1, maxSubLayersMinus1)
    info.generalProfileSpace = static_cast<uint8_t>(br.ReadBits(2));
    info.generalTierFlag = static_cast<uint8_t>(br.ReadBit());
    info.generalProfileIdc = static_cast<uint8_t>(br.ReadBits(5));
    info.generalProfileCompatibilityFlags = static_cast<uint32_t>(br.ReadBits(32));
    for (int i = 0; i < 6; ++i) {
        info.generalConstraintIndicatorFlags[i] = static_cast<uint8_t>(br.ReadBits(8));
    }
    info.generalLevelIdc = static_cast<uint8_t>(br.ReadBits(8));

    if (info.maxSubLayersMinus1 > 0) {
        bool subProfilePresent[8]{};
        bool subLevelPresent[8]{};
        for (uint8_t i = 0; i < info.maxSubLayersMinus1; ++i) {
            subProfilePresent[i] = (br.ReadBit() != 0);
            subLevelPresent[i] = (br.ReadBit() != 0);
        }
        for (uint8_t i = info.maxSubLayersMinus1; i < 8; ++i) {
            br.SkipBits(2); // reserved_zero_2bits
        }
        for (uint8_t i = 0; i < info.maxSubLayersMinus1; ++i) {
            if (subProfilePresent[i]) {
                br.SkipBits(88);
            }
            if (subLevelPresent[i]) {
                br.SkipBits(8);
            }
        }
    }

    (void)br.ReadUE(); // sps_seq_parameter_set_id
    uint32_t chromaFmt = br.ReadUE();
    if (chromaFmt <= 3) {
        info.chromaFormatIdc = static_cast<uint8_t>(chromaFmt);
    }
    if (chromaFmt == 3) {
        br.SkipBits(1); // separate_colour_plane_flag
    }
    (void)br.ReadUE(); // pic_width_in_luma_samples
    (void)br.ReadUE(); // pic_height_in_luma_samples
    if (br.ReadBit() != 0) {
        // conformance_window_flag
        (void)br.ReadUE();
        (void)br.ReadUE();
        (void)br.ReadUE();
        (void)br.ReadUE();
    }
    uint32_t bdLuma = br.ReadUE();
    uint32_t bdChroma = br.ReadUE();
    if (bdLuma <= 7) info.bitDepthLumaMinus8 = static_cast<uint8_t>(bdLuma);
    if (bdChroma <= 7) info.bitDepthChromaMinus8 = static_cast<uint8_t>(bdChroma);
    return true;
}

inline void AppendBe16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

inline void AppendBe32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

} // namespace

std::vector<NalUnitView> SplitAnnexBNalus(const uint8_t* data, size_t size) {
    std::vector<NalUnitView> nalus;
    if (data == nullptr || size < 3) {
        return nalus;
    }

    auto findStartCode = [&](size_t from, size_t& scPos, size_t& scLen) -> bool {
        for (size_t i = from; i + 2 < size; ++i) {
            if (data[i] == 0x00 && data[i + 1] == 0x00) {
                if (data[i + 2] == 0x01) {
                    scPos = i;
                    scLen = 3;
                    return true;
                }
                if (i + 3 < size && data[i + 2] == 0x00 && data[i + 3] == 0x01) {
                    scPos = i;
                    scLen = 4;
                    return true;
                }
            }
        }
        return false;
    };

    size_t scPos = 0;
    size_t scLen = 0;
    if (!findStartCode(0, scPos, scLen)) {
        return nalus;
    }

    while (true) {
        const size_t nalStart = scPos + scLen;
        size_t nextPos = 0;
        size_t nextLen = 0;
        bool hasNext = findStartCode(nalStart, nextPos, nextLen);
        size_t nalEnd = hasNext ? nextPos : size;

        // Trim any trailing zero padding immediately preceding the next start code.
        while (nalEnd > nalStart && data[nalEnd - 1] == 0x00 && hasNext) {
            --nalEnd;
        }

        if (nalEnd > nalStart) {
            nalus.push_back(NalUnitView{ data + nalStart, nalEnd - nalStart });
        }

        if (!hasNext) {
            break;
        }
        scPos = nextPos;
        scLen = nextLen;
    }

    return nalus;
}

std::vector<uint8_t> RemoveEmulationPrevention(const uint8_t* data, size_t size) {
    std::vector<uint8_t> out;
    out.reserve(size);
    size_t i = 0;
    while (i < size) {
        if (i + 2 < size && data[i] == 0x00 && data[i + 1] == 0x00 && data[i + 2] == 0x03) {
            out.push_back(0x00);
            out.push_back(0x00);
            i += 3;
        } else {
            out.push_back(data[i]);
            ++i;
        }
    }
    return out;
}

void ExtractParameterSets(
    VideoCodec codec,
    const uint8_t* annexBData,
    size_t size,
    CodecConfigData& outConfig) {
    const auto nalus = SplitAnnexBNalus(annexBData, size);
    for (const auto& nal : nalus) {
        if (nal.size == 0) continue;
        if (codec == VideoCodec::HEVC) {
            const uint8_t nalType = static_cast<uint8_t>((nal.data[0] >> 1) & 0x3F);
            if (nalType == 32 && outConfig.vps.empty()) {
                outConfig.vps.assign(nal.data, nal.data + nal.size);
            } else if (nalType == 33 && outConfig.sps.empty()) {
                outConfig.sps.assign(nal.data, nal.data + nal.size);
            } else if (nalType == 34 && outConfig.pps.empty()) {
                outConfig.pps.assign(nal.data, nal.data + nal.size);
            }
        } else {
            const uint8_t nalType = static_cast<uint8_t>(nal.data[0] & 0x1F);
            if (nalType == 7 && outConfig.sps.empty()) {
                outConfig.sps.assign(nal.data, nal.data + nal.size);
            } else if (nalType == 8 && outConfig.pps.empty()) {
                outConfig.pps.assign(nal.data, nal.data + nal.size);
            }
        }
    }
}

bool IsAnnexBKeyFrame(VideoCodec codec, const uint8_t* annexBData, size_t size) {
    const auto nalus = SplitAnnexBNalus(annexBData, size);
    for (const auto& nal : nalus) {
        if (nal.size == 0) continue;
        if (codec == VideoCodec::HEVC) {
            const uint8_t nalType = static_cast<uint8_t>((nal.data[0] >> 1) & 0x3F);
            if (nalType == 19 || nalType == 20 || nalType == 21) {
                return true;
            }
        } else {
            const uint8_t nalType = static_cast<uint8_t>(nal.data[0] & 0x1F);
            if (nalType == 5) {
                return true;
            }
        }
    }
    return false;
}

bool BuildAvcDecoderConfig(
    const CodecConfigData& cfg,
    std::vector<uint8_t>& outAvcc) {
    if (cfg.sps.size() < 4 || cfg.pps.empty()) {
        return false;
    }
    outAvcc.clear();
    outAvcc.reserve(16 + cfg.sps.size() + cfg.pps.size());

    const uint8_t profileIdc = cfg.sps[1];
    const uint8_t profileCompat = cfg.sps[2];
    const uint8_t levelIdc = cfg.sps[3];

    outAvcc.push_back(0x01);         // configurationVersion
    outAvcc.push_back(profileIdc);   // AVCProfileIndication
    outAvcc.push_back(profileCompat);// profile_compatibility
    outAvcc.push_back(levelIdc);     // AVCLevelIndication
    outAvcc.push_back(0xFF);         // reserved (6 bits = 1) + lengthSizeMinusOne = 3 (4-byte lengths)
    outAvcc.push_back(0xE1);         // reserved (3 bits = 1) + numOfSequenceParameterSets = 1
    AppendBe16(outAvcc, static_cast<uint16_t>(cfg.sps.size()));
    outAvcc.insert(outAvcc.end(), cfg.sps.begin(), cfg.sps.end());

    outAvcc.push_back(0x01);         // numOfPictureParameterSets = 1
    AppendBe16(outAvcc, static_cast<uint16_t>(cfg.pps.size()));
    outAvcc.insert(outAvcc.end(), cfg.pps.begin(), cfg.pps.end());

    // ISO/IEC 14496-15 High profile extension (4:2:0, 8-bit luma/chroma)
    if (profileIdc == 100 || profileIdc == 110 || profileIdc == 122 || profileIdc == 144) {
        outAvcc.push_back(0xFD); // 0xFC | chroma_format_idc (1 = 4:2:0)
        outAvcc.push_back(0xF8); // 0xF8 | bit_depth_luma_minus8 (0)
        outAvcc.push_back(0xF8); // 0xF8 | bit_depth_chroma_minus8 (0)
        outAvcc.push_back(0x00); // numOfSequenceParameterSetExt = 0
    }

    return true;
}

bool BuildHevcDecoderConfig(
    const CodecConfigData& cfg,
    std::vector<uint8_t>& outHvcc) {
    if (cfg.vps.empty() || cfg.sps.size() < 4 || cfg.pps.empty()) {
        return false;
    }

    HevcSpsInfo spsInfo{};
    ParseHevcSps(cfg.sps, spsInfo);

    outHvcc.clear();
    outHvcc.reserve(38 + cfg.vps.size() + cfg.sps.size() + cfg.pps.size());

    outHvcc.push_back(0x01); // configurationVersion
    outHvcc.push_back(static_cast<uint8_t>(
        ((spsInfo.generalProfileSpace & 0x03) << 6) |
        ((spsInfo.generalTierFlag & 0x01) << 5) |
        (spsInfo.generalProfileIdc & 0x1F)));
    AppendBe32(outHvcc, spsInfo.generalProfileCompatibilityFlags);
    for (int i = 0; i < 6; ++i) {
        outHvcc.push_back(spsInfo.generalConstraintIndicatorFlags[i]);
    }
    outHvcc.push_back(spsInfo.generalLevelIdc);
    AppendBe16(outHvcc, 0xF000u); // reserved (4 bits = 1) + min_spatial_segmentation_idc (0)
    outHvcc.push_back(0xFC);      // reserved (6 bits = 1) + parallelismType (0)
    outHvcc.push_back(static_cast<uint8_t>(0xFC | (spsInfo.chromaFormatIdc & 0x03)));
    outHvcc.push_back(static_cast<uint8_t>(0xF8 | (spsInfo.bitDepthLumaMinus8 & 0x07)));
    outHvcc.push_back(static_cast<uint8_t>(0xF8 | (spsInfo.bitDepthChromaMinus8 & 0x07)));
    AppendBe16(outHvcc, 0x0000u); // avgFrameRate = 0 (unspecified)

    const uint8_t numTemporalLayers = static_cast<uint8_t>((spsInfo.maxSubLayersMinus1 + 1) & 0x07);
    const uint8_t byte21 = static_cast<uint8_t>(
        (0u << 6) |                               // constantFrameRate = 0
        (numTemporalLayers << 3) |                // numTemporalLayers
        ((spsInfo.temporalIdNested & 0x01) << 2) |
        0x03u);                                   // lengthSizeMinusOne = 3 (4-byte NALU lengths)
    outHvcc.push_back(byte21);
    outHvcc.push_back(0x03); // numOfArrays = 3 (VPS, SPS, PPS)

    auto writeArray = [&](uint8_t nalType, const std::vector<uint8_t>& nal) {
        outHvcc.push_back(static_cast<uint8_t>(0x80u | (nalType & 0x3Fu))); // array_completeness=1
        AppendBe16(outHvcc, 1);
        AppendBe16(outHvcc, static_cast<uint16_t>(nal.size()));
        outHvcc.insert(outHvcc.end(), nal.begin(), nal.end());
    };

    writeArray(32, cfg.vps);
    writeArray(33, cfg.sps);
    writeArray(34, cfg.pps);
    return true;
}

std::vector<uint8_t> AnnexBToLengthPrefixed(
    VideoCodec codec,
    const uint8_t* annexBData,
    size_t size,
    bool* outHasKeyFrame) {
    std::vector<uint8_t> out;
    out.reserve(size + 16);
    bool keyFrame = false;

    const auto nalus = SplitAnnexBNalus(annexBData, size);
    for (const auto& nal : nalus) {
        if (nal.size == 0) continue;

        if (codec == VideoCodec::HEVC) {
            const uint8_t nalType = static_cast<uint8_t>((nal.data[0] >> 1) & 0x3F);
            // Strip parameter sets (VPS/SPS/PPS) and AUD from sample payloads.
            if (nalType == 32 || nalType == 33 || nalType == 34 || nalType == 35) {
                continue;
            }
            if (nalType == 19 || nalType == 20 || nalType == 21) {
                keyFrame = true;
            }
        } else {
            const uint8_t nalType = static_cast<uint8_t>(nal.data[0] & 0x1F);
            // Strip SPS/PPS and AUD from sample payloads.
            if (nalType == 7 || nalType == 8 || nalType == 9) {
                continue;
            }
            if (nalType == 5) {
                keyFrame = true;
            }
        }

        AppendBe32(out, static_cast<uint32_t>(nal.size));
        out.insert(out.end(), nal.data, nal.data + nal.size);
    }

    if (outHasKeyFrame != nullptr) {
        *outHasKeyFrame = keyFrame;
    }
    return out;
}

} // namespace dualamd
