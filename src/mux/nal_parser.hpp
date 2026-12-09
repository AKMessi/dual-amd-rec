#pragma once

#include "common/cli_options.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace dualamd {

struct NalUnitView {
    const uint8_t* data = nullptr;
    size_t size = 0;
};

struct CodecConfigData {
    std::vector<uint8_t> vps; // HEVC only
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;

    bool IsComplete(VideoCodec codec) const {
        if (codec == VideoCodec::HEVC) {
            return !vps.empty() && !sps.empty() && !pps.empty();
        }
        return !sps.empty() && !pps.empty();
    }
};

// Splits an Annex-B bitstream (3-byte or 4-byte start codes) into individual NAL units (without start codes).
std::vector<NalUnitView> SplitAnnexBNalus(const uint8_t* data, size_t size);

// Removes H.264/H.265 emulation prevention bytes (0x00 0x00 0x03 -> 0x00 0x00).
std::vector<uint8_t> RemoveEmulationPrevention(const uint8_t* data, size_t size);

// Extracts VPS (HEVC), SPS, and PPS NAL units from an Annex-B buffer into outConfig.
void ExtractParameterSets(
    VideoCodec codec,
    const uint8_t* annexBData,
    size_t size,
    CodecConfigData& outConfig);

// Returns true if the Annex-B packet contains an IDR (or HEVC CRA) keyframe NALU.
bool IsAnnexBKeyFrame(VideoCodec codec, const uint8_t* annexBData, size_t size);

// Builds an ISO/IEC 14496-15 AVCDecoderConfigurationRecord (avcC) for Matroska CodecPrivate.
bool BuildAvcDecoderConfig(
    const CodecConfigData& cfg,
    std::vector<uint8_t>& outAvcc);

// Builds an ISO/IEC 14496-15 HEVCDecoderConfigurationRecord (hvcC) for Matroska CodecPrivate.
bool BuildHevcDecoderConfig(
    const CodecConfigData& cfg,
    std::vector<uint8_t>& outHvcc);

// Converts an Annex-B access unit to 4-byte big-endian length-prefixed NALUs (AVCC/HVCC framing),
// stripping AUD and parameter set NALUs (which belong in CodecPrivate).
std::vector<uint8_t> AnnexBToLengthPrefixed(
    VideoCodec codec,
    const uint8_t* annexBData,
    size_t size,
    bool* outHasKeyFrame = nullptr);

} // namespace dualamd
