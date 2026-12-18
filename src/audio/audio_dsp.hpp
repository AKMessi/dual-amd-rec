#pragma once

#include <windows.h>
#include <objbase.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace dualamd {

enum class SrcSampleKind {
    Float32,
    Pcm16,
    Pcm24,
    Pcm32,
    Unsupported,
};

inline SrcSampleKind DetectSampleKind(const WAVEFORMATEX* wf) {
    if (wf == nullptr) return SrcSampleKind::Unsupported;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) {
        return SrcSampleKind::Float32;
    }
    if (wf->wFormatTag == WAVE_FORMAT_PCM) {
        if (wf->wBitsPerSample == 16) return SrcSampleKind::Pcm16;
        if (wf->wBitsPerSample == 24) return SrcSampleKind::Pcm24;
        if (wf->wBitsPerSample == 32) return SrcSampleKind::Pcm32;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        wf->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
        const auto* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        if (IsEqualGUID(wfe->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) && wf->wBitsPerSample == 32) {
            return SrcSampleKind::Float32;
        }
        if (IsEqualGUID(wfe->SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) {
            if (wf->wBitsPerSample == 16) return SrcSampleKind::Pcm16;
            if (wf->wBitsPerSample == 24) return SrcSampleKind::Pcm24;
            if (wf->wBitsPerSample == 32) return SrcSampleKind::Pcm32;
        }
    }
    return SrcSampleKind::Unsupported;
}

inline float SanitizeFloat(float v) {
    if (!std::isfinite(v)) return 0.0f;
    return std::clamp(v, -8.0f, 8.0f);
}

inline float ReadSampleFloat(const uint8_t* ptr, SrcSampleKind kind) {
    switch (kind) {
        case SrcSampleKind::Float32: {
            float v = 0.0f;
            std::memcpy(&v, ptr, sizeof(float));
            return SanitizeFloat(v);
        }
        case SrcSampleKind::Pcm16: {
            int16_t v = 0;
            std::memcpy(&v, ptr, sizeof(int16_t));
            return static_cast<float>(v) / 32768.0f;
        }
        case SrcSampleKind::Pcm24: {
            int32_t v = (static_cast<int32_t>(ptr[0]) << 8) |
                        (static_cast<int32_t>(ptr[1]) << 16) |
                        (static_cast<int32_t>(ptr[2]) << 24);
            return static_cast<float>(v >> 8) / 8388608.0f;
        }
        case SrcSampleKind::Pcm32: {
            int32_t v = 0;
            std::memcpy(&v, ptr, sizeof(int32_t));
            return static_cast<float>(static_cast<double>(v) / 2147483648.0);
        }
        default:
            return 0.0f;
    }
}

// Transparent soft-knee limiter: 100% linear below 0.90 full-scale, smooth tanh ceiling above 0.90.
// Prevents harsh digital clipping when loud in-game SFX and voice commentary peak simultaneously.
inline float SoftLimitSample(float x) {
    if (!std::isfinite(x)) return 0.0f;
    constexpr float kKnee = 0.90f;
    constexpr float kHeadroom = 1.0f - kKnee;
    const float ax = std::fabs(x);
    if (ax <= kKnee) {
        return x;
    }
    const float shaped = kKnee + kHeadroom * std::tanh((ax - kKnee) / kHeadroom);
    return (x >= 0.0f) ? shaped : -shaped;
}

inline int16_t FloatToInt16(float x) {
    if (!std::isfinite(x)) return 0;
    x = std::clamp(x, -1.0f, 1.0f);
    const int32_t scaled = static_cast<int32_t>(std::lrintf(x * 32767.0f));
    return static_cast<int16_t>(std::clamp(scaled, -32768, 32767));
}

// Converts microphone capture buffer to centered stereo float.
// Automatically handles mono mics, dual-mono stereo mics, and single-sided stereo interfaces
// (e.g., Left-only USB/XLR/virtual mics) so voice is always centered in both ears at full level.
inline void DownmixMicToCenteredStereoFloat(
    const uint8_t* src,
    uint32_t numFrames,
    uint16_t channels,
    uint16_t bytesPerSample,
    SrcSampleKind kind,
    std::vector<float>& outStereo) {
    outStereo.resize(static_cast<size_t>(numFrames) * 2);
    const size_t frameStride = static_cast<size_t>(channels) * bytesPerSample;

    if (channels <= 1) {
        for (uint32_t i = 0; i < numFrames; ++i) {
            const float m = ReadSampleFloat(src + static_cast<size_t>(i) * frameStride, kind);
            outStereo[static_cast<size_t>(i) * 2 + 0] = m;
            outStereo[static_cast<size_t>(i) * 2 + 1] = m;
        }
        return;
    }

    // Measure L and R peaks in this packet to detect single-sided (L-only or R-only) mic interfaces.
    float peakL = 0.0f;
    float peakR = 0.0f;
    for (uint32_t i = 0; i < numFrames; ++i) {
        const uint8_t* f = src + static_cast<size_t>(i) * frameStride;
        const float l = ReadSampleFloat(f, kind);
        const float r = ReadSampleFloat(f + bytesPerSample, kind);
        peakL = std::max(peakL, std::fabs(l));
        peakR = std::max(peakR, std::fabs(r));
        outStereo[static_cast<size_t>(i) * 2 + 0] = l;
        outStereo[static_cast<size_t>(i) * 2 + 1] = r;
    }

    const bool leftOnly = (peakL > 1e-4f && peakR < 1e-6f);
    const bool rightOnly = (peakR > 1e-4f && peakL < 1e-6f);
    for (uint32_t i = 0; i < numFrames; ++i) {
        const float l = outStereo[static_cast<size_t>(i) * 2 + 0];
        const float r = outStereo[static_cast<size_t>(i) * 2 + 1];
        float m = 0.5f * (l + r);
        if (leftOnly) {
            m = l;
        } else if (rightOnly) {
            m = r;
        }
        outStereo[static_cast<size_t>(i) * 2 + 0] = m;
        outStereo[static_cast<size_t>(i) * 2 + 1] = m;
    }
}

inline void DownmixToStereoFloat(
    const uint8_t* src,
    uint32_t numFrames,
    uint16_t channels,
    uint16_t bytesPerSample,
    SrcSampleKind kind,
    std::vector<float>& outStereo) {
    outStereo.resize(static_cast<size_t>(numFrames) * 2);
    const size_t frameStride = static_cast<size_t>(channels) * bytesPerSample;

    for (uint32_t i = 0; i < numFrames; ++i) {
        const uint8_t* f = src + static_cast<size_t>(i) * frameStride;
        float left = 0.0f;
        float right = 0.0f;
        if (channels == 1) {
            left = right = ReadSampleFloat(f, kind);
        } else if (channels == 2) {
            left = ReadSampleFloat(f, kind);
            right = ReadSampleFloat(f + bytesPerSample, kind);
        } else if (channels >= 6) {
            const float fl = ReadSampleFloat(f + 0 * bytesPerSample, kind);
            const float fr = ReadSampleFloat(f + 1 * bytesPerSample, kind);
            const float fc = ReadSampleFloat(f + 2 * bytesPerSample, kind);
            const float sl = ReadSampleFloat(f + 4 * bytesPerSample, kind);
            const float sr = ReadSampleFloat(f + 5 * bytesPerSample, kind);
            left = fl + 0.7071f * fc + 0.7071f * sl;
            right = fr + 0.7071f * fc + 0.7071f * sr;
            if (channels >= 8) {
                left += 0.5f * ReadSampleFloat(f + 6 * bytesPerSample, kind);
                right += 0.5f * ReadSampleFloat(f + 7 * bytesPerSample, kind);
            }
        } else {
            left = ReadSampleFloat(f, kind);
            right = ReadSampleFloat(f + bytesPerSample, kind);
        }
        outStereo[static_cast<size_t>(i) * 2 + 0] = left;
        outStereo[static_cast<size_t>(i) * 2 + 1] = right;
    }
}

inline float Hermite4(float y0, float y1, float y2, float y3, float t) {
    const float c0 = y1;
    const float c1 = 0.5f * (y2 - y0);
    const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

// High-quality 4-point cubic Hermite stereo resampler (zero-overhead passthrough when srcRate == dstRate).
class CubicStereoResampler {
public:
    void Configure(uint32_t srcRate, uint32_t dstRate) {
        srcRate_ = srcRate;
        dstRate_ = dstRate;
        step_ = static_cast<double>(srcRate) / static_cast<double>(dstRate);
        phase_ = 0.0;
        hasHistory_ = false;
        history_.fill(0.0f);
    }

    void Process(const std::vector<float>& inStereo, std::vector<int16_t>& outPcm16) {
        const size_t inFrames = inStereo.size() / 2;
        if (inFrames == 0) return;

        if (srcRate_ == dstRate_) {
            const size_t base = outPcm16.size();
            outPcm16.resize(base + inStereo.size());
            for (size_t i = 0; i < inStereo.size(); ++i) {
                outPcm16[base + i] = FloatToInt16(inStereo[i]);
            }
            return;
        }

        ProcessImpl(inStereo, [&](float l, float r) {
            outPcm16.push_back(FloatToInt16(l));
            outPcm16.push_back(FloatToInt16(r));
        });
    }

    void ProcessToFloat(const std::vector<float>& inStereo, std::vector<float>& outStereo) {
        const size_t inFrames = inStereo.size() / 2;
        if (inFrames == 0) return;

        if (srcRate_ == dstRate_) {
            outStereo.insert(outStereo.end(), inStereo.begin(), inStereo.end());
            return;
        }

        ProcessImpl(inStereo, [&](float l, float r) {
            outStereo.push_back(l);
            outStereo.push_back(r);
        });
    }

private:
    template <typename EmitFn>
    void ProcessImpl(const std::vector<float>& inStereo, EmitFn&& emit) {
        const size_t inFrames = inStereo.size() / 2;

        // Prepend 3 history stereo frames for smooth 4-tap cubic continuity across packet edges.
        buf_.clear();
        buf_.reserve((inFrames + 4) * 2);
        if (hasHistory_) {
            buf_.insert(buf_.end(), history_.begin(), history_.end());
        } else {
            for (int k = 0; k < 3; ++k) {
                buf_.push_back(inStereo[0]);
                buf_.push_back(inStereo[1]);
            }
        }
        buf_.insert(buf_.end(), inStereo.begin(), inStereo.end());
        // Pad 1 tail frame for idx+2 safety
        buf_.push_back(inStereo[(inFrames - 1) * 2 + 0]);
        buf_.push_back(inStereo[(inFrames - 1) * 2 + 1]);

        const double maxPos = static_cast<double>(inFrames);
        while (phase_ < maxPos) {
            const size_t baseIdx = static_cast<size_t>(phase_) + 2; // centered at history[2] -> in[0]
            const float t = static_cast<float>(phase_ - std::floor(phase_));

            const float l = Hermite4(
                buf_[(baseIdx - 1) * 2 + 0],
                buf_[(baseIdx + 0) * 2 + 0],
                buf_[(baseIdx + 1) * 2 + 0],
                buf_[(baseIdx + 2) * 2 + 0],
                t);
            const float r = Hermite4(
                buf_[(baseIdx - 1) * 2 + 1],
                buf_[(baseIdx + 0) * 2 + 1],
                buf_[(baseIdx + 1) * 2 + 1],
                buf_[(baseIdx + 2) * 2 + 1],
                t);

            emit(l, r);
            phase_ += step_;
        }

        phase_ = std::max(0.0, phase_ - maxPos);
        const size_t histSrcStart = buf_.size() - 8; // last 3 real input frames before the 1 padded tail
        for (size_t k = 0; k < 6; ++k) {
            history_[k] = buf_[histSrcStart + k];
        }
        hasHistory_ = true;
    }

    uint32_t srcRate_ = 48000;
    uint32_t dstRate_ = 48000;
    double step_ = 1.0;
    double phase_ = 0.0;
    std::array<float, 6> history_{};
    bool hasHistory_ = false;
    std::vector<float> buf_;
};

// Lightweight 1st-order high-pass filter (default 80 Hz at 48 kHz) to remove USB mic DC offset
// and low-frequency desk/fan rumble without affecting voice warmth or adding latency.
class HighPassFilterStereo {
public:
    void Configure(uint32_t sampleRate, float cutoffHz = 80.0f) {
        constexpr float kTwoPi = 6.28318530718f;
        const float rc = 1.0f / (kTwoPi * std::max(1.0f, cutoffHz));
        const float dt = 1.0f / static_cast<float>(std::max<uint32_t>(1, sampleRate));
        alpha_ = rc / (rc + dt);
        Reset();
    }

    void Reset() {
        prevInL_ = prevInR_ = 0.0f;
        prevOutL_ = prevOutR_ = 0.0f;
    }

    void ProcessInPlace(float* stereoSamples, size_t frameCount) {
        for (size_t i = 0; i < frameCount; ++i) {
            const float inL = SanitizeFloat(stereoSamples[i * 2 + 0]);
            const float inR = SanitizeFloat(stereoSamples[i * 2 + 1]);
            float outL = alpha_ * (prevOutL_ + inL - prevInL_);
            float outR = alpha_ * (prevOutR_ + inR - prevInR_);
            if (!std::isfinite(outL) || !std::isfinite(outR)) {
                Reset();
                outL = 0.0f;
                outR = 0.0f;
            }
            prevInL_ = inL;
            prevInR_ = inR;
            prevOutL_ = outL;
            prevOutR_ = outR;
            stereoSamples[i * 2 + 0] = outL;
            stereoSamples[i * 2 + 1] = outR;
        }
    }

private:
    float alpha_ = 0.9896f;
    float prevInL_ = 0.0f;
    float prevInR_ = 0.0f;
    float prevOutL_ = 0.0f;
    float prevOutR_ = 0.0f;
};

struct CoTaskMemDeleter {
    void operator()(void* p) const {
        if (p != nullptr) CoTaskMemFree(p);
    }
};

} // namespace dualamd
