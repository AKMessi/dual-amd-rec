#include "audio/audio_mixer.hpp"
#include "audio/audio_dsp.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace dualamd {

void AudioMixer::Initialize(OutputCallback outputCallback, float micGainDb, bool micMuted) {
    outputCallback_ = std::move(outputCallback);
    SetMicGainDb(micGainDb);
    micMuted_.store(micMuted, std::memory_order_release);
    micActive_.store(false, std::memory_order_release);
    emittedFrames_.store(0, std::memory_order_relaxed);
    Reset();
}

void AudioMixer::Reset() {
    {
        std::lock_guard<std::mutex> lk(ringMutex_);
        ring_.assign(kRingCapacityFrames * kChannels, 0.0f);
        ringRead_ = 0;
        ringWrite_ = 0;
        ringCount_ = 0;
        micPrimed_ = false;
    }
    muteEnv_ = 0.0f;
    micScratch_.clear();
    micRawScratch_.clear();
    mixedOut_.clear();
    micOnlyClockAnchored_ = false;
    micOnlyNextPts100ns_ = 0;
    micOnlyAccum_.clear();
    micOnlyAccum_.reserve(kChunkFrames * kChannels * 4);
}

void AudioMixer::SetMicActive(bool active) {
    micActive_.store(active, std::memory_order_release);
    if (!active) {
        std::lock_guard<std::mutex> lk(ringMutex_);
        ringRead_ = 0;
        ringWrite_ = 0;
        ringCount_ = 0;
        micPrimed_ = false;
    }
}

void AudioMixer::SetMicMuted(bool muted) {
    micMuted_.store(muted, std::memory_order_release);
}

bool AudioMixer::ToggleMicMuted() {
    bool prev = micMuted_.load(std::memory_order_acquire);
    while (!micMuted_.compare_exchange_weak(prev, !prev, std::memory_order_acq_rel)) {
    }
    return !prev;
}

void AudioMixer::SetMicGainDb(float db) {
    const float clamped = std::clamp(db, -24.0f, 24.0f);
    micGainDb_.store(clamped, std::memory_order_relaxed);
    micGainLinear_.store(std::pow(10.0f, clamped / 20.0f), std::memory_order_release);
}

void AudioMixer::PushMicFloat(const float* stereoFrames, size_t frameCount) {
    if (stereoFrames == nullptr || frameCount == 0) {
        return;
    }
    // Avoid buffering stale voice data while mic is inactive or muted.
    if (!micActive_.load(std::memory_order_acquire) ||
        micMuted_.load(std::memory_order_acquire)) {
        return;
    }

    std::lock_guard<std::mutex> lk(ringMutex_);
    if (ring_.empty()) {
        ring_.assign(kRingCapacityFrames * kChannels, 0.0f);
    }

    // If a burst exceeds capacity, keep only the newest frames.
    if (frameCount >= kRingCapacityFrames) {
        stereoFrames += (frameCount - (kRingCapacityFrames - 1)) * kChannels;
        frameCount = kRingCapacityFrames - 1;
        ringRead_ = 0;
        ringWrite_ = 0;
        ringCount_ = 0;
    } else if (ringCount_ + frameCount > kRingCapacityFrames) {
        const size_t overflow = (ringCount_ + frameCount) - kRingCapacityFrames;
        ringRead_ = (ringRead_ + overflow) % kRingCapacityFrames;
        ringCount_ -= overflow;
    }

    const size_t firstPart = std::min(frameCount, kRingCapacityFrames - ringWrite_);
    std::memcpy(&ring_[ringWrite_ * kChannels], stereoFrames, firstPart * kChannels * sizeof(float));
    if (frameCount > firstPart) {
        const size_t secondPart = frameCount - firstPart;
        std::memcpy(&ring_[0], stereoFrames + firstPart * kChannels, secondPart * kChannels * sizeof(float));
    }
    ringWrite_ = (ringWrite_ + frameCount) % kRingCapacityFrames;
    ringCount_ += frameCount;

    if (!micPrimed_ && ringCount_ >= kTargetBufferFrames) {
        micPrimed_ = true;
    }
}

size_t AudioMixer::PopMicFramesLocked(float* dstStereo, size_t wantFrames, bool& outWasTrimmed) {
    outWasTrimmed = false;
    if (!micPrimed_ || ringCount_ == 0) {
        return 0;
    }

    // Large discontinuity (e.g., sleep/resume or driver stall): snap back to target cushion.
    if (ringCount_ > kHardResetFrames) {
        const size_t skip = ringCount_ - kTargetBufferFrames;
        ringRead_ = (ringRead_ + skip) % kRingCapacityFrames;
        ringCount_ -= skip;
        outWasTrimmed = true;
    }

    // Gentle crystal-drift lock: +-1 sample per 20 ms chunk (~0.1% inaudible pull) keeps latency
    // pinned between 25 ms and 75 ms forever across separate speaker/mic oscillators.
    size_t consumeFrames = wantFrames;
    if (ringCount_ > kHighWaterFrames && ringCount_ >= wantFrames + 1) {
        consumeFrames = wantFrames + 1;
    } else if (ringCount_ < kLowWaterFrames && wantFrames >= 2 && ringCount_ >= wantFrames - 1) {
        consumeFrames = wantFrames - 1;
    } else if (ringCount_ < wantFrames) {
        consumeFrames = ringCount_;
    }

    auto readRing = [&](float* out, size_t count) {
        const size_t first = std::min(count, kRingCapacityFrames - ringRead_);
        std::memcpy(out, &ring_[ringRead_ * kChannels], first * kChannels * sizeof(float));
        if (count > first) {
            std::memcpy(out + first * kChannels, &ring_[0], (count - first) * kChannels * sizeof(float));
        }
        ringRead_ = (ringRead_ + count) % kRingCapacityFrames;
        ringCount_ -= count;
    };

    if (consumeFrames == wantFrames) {
        readRing(dstStereo, wantFrames);
        return wantFrames;
    }

    if (consumeFrames == wantFrames + 1 || (consumeFrames == wantFrames - 1 && consumeFrames >= 2)) {
        micRawScratch_.resize(consumeFrames * kChannels);
        readRing(micRawScratch_.data(), consumeFrames);

        const double scale = static_cast<double>(consumeFrames - 1) / static_cast<double>(wantFrames - 1);
        for (size_t i = 0; i < wantFrames; ++i) {
            const double pos = static_cast<double>(i) * scale;
            const size_t idx0 = std::min<size_t>(static_cast<size_t>(pos), consumeFrames - 1);
            const size_t idx1 = std::min<size_t>(idx0 + 1, consumeFrames - 1);
            const float frac = static_cast<float>(pos - static_cast<double>(idx0));
            dstStereo[i * 2 + 0] = micRawScratch_[idx0 * 2 + 0] * (1.0f - frac) + micRawScratch_[idx1 * 2 + 0] * frac;
            dstStereo[i * 2 + 1] = micRawScratch_[idx0 * 2 + 1] * (1.0f - frac) + micRawScratch_[idx1 * 2 + 1] * frac;
        }
        return wantFrames;
    }

    // Underrun tail: read remaining frames, re-prime cleanly on next recovery.
    readRing(dstStereo, consumeFrames);
    if (ringCount_ == 0) {
        micPrimed_ = false;
    }
    return consumeFrames;
}

void AudioMixer::ProcessDesktopPcm16(const uint8_t* pcm16Data, size_t byteCount, int64_t pts100ns) {
    if (!outputCallback_ || pcm16Data == nullptr || byteCount == 0) {
        return;
    }

    const size_t totalSamples = byteCount / sizeof(int16_t);
    const size_t numFrames = totalSamples / kChannels;
    if (numFrames == 0) {
        return;
    }

    const bool wantMicSound = micActive_.load(std::memory_order_acquire) &&
                              !micMuted_.load(std::memory_order_acquire);

    // Zero-overhead pass-through when mic is OFF or fully muted.
    if (!wantMicSound && muteEnv_ <= 0.0f) {
        {
            std::lock_guard<std::mutex> lk(ringMutex_);
            if (ringCount_ > 0) {
                ringRead_ = 0;
                ringWrite_ = 0;
                ringCount_ = 0;
                micPrimed_ = false;
            }
        }
        emittedFrames_.fetch_add(numFrames, std::memory_order_relaxed);
        outputCallback_(pcm16Data, byteCount, pts100ns);
        return;
    }

    micScratch_.resize(numFrames * kChannels);
    size_t gotMicFrames = 0;
    bool wasTrimmed = false;
    {
        std::lock_guard<std::mutex> lk(ringMutex_);
        gotMicFrames = PopMicFramesLocked(micScratch_.data(), numFrames, wasTrimmed);
    }

    // If mic underran mid-chunk, fade out any remaining tail smoothly to silence.
    if (gotMicFrames < numFrames) {
        if (gotMicFrames > 0) {
            const size_t fadeLen = std::min<size_t>(gotMicFrames, 64);
            const size_t startFade = gotMicFrames - fadeLen;
            for (size_t i = 0; i < fadeLen; ++i) {
                const float g = 1.0f - (static_cast<float>(i + 1) / static_cast<float>(fadeLen));
                micScratch_[(startFade + i) * 2 + 0] *= g;
                micScratch_[(startFade + i) * 2 + 1] *= g;
            }
        }
        std::fill(
            micScratch_.begin() + static_cast<ptrdiff_t>(gotMicFrames * kChannels),
            micScratch_.end(),
            0.0f);
    }
    if (wasTrimmed && gotMicFrames > 0) {
        const size_t fadeIn = std::min<size_t>(gotMicFrames, 240); // 5 ms smooth recovery
        for (size_t i = 0; i < fadeIn; ++i) {
            const float g = static_cast<float>(i) / static_cast<float>(fadeIn);
            micScratch_[i * 2 + 0] *= g;
            micScratch_[i * 2 + 1] *= g;
        }
    }

    const float targetEnv = (wantMicSound && gotMicFrames > 0) ? 1.0f : 0.0f;
    const float gain = micGainLinear_.load(std::memory_order_acquire);
    const auto* desktopSrc = reinterpret_cast<const int16_t*>(pcm16Data);

    mixedOut_.resize(numFrames * kChannels);
    constexpr float kInv32768 = 1.0f / 32768.0f;

    for (size_t i = 0; i < numFrames; ++i) {
        if (muteEnv_ < targetEnv) {
            muteEnv_ = std::min(targetEnv, muteEnv_ + kMuteRampStep);
        } else if (muteEnv_ > targetEnv) {
            muteEnv_ = std::max(targetEnv, muteEnv_ - kMuteRampStep);
        }

        const float mg = gain * muteEnv_;
        const float dL = static_cast<float>(desktopSrc[i * 2 + 0]) * kInv32768;
        const float dR = static_cast<float>(desktopSrc[i * 2 + 1]) * kInv32768;
        const float mL = micScratch_[i * 2 + 0] * mg;
        const float mR = micScratch_[i * 2 + 1] * mg;

        mixedOut_[i * 2 + 0] = FloatToInt16(SoftLimitSample(dL + mL));
        mixedOut_[i * 2 + 1] = FloatToInt16(SoftLimitSample(dR + mR));
    }

    emittedFrames_.fetch_add(numFrames, std::memory_order_relaxed);
    outputCallback_(
        reinterpret_cast<const uint8_t*>(mixedOut_.data()),
        mixedOut_.size() * sizeof(int16_t),
        pts100ns);
}

void AudioMixer::ProcessMicOnlyFloat(const float* stereoFrames, size_t frameCount, int64_t pts100ns) {
    if (!outputCallback_ || stereoFrames == nullptr || frameCount == 0) {
        return;
    }

    const int64_t clampedRel = std::max<int64_t>(0, pts100ns);
    if (!micOnlyClockAnchored_) {
        micOnlyNextPts100ns_ = clampedRel;
        micOnlyClockAnchored_ = true;
    } else {
        const int64_t buffered100ns =
            (static_cast<int64_t>(micOnlyAccum_.size() / kChannels) * 10'000'000LL) / kSampleRate;
        const int64_t expectedStart = micOnlyNextPts100ns_ + buffered100ns;
        const int64_t drift = clampedRel - expectedStart;
        if (std::llabs(drift) > 250'000LL) {
            micOnlyNextPts100ns_ = std::max<int64_t>(micOnlyNextPts100ns_, clampedRel - buffered100ns);
        }
    }

    const float targetEnv = (micActive_.load(std::memory_order_acquire) &&
                             !micMuted_.load(std::memory_order_acquire))
                                ? 1.0f
                                : 0.0f;
    const float gain = micGainLinear_.load(std::memory_order_acquire);

    const size_t base = micOnlyAccum_.size();
    micOnlyAccum_.resize(base + frameCount * kChannels);
    for (size_t i = 0; i < frameCount; ++i) {
        if (muteEnv_ < targetEnv) {
            muteEnv_ = std::min(targetEnv, muteEnv_ + kMuteRampStep);
        } else if (muteEnv_ > targetEnv) {
            muteEnv_ = std::max(targetEnv, muteEnv_ - kMuteRampStep);
        }
        const float mg = gain * muteEnv_;
        micOnlyAccum_[base + i * 2 + 0] = FloatToInt16(SoftLimitSample(stereoFrames[i * 2 + 0] * mg));
        micOnlyAccum_[base + i * 2 + 1] = FloatToInt16(SoftLimitSample(stereoFrames[i * 2 + 1] * mg));
    }

    constexpr size_t kChunkSamples = kChunkFrames * kChannels;
    while (micOnlyAccum_.size() >= kChunkSamples) {
        emittedFrames_.fetch_add(kChunkFrames, std::memory_order_relaxed);
        outputCallback_(
            reinterpret_cast<const uint8_t*>(micOnlyAccum_.data()),
            kChunkSamples * sizeof(int16_t),
            micOnlyNextPts100ns_);
        micOnlyAccum_.erase(micOnlyAccum_.begin(), micOnlyAccum_.begin() + static_cast<ptrdiff_t>(kChunkSamples));
        micOnlyNextPts100ns_ += kChunkDuration100ns;
    }
}

void AudioMixer::FlushMicOnly() {
    if (!outputCallback_ || micOnlyAccum_.empty()) {
        return;
    }
    const size_t frames = micOnlyAccum_.size() / kChannels;
    emittedFrames_.fetch_add(frames, std::memory_order_relaxed);
    outputCallback_(
        reinterpret_cast<const uint8_t*>(micOnlyAccum_.data()),
        micOnlyAccum_.size() * sizeof(int16_t),
        micOnlyNextPts100ns_);
    micOnlyAccum_.clear();
}

} // namespace dualamd
