#include "audio/aac_encoder.hpp"
#include "common/hr_util.hpp"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <objbase.h>
#include <wmcodecdsp.h>

#include <algorithm>
#include <cstring>

namespace dualamd {

namespace {

// Windows Media Foundation AAC Encoder MFT supports 96, 128, 160, or 192 kbps for 48 kHz stereo.
uint32_t SnapToSupportedMfAacBitrate(uint32_t requestedBps) {
    if (requestedBps >= 176000) return 192000;
    if (requestedBps >= 144000) return 160000;
    if (requestedBps >= 112000) return 128000;
    return 96000;
}

} // namespace

AacEncoder::~AacEncoder() {
    Shutdown();
}

bool AacEncoder::Initialize(uint32_t bitrateBps, std::string& errorOut) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_) {
        return true;
    }

    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hrCom)) {
        comInitialized_ = true;
    } else if (hrCom != RPC_E_CHANGED_MODE) {
        errorOut = "CoInitializeEx(AacEncoder) failed: " + FormatHResult(hrCom);
        return false;
    }

    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) {
        if (comInitialized_) {
            CoUninitialize();
            comInitialized_ = false;
        }
        errorOut = "MFStartup(MFSTARTUP_LITE) failed: " + FormatHResult(hr);
        return false;
    }
    mfStarted_ = true;

    Microsoft::WRL::ComPtr<IMFTransform> mft;
    hr = CoCreateInstance(
        CLSID_AACMFTEncoder,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&mft));
    if (FAILED(hr) || !mft) {
        ShutdownLocked();
        errorOut = "CoCreateInstance(CLSID_AACMFTEncoder) failed: " + FormatHResult(hr);
        return false;
    }

    bitrateBps_ = SnapToSupportedMfAacBitrate(bitrateBps);

    // Windows AAC Encoder MFT requires setting the output type BEFORE the input type.
    Microsoft::WRL::ComPtr<IMFMediaType> outType;
    hr = MFCreateMediaType(&outType);
    if (FAILED(hr)) {
        ShutdownLocked();
        errorOut = "MFCreateMediaType(AAC output) failed: " + FormatHResult(hr);
        return false;
    }

    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    outType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    outType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, kBitsPerSample);
    outType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kSampleRate);
    outType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kChannels);
    outType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, bitrateBps_ / 8);
    outType->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0); // 0 = raw AAC frames (ISO BMFF MP4)
    outType->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29); // AAC-LC L2

    hr = mft->SetOutputType(0, outType.Get(), 0);
    if (FAILED(hr)) {
        ShutdownLocked();
        errorOut = "IMFTransform::SetOutputType(AAC-LC 48kHz stereo) failed: " + FormatHResult(hr);
        return false;
    }

    // Set 48 kHz 16-bit stereo PCM input type matching WasapiLoopbackCapture.
    Microsoft::WRL::ComPtr<IMFMediaType> inType;
    hr = MFCreateMediaType(&inType);
    if (FAILED(hr)) {
        ShutdownLocked();
        errorOut = "MFCreateMediaType(PCM input) failed: " + FormatHResult(hr);
        return false;
    }

    const uint32_t blockAlign = kChannels * (kBitsPerSample / 8);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    inType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    inType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, kBitsPerSample);
    inType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kSampleRate);
    inType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kChannels);
    inType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, blockAlign);
    inType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kSampleRate * blockAlign);

    hr = mft->SetInputType(0, inType.Get(), 0);
    if (FAILED(hr)) {
        ShutdownLocked();
        errorOut = "IMFTransform::SetInputType(PCM 48kHz stereo) failed: " + FormatHResult(hr);
        return false;
    }

    // Extract AudioSpecificConfig from MF_MT_USER_DATA (follows 12-byte HEAACWAVEINFO prefix).
    audioSpecificConfig_.clear();
    Microsoft::WRL::ComPtr<IMFMediaType> actualOutType;
    if (SUCCEEDED(mft->GetOutputCurrentType(0, &actualOutType)) && actualOutType) {
        UINT32 blobSize = 0;
        if (SUCCEEDED(actualOutType->GetBlobSize(MF_MT_USER_DATA, &blobSize)) && blobSize > 12) {
            std::vector<uint8_t> userData(blobSize);
            if (SUCCEEDED(actualOutType->GetBlob(MF_MT_USER_DATA, userData.data(), blobSize, &blobSize)) &&
                blobSize > 12) {
                audioSpecificConfig_.assign(userData.begin() + 12, userData.begin() + blobSize);
            }
        }
    }
    if (audioSpecificConfig_.empty()) {
        // Standard ISO 14496-3 AudioSpecificConfig for AAC-LC (objectType=2), 48 kHz (idx=3), Stereo (ch=2).
        audioSpecificConfig_ = { 0x11, 0x90 };
    }

    MFT_OUTPUT_STREAM_INFO streamInfo{};
    hr = mft->GetOutputStreamInfo(0, &streamInfo);
    if (SUCCEEDED(hr)) {
        mftProvidesOutputSamples_ =
            (streamInfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        outputBufferSize_ = std::max<DWORD>(streamInfo.cbSize, 8192u);
    } else {
        mftProvidesOutputSamples_ = false;
        outputBufferSize_ = 8192u;
    }

    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    mft_ = std::move(mft);
    initialized_ = true;
    return true;
}

void AacEncoder::Shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    ShutdownLocked();
}

void AacEncoder::ShutdownLocked() {
    mft_.Reset();
    initialized_ = false;
    if (mfStarted_) {
        MFShutdown();
        mfStarted_ = false;
    }
    if (comInitialized_) {
        CoUninitialize();
        comInitialized_ = false;
    }
}

bool AacEncoder::DrainOutputsLocked(const AacPacketCallback& callback) {
    if (!mft_) {
        return false;
    }

    for (;;) {
        MFT_OUTPUT_DATA_BUFFER outBuf{};
        outBuf.dwStreamID = 0;
        Microsoft::WRL::ComPtr<IMFSample> allocatedSample;

        if (!mftProvidesOutputSamples_) {
            Microsoft::WRL::ComPtr<IMFMediaBuffer> memBuf;
            if (FAILED(MFCreateMemoryBuffer(outputBufferSize_, &memBuf))) {
                return false;
            }
            if (FAILED(MFCreateSample(&allocatedSample))) {
                return false;
            }
            if (FAILED(allocatedSample->AddBuffer(memBuf.Get()))) {
                return false;
            }
            outBuf.pSample = allocatedSample.Get();
        }

        DWORD status = 0;
        HRESULT hr = mft_->ProcessOutput(0, 1, &outBuf, &status);
        if (outBuf.pEvents != nullptr) {
            outBuf.pEvents->Release();
            outBuf.pEvents = nullptr;
        }

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (mftProvidesOutputSamples_ && outBuf.pSample != nullptr) {
                outBuf.pSample->Release();
            }
            return true;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (mftProvidesOutputSamples_ && outBuf.pSample != nullptr) {
                outBuf.pSample->Release();
            }
            Microsoft::WRL::ComPtr<IMFMediaType> newType;
            if (SUCCEEDED(mft_->GetOutputAvailableType(0, 0, &newType)) && newType) {
                mft_->SetOutputType(0, newType.Get(), 0);
            }
            continue;
        }
        if (FAILED(hr)) {
            if (mftProvidesOutputSamples_ && outBuf.pSample != nullptr) {
                outBuf.pSample->Release();
            }
            return false;
        }

        IMFSample* produced = outBuf.pSample;
        if (produced != nullptr) {
            LONGLONG samplePts = 0;
            produced->GetSampleTime(&samplePts);

            Microsoft::WRL::ComPtr<IMFMediaBuffer> contigBuf;
            if (SUCCEEDED(produced->ConvertToContiguousBuffer(&contigBuf)) && contigBuf) {
                BYTE* ptr = nullptr;
                DWORD curLen = 0;
                if (SUCCEEDED(contigBuf->Lock(&ptr, nullptr, &curLen)) && ptr != nullptr && curLen > 0) {
                    outputScratch_.assign(ptr, ptr + curLen);
                    contigBuf->Unlock();
                    if (callback) {
                        callback(outputScratch_.data(), outputScratch_.size(), static_cast<int64_t>(samplePts));
                    }
                } else if (ptr != nullptr) {
                    contigBuf->Unlock();
                }
            }

            if (mftProvidesOutputSamples_) {
                produced->Release();
            }
        }
    }
}

bool AacEncoder::EncodePcm(
    const uint8_t* pcmData,
    size_t pcmBytes,
    int64_t pts100ns,
    const AacPacketCallback& callback) {
    if (pcmData == nullptr || pcmBytes == 0) {
        return true;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !mft_) {
        return false;
    }

    Microsoft::WRL::ComPtr<IMFMediaBuffer> inBuf;
    HRESULT hr = MFCreateMemoryBuffer(static_cast<DWORD>(pcmBytes), &inBuf);
    if (FAILED(hr)) {
        return false;
    }

    BYTE* dst = nullptr;
    hr = inBuf->Lock(&dst, nullptr, nullptr);
    if (FAILED(hr) || dst == nullptr) {
        return false;
    }
    std::memcpy(dst, pcmData, pcmBytes);
    inBuf->Unlock();
    inBuf->SetCurrentLength(static_cast<DWORD>(pcmBytes));

    Microsoft::WRL::ComPtr<IMFSample> inSample;
    hr = MFCreateSample(&inSample);
    if (FAILED(hr)) {
        return false;
    }
    inSample->AddBuffer(inBuf.Get());
    inSample->SetSampleTime(static_cast<LONGLONG>(std::max<int64_t>(0, pts100ns)));

    constexpr uint32_t kBytesPerFrame = kChannels * (kBitsPerSample / 8);
    const int64_t numAudioFrames = static_cast<int64_t>(pcmBytes / kBytesPerFrame);
    const int64_t dur100ns = (numAudioFrames * 10'000'000LL) / kSampleRate;
    inSample->SetSampleDuration(static_cast<LONGLONG>(dur100ns));

    hr = mft_->ProcessInput(0, inSample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        if (!DrainOutputsLocked(callback)) {
            return false;
        }
        hr = mft_->ProcessInput(0, inSample.Get(), 0);
    }
    if (FAILED(hr)) {
        return false;
    }

    return DrainOutputsLocked(callback);
}

bool AacEncoder::Flush(const AacPacketCallback& callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || !mft_) {
        return true;
    }

    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    mft_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    return DrainOutputsLocked(callback);
}

} // namespace dualamd
