#include "audio/audio_mixer.hpp"
#include "audio/audio_dsp.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace dualamd {

namespace {

int32_t LinearPeakToDbfs(float peak) {
    if (!std::isfinite(peak) || peak <= 1e-5f) {
        return -96;
    }
    const float db = 20.0f * std::log10(std::min(peak, 1.0f));
    return std::clamp(static_cast<int32_t>(std::lround(db)), -96, 0);
}

} // namespace

// ---- ChannelRing (Independent Drift-Locked Audio Channel) ----

void AudioMixer::ChannelRing::Reset() {
    std::lock_guard<std::mutex> lk(mutex);
    ring.assign(kCapacityFrames * kChannels, 0.0f);
    readPos = 0;
    writePos = 0;
    count = 0;
    primed = false;
    needsFadeIn = false;
    underruns = 0;
    rawScratch.clear();
}

void AudioMixer::ChannelRing::ClearLocked() {
    readPos = 0;
    writePos = 0;
    count = 0;
    primed = false;
    needsFadeIn = true;
}

void AudioMixer::ChannelRing::Push(const float* stereoFrames, size_t frameCount) {
    if (stereoFrames == nullptr || frameCount == 0) {
        return;
    }

    std::lock_guard<std::mutex> lk(mutex);
    if (ring.empty()) {
        ring.assign(kCapacityFrames * kChannels, 0.0f);
    }

    if (frameCount >= kCapacityFrames) {
        stereoFrames += (frameCount - (kCapacityFrames - 1)) * kChannels;
        frameCount = kCapacityFrames - 1;
        readPos = 0;
        writePos = 0;
        count = 0;
        needsFadeIn = true;
    } else if (count + frameCount > kCapacityFrames) {
        const size_t overflow = (count + frameCount) - kCapacityFrames;
        readPos = (readPos + overflow) % kCapacityFrames;
        count -= overflow;
        needsFadeIn = true;
    }

    const size_t firstPart = std::min(frameCount, kCapacityFrames - writePos);
    std::memcpy(&ring[writePos * kChannels], stereoFrames, firstPart * kChannels * sizeof(float));
    if (frameCount > firstPart) {
        const size_t secondPart = frameCount - firstPart;
        std::memcpy(&ring[0], stereoFrames + firstPart * kChannels, secondPart * kChannels * sizeof(float));
    }
    writePos = (writePos + frameCount) % kCapacityFrames;
    count += frameCount;

    if (!primed && count >= kTargetFrames) {
        primed = true;
        needsFadeIn = true;
    }
}

bool AudioMixer::ChannelRing::PopDriftLocked(float* dstStereo, size_t wantFrames) {
    std::lock_guard<std::mutex> lk(mutex);

    if (!primed || count == 0) {
        std::memset(dstStereo, 0, wantFrames * kChannels * sizeof(float));
        return false;
    }

    bool applyFadeIn = needsFadeIn;
    needsFadeIn = false;

    // Extreme stall / sleep / device-change jump: snap cleanly to target 50 ms cushion with 5 ms fade-in.
    if (count > kHardResetFrames) {
        const size_t skip = count - kTargetFrames;
        readPos = (readPos + skip) % kCapacityFrames;
        count -= skip;
        applyFadeIn = true;
    }

    // Smooth proportional crystal-drift lock: +-1..2 samples per 1024-sample tick (<= 0.19% pull,
    // totally inaudible) keeps latency locked permanently inside 30..80 ms across separate oscillators.
    size_t consumeFrames = wantFrames;
    if (count > kHighWaterFrames) {
        const size_t step = (count > kHighWaterFrames + 1920) ? 2u : 1u;
        if (count >= wantFrames + step) {
            consumeFrames = wantFrames + step;
        }
    } else if (count < kLowWaterFrames && wantFrames >= 4) {
        const size_t step = (count < 960) ? 2u : 1u;
        if (count >= wantFrames - step) {
            consumeFrames = wantFrames - step;
        } else {
            consumeFrames = count;
        }
    } else if (count < wantFrames) {
        consumeFrames = count;
    }

    auto readRing = [&](float* out, size_t n) {
        const size_t first = std::min(n, kCapacityFrames - readPos);
        std::memcpy(out, &ring[readPos * kChannels], first * kChannels * sizeof(float));
        if (n > first) {
            std::memcpy(out + first * kChannels, &ring[0], (n - first) * kChannels * sizeof(float));
        }
        readPos = (readPos + n) % kCapacityFrames;
        count -= n;
    };

    size_t produced = 0;
    if (consumeFrames == wantFrames) {
        readRing(dstStereo, wantFrames);
        produced = wantFrames;
    } else if (consumeFrames >= wantFrames - 2 && consumeFrames <= wantFrames + 2 && consumeFrames >= 2) {
        rawScratch.resize(consumeFrames * kChannels);
        readRing(rawScratch.data(), consumeFrames);

        const double scale = static_cast<double>(consumeFrames - 1) / static_cast<double>(wantFrames - 1);
        for (size_t i = 0; i < wantFrames; ++i) {
            const double pos = static_cast<double>(i) * scale;
            const size_t idx0 = std::min<size_t>(static_cast<size_t>(pos), consumeFrames - 1);
            const size_t idx1 = std::min<size_t>(idx0 + 1, consumeFrames - 1);
            const float frac = static_cast<float>(pos - static_cast<double>(idx0));
            dstStereo[i * 2 + 0] = rawScratch[idx0 * 2 + 0] * (1.0f - frac) + rawScratch[idx1 * 2 + 0] * frac;
            dstStereo[i * 2 + 1] = rawScratch[idx0 * 2 + 1] * (1.0f - frac) + rawScratch[idx1 * 2 + 1] * frac;
        }
        produced = wantFrames;
    } else {
        // Channel paused / reconnecting / underran: smoothly fade out tail and re-prime cleanly on return.
        readRing(dstStereo, consumeFrames);
        produced = consumeFrames;
        primed = false;
        needsFadeIn = true;
        ++underruns;

        if (produced > 0) {
            const size_t fadeLen = std::min<size_t>(produced, 128); // ~2.7 ms fade-out
            const size_t startFade = produced - fadeLen;
            for (size_t i = 0; i < fadeLen; ++i) {
                const float g = 1.0f - (static_cast<float>(i + 1) / static_cast<float>(fadeLen));
                dstStereo[(startFade + i) * 2 + 0] *= g;
                dstStereo[(startFade + i) * 2 + 1] *= g;
            }
        }
        if (produced < wantFrames) {
            std::memset(dstStereo + produced * kChannels, 0, (wantFrames - produced) * kChannels * sizeof(float));
        }
    }

    if (applyFadeIn && produced > 0) {
        const size_t fadeIn = std::min<size_t>(produced, 240); // 5 ms smooth clickless fade-in
        for (size_t i = 0; i < fadeIn; ++i) {
            const float g = static_cast<float>(i) / static_cast<float>(fadeIn);
            dstStereo[i * 2 + 0] *= g;
            dstStereo[i * 2 + 1] *= g;
        }
    }

    return produced > 0;
}

// ---- AudioMixer Master Clock Engine ----

AudioMixer::~AudioMixer() {
    Stop();
}

bool AudioMixer::Start(
    int64_t sessionStart100ns,
    OutputCallback outputCallback,
    float micGainDb,
    bool micMuted,
    std::string& errorOut) {
    Stop();

    if (!outputCallback) {
        errorOut = "AudioMixer::Start received empty output callback.";
        return false;
    }

    sessionStart100ns_ = sessionStart100ns;
    outputCallback_ = std::move(outputCallback);
    SetMicGainDb(micGainDb);
    micMuted_.store(micMuted, std::memory_order_release);
    desktopRing_.Reset();
    micRing_.Reset();
    emittedFrames_.store(0, std::memory_order_relaxed);
    desktopPeakDbfs_.store(-96, std::memory_order_relaxed);
    micPeakDbfs_.store(-96, std::memory_order_relaxed);
    desktopUnderruns_.store(0, std::memory_order_relaxed);
    micUnderruns_.store(0, std::memory_order_relaxed);

    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (ev == nullptr) {
        errorOut = "AudioMixer failed to create stop event.";
        return false;
    }
    stopEvent_.Reset(ev);
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    mixerThread_ = std::thread(&AudioMixer::MixerThreadMain, this);
    return true;
}

void AudioMixer::Stop() {
    stopRequested_.store(true, std::memory_order_release);
    if (stopEvent_) {
        SetEvent(stopEvent_.Get());
    }
    if (mixerThread_.joinable()) {
        mixerThread_.join();
    }
    running_.store(false, std::memory_order_release);
}

void AudioMixer::SetDesktopActive(bool active) {
    desktopActive_.store(active, std::memory_order_release);
    if (!active) {
        std::lock_guard<std::mutex> lk(desktopRing_.mutex);
        desktopRing_.ClearLocked();
    }
}

void AudioMixer::SetMicActive(bool active) {
    micActive_.store(active, std::memory_order_release);
    if (!active) {
        std::lock_guard<std::mutex> lk(micRing_.mutex);
        micRing_.ClearLocked();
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

void AudioMixer::PushDesktopFloat(const float* stereoFrames, size_t frameCount) {
    if (!desktopActive_.load(std::memory_order_acquire)) {
        return;
    }
    desktopRing_.Push(stereoFrames, frameCount);
}

void AudioMixer::PushMicFloat(const float* stereoFrames, size_t frameCount) {
    // Never buffer stale mic audio while inactive or muted.
    if (!micActive_.load(std::memory_order_acquire) ||
        micMuted_.load(std::memory_order_acquire)) {
        return;
    }
    micRing_.Push(stereoFrames, frameCount);
}

AudioMixerTelemetry AudioMixer::GetTelemetry() const {
    AudioMixerTelemetry t{};
    t.desktopPeakDbfs = desktopPeakDbfs_.load(std::memory_order_relaxed);
    t.micPeakDbfs = micPeakDbfs_.load(std::memory_order_relaxed);
    t.desktopUnderruns = desktopUnderruns_.load(std::memory_order_relaxed);
    t.micUnderruns = micUnderruns_.load(std::memory_order_relaxed);
    t.emittedFrames = emittedFrames_.load(std::memory_order_relaxed);
    return t;
}

void AudioMixer::MixerThreadMain() {
    ScopedMmcss mmcss(L"Pro Audio");

    HighResWaitableTimer timer;
    std::string timerErr;
    const bool hasTimer = timer.Initialize(timerErr);

    std::vector<float> deskBuf(kOutputFramesPerTick * kChannels, 0.0f);
    std::vector<float> micBuf(kOutputFramesPerTick * kChannels, 0.0f);
    std::vector<int16_t> outPcm(kOutputFramesPerTick * kChannels, 0);

    float muteEnv = 0.0f;
    float smoothDeskPeak = 0.0f;
    float smoothMicPeak = 0.0f;
    uint64_t tickIndex = 0;

    // Emit each 1024-sample frame cleanly after its 21.3333 ms window completes so audio inputs
    // have natural headroom while output PTS remains exact: pts = tickIndex * 1024 / 48000.
    while (!stopRequested_.load(std::memory_order_acquire)) {
        const int64_t dueRel100ns =
            (static_cast<int64_t>(tickIndex + 1) * static_cast<int64_t>(kOutputFramesPerTick) * 10'000'000LL) /
            static_cast<int64_t>(kSampleRate);
        const int64_t dueAbs100ns = sessionStart100ns_ + dueRel100ns;
        const int64_t now100ns = clock_.Now100ns();
        const int64_t wait100ns = dueAbs100ns - now100ns;

        if (wait100ns > 1500LL) {
            if (hasTimer) {
                if (!timer.Wait100ns(wait100ns, stopEvent_.Get())) {
                    break;
                }
            } else {
                DWORD ms = static_cast<DWORD>(std::max<int64_t>(1, wait100ns / 10'000LL));
                if (WaitForSingleObject(stopEvent_.Get(), ms) == WAIT_OBJECT_0) {
                    break;
                }
            }
            if (stopRequested_.load(std::memory_order_acquire)) {
                break;
            }
        }

        // Catch up cleanly (capped at 4 ticks per wakeup) if Windows scheduling briefly stalled.
        const int64_t afterWake100ns = clock_.Now100ns();
        int ticksThisTurn = 0;
        while (ticksThisTurn < 4 && !stopRequested_.load(std::memory_order_acquire)) {
            const int64_t nextDueAbs = sessionStart100ns_ +
                (static_cast<int64_t>(tickIndex + 1) * static_cast<int64_t>(kOutputFramesPerTick) * 10'000'000LL) /
                static_cast<int64_t>(kSampleRate);
            if (ticksThisTurn > 0 && afterWake100ns < nextDueAbs) {
                break;
            }

            const int64_t chunkPts100ns =
                (static_cast<int64_t>(tickIndex) * static_cast<int64_t>(kOutputFramesPerTick) * 10'000'000LL) /
                static_cast<int64_t>(kSampleRate);

            const bool deskOn = desktopActive_.load(std::memory_order_acquire);
            const bool wantMicSound = micActive_.load(std::memory_order_acquire) &&
                                      !micMuted_.load(std::memory_order_acquire);

            bool hasDesk = false;
            if (deskOn) {
                hasDesk = desktopRing_.PopDriftLocked(deskBuf.data(), kOutputFramesPerTick);
            } else {
                std::memset(deskBuf.data(), 0, deskBuf.size() * sizeof(float));
            }

            bool hasMic = false;
            if (wantMicSound || muteEnv > 0.0f) {
                hasMic = micRing_.PopDriftLocked(micBuf.data(), kOutputFramesPerTick);
            } else {
                std::memset(micBuf.data(), 0, micBuf.size() * sizeof(float));
                std::lock_guard<std::mutex> lk(micRing_.mutex);
                if (micRing_.count > 0) {
                    micRing_.ClearLocked();
                }
            }

            const float targetEnv = (wantMicSound && hasMic) ? 1.0f : 0.0f;
            const float gain = micGainLinear_.load(std::memory_order_acquire);

            float chunkDeskPeak = 0.0f;
            float chunkMicPeak = 0.0f;

            for (size_t i = 0; i < kOutputFramesPerTick; ++i) {
                if (muteEnv < targetEnv) {
                    muteEnv = std::min(targetEnv, muteEnv + kMuteRampStep);
                } else if (muteEnv > targetEnv) {
                    muteEnv = std::max(targetEnv, muteEnv - kMuteRampStep);
                }

                const float dL = hasDesk ? deskBuf[i * 2 + 0] : 0.0f;
                const float dR = hasDesk ? deskBuf[i * 2 + 1] : 0.0f;
                const float mg = gain * muteEnv;
                const float mL = hasMic ? (micBuf[i * 2 + 0] * mg) : 0.0f;
                const float mR = hasMic ? (micBuf[i * 2 + 1] * mg) : 0.0f;

                chunkDeskPeak = std::max(chunkDeskPeak, std::max(std::fabs(dL), std::fabs(dR)));
                chunkMicPeak = std::max(chunkMicPeak, std::max(std::fabs(mL), std::fabs(mR)));

                outPcm[i * 2 + 0] = FloatToInt16(SoftLimitSample(dL + mL));
                outPcm[i * 2 + 1] = FloatToInt16(SoftLimitSample(dR + mR));
            }

            // Smooth peak hold (~1.5 s gentle decay) so the 2-second console meter reflects real signal.
            smoothDeskPeak = std::max(chunkDeskPeak, smoothDeskPeak * 0.94f);
            smoothMicPeak = std::max(chunkMicPeak, smoothMicPeak * 0.94f);
            desktopPeakDbfs_.store(LinearPeakToDbfs(smoothDeskPeak), std::memory_order_relaxed);
            micPeakDbfs_.store(LinearPeakToDbfs(smoothMicPeak), std::memory_order_relaxed);
            desktopUnderruns_.store(desktopRing_.underruns, std::memory_order_relaxed);
            micUnderruns_.store(micRing_.underruns, std::memory_order_relaxed);

            emittedFrames_.fetch_add(kOutputFramesPerTick, std::memory_order_relaxed);
            if (outputCallback_) {
                outputCallback_(
                    reinterpret_cast<const uint8_t*>(outPcm.data()),
                    outPcm.size() * sizeof(int16_t),
                    chunkPts100ns);
            }

            ++tickIndex;
            ++ticksThisTurn;
        }
    }

    running_.store(false, std::memory_order_release);
}

} // namespace dualamd
