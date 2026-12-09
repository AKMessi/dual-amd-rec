#include "amf/amf_runtime.hpp"

#include <components/VideoEncoderHEVC.h>
#include <components/VideoEncoderVCE.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <vector>

namespace dualamd {

namespace {

const char* AccelTypeToString(amf::AMF_ACCELERATION_TYPE accel) {
    switch (accel) {
        case amf::AMF_ACCEL_HARDWARE: return "HARDWARE (VCN/VCE)";
        case amf::AMF_ACCEL_GPU: return "GPU";
        case amf::AMF_ACCEL_SOFTWARE: return "SOFTWARE";
        case amf::AMF_ACCEL_NOT_SUPPORTED: return "NOT_SUPPORTED";
        default: return "UNKNOWN";
    }
}

bool ContainsCaseInsensitive(const std::wstring& haystack, const std::wstring& needle) {
    if (needle.empty()) return true;
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needle.begin(), needle.end(),
        [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); });
    return it != haystack.end();
}

bool ReadRegString(HKEY hKey, const wchar_t* valueName, std::wstring& outVal) {
    DWORD type = 0;
    DWORD byteSize = 0;
    if (RegQueryValueExW(hKey, valueName, nullptr, &type, nullptr, &byteSize) != ERROR_SUCCESS) {
        return false;
    }
    if ((type != REG_SZ && type != REG_EXPAND_SZ && type != REG_MULTI_SZ) || byteSize < sizeof(wchar_t)) {
        return false;
    }
    std::vector<wchar_t> buf(byteSize / sizeof(wchar_t) + 1, L'\0');
    if (RegQueryValueExW(hKey, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &byteSize) != ERROR_SUCCESS) {
        return false;
    }
    // For REG_MULTI_SZ, take the first null-terminated string (path to the adapter's UMD DLL).
    outVal.assign(buf.data());
    return !outVal.empty();
}

} // namespace

AmfRuntime::~AmfRuntime() {
    Shutdown();
}

std::string AmfRuntime::FormatAmfVersion(amf_uint64 version) {
    std::ostringstream oss;
    oss << AMF_GET_MAJOR_VERSION(version) << "."
        << AMF_GET_MINOR_VERSION(version) << "."
        << AMF_GET_SUBMINOR_VERSION(version) << "."
        << AMF_GET_BUILD_VERSION(version);
    return oss.str();
}

std::wstring AmfRuntime::FindAdapterDriverStoreAmfDll(uint32_t vendorId, uint32_t deviceId) {
    if (vendorId == 0 || deviceId == 0) {
        return {};
    }

    std::wostringstream targetMatch;
    targetMatch << L"ven_" << std::hex << std::nouppercase << std::setw(4) << std::setfill(L'0') << vendorId
                << L"&dev_" << std::setw(4) << std::setfill(L'0') << deviceId;
    const std::wstring matchNeedle = targetMatch.str();

    constexpr const wchar_t* kDisplayClassPath =
        L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";

    HKEY classKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kDisplayClassPath, 0, KEY_READ, &classKey) != ERROR_SUCCESS) {
        return {};
    }

    std::wstring foundPath;
    for (DWORD idx = 0;; ++idx) {
        wchar_t subName[64]{};
        DWORD subNameLen = static_cast<DWORD>(std::size(subName));
        LONG enumRes = RegEnumKeyExW(classKey, idx, subName, &subNameLen, nullptr, nullptr, nullptr, nullptr);
        if (enumRes == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (enumRes != ERROR_SUCCESS) {
            continue;
        }

        HKEY subKey = nullptr;
        if (RegOpenKeyExW(classKey, subName, 0, KEY_READ, &subKey) != ERROR_SUCCESS) {
            continue;
        }

        std::wstring matchingId;
        std::wstring umdPath;
        bool matched = ReadRegString(subKey, L"MatchingDeviceId", matchingId) &&
                       ContainsCaseInsensitive(matchingId, matchNeedle);
        if (matched && ReadRegString(subKey, L"UserModeDriverName", umdPath)) {
            std::error_code ec;
            std::filesystem::path driverDir = std::filesystem::path(umdPath).parent_path();
            std::filesystem::path amfDrv = driverDir / L"amfrtdrv64.dll";
            if (std::filesystem::exists(amfDrv, ec)) {
                foundPath = amfDrv.wstring();
                RegCloseKey(subKey);
                break;
            }
        }

        RegCloseKey(subKey);
    }

    RegCloseKey(classKey);
    return foundPath;
}

bool AmfRuntime::TryInitFromDll(
    const std::wstring& dllPath,
    bool alteredSearchPath,
    ID3D11Device* encodeD3D11Device,
    std::string& errorOut) {
    Shutdown();

    HMODULE mod = nullptr;
    if (alteredSearchPath) {
        mod = LoadLibraryExW(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    } else {
        mod = LoadLibraryW(dllPath.c_str());
    }
    if (mod == nullptr) {
        DWORD err = GetLastError();
        errorOut = "LoadLibrary(" + WideToUtf8(dllPath) + ") failed (Win32 error " + std::to_string(err) + ").";
        return false;
    }
    dll_.Reset(mod);

    wchar_t resolvedBuf[MAX_PATH * 2]{};
    DWORD resolvedLen = GetModuleFileNameW(dll_.Get(), resolvedBuf, static_cast<DWORD>(std::size(resolvedBuf)));
    loadedDllPath_ = (resolvedLen > 0) ? WideToUtf8(std::wstring_view(resolvedBuf, resolvedLen)) : WideToUtf8(dllPath);

    auto queryVersionFn = reinterpret_cast<AMFQueryVersion_Fn>(
        GetProcAddress(dll_.Get(), AMF_QUERY_VERSION_FUNCTION_NAME));
    if (queryVersionFn == nullptr) {
        errorOut = "Failed to resolve AMFQueryVersion from " + loadedDllPath_;
        Shutdown();
        return false;
    }

    auto initFn = reinterpret_cast<AMFInit_Fn>(
        GetProcAddress(dll_.Get(), AMF_INIT_FUNCTION_NAME));
    if (initFn == nullptr) {
        errorOut = "Failed to resolve AMFInit from " + loadedDllPath_;
        Shutdown();
        return false;
    }

    AMF_RESULT res = queryVersionFn(&runtimeVersion_);
    if (res != AMF_OK) {
        errorOut = "AMFQueryVersion failed: " + FormatAmfResult(res);
        Shutdown();
        return false;
    }

    // Negotiate min(runtimeVersion, AMF_FULL_VERSION) so newer AMF headers work seamlessly
    // against slightly older Vega 8 driver runtime builds.
    negotiatedVersion_ = std::min<amf_uint64>(runtimeVersion_, static_cast<amf_uint64>(AMF_FULL_VERSION));
    res = initFn(negotiatedVersion_, &factory_);
    if (res != AMF_OK || factory_ == nullptr) {
        if (negotiatedVersion_ != runtimeVersion_) {
            negotiatedVersion_ = runtimeVersion_;
            res = initFn(negotiatedVersion_, &factory_);
        }
        if (res != AMF_OK || factory_ == nullptr) {
            errorOut = "AMFInit(v" + FormatAmfVersion(negotiatedVersion_) + ") failed: " + FormatAmfResult(res);
            Shutdown();
            return false;
        }
    }

    res = factory_->CreateContext(&context_);
    if (res != AMF_OK || !context_) {
        errorOut = "AMFFactory::CreateContext failed: " + FormatAmfResult(res);
        Shutdown();
        return false;
    }

    res = context_->InitDX11(encodeD3D11Device, amf::AMF_DX11_0);
    if (res != AMF_OK) {
        errorOut = "AMFContext::InitDX11(encodeD3D11Device) failed: " + FormatAmfResult(res);
        Shutdown();
        return false;
    }

    return true;
}

bool AmfRuntime::HasAnyHardwareEncoder() const {
    if (!IsInitialized()) {
        return false;
    }
    const wchar_t* codecs[2] = { AMFVideoEncoder_HEVC, AMFVideoEncoderVCE_AVC };
    for (const wchar_t* id : codecs) {
        amf::AMFComponentPtr comp;
        if (factory_->CreateComponent(Context(), id, &comp) == AMF_OK && comp) {
            comp->Terminate();
            return true;
        }
    }
    return false;
}

bool AmfRuntime::Initialize(
    ID3D11Device* encodeD3D11Device,
    uint32_t encodeVendorId,
    uint32_t encodeDeviceId,
    std::string& errorOut) {
    Shutdown();

    if (encodeD3D11Device == nullptr) {
        errorOut = "AmfRuntime::Initialize requires a non-null encode ID3D11Device.";
        return false;
    }

    // 1. Standard path: load System32\amfrt64.dll via LoadLibraryW.
    std::string primaryErr;
    bool primaryOk = TryInitFromDll(AMF_DLL_NAME, false, encodeD3D11Device, primaryErr);
    if (primaryOk && HasAnyHardwareEncoder()) {
        return true;
    }

    // 2. Split-branch dual-AMD fallback (e.g., RX 6400 on 32.0.x RDNA2 branch + Vega 8 on 31.0.x branch):
    // System32\amfrt64.dll forwards to the newer RDNA2 driver's amfrtdrv64.dll, which may return
    // AMF_CODEC_NOT_SUPPORTED for Vega 8's separate driver branch. Load the encode adapter's own
    // DriverStore amfrtdrv64.dll directly using LOAD_WITH_ALTERED_SEARCH_PATH so it binds to Vega 8's
    // matching amdenc64.dll / AMDh264Enc64.dll / AMDh265Enc64.dll.
    std::wstring adapterAmfDll = FindAdapterDriverStoreAmfDll(encodeVendorId, encodeDeviceId);
    if (!adapterAmfDll.empty()) {
        LogInfo("System amfrt64.dll reported no encoder on encode adapter (split AMD driver branch); "
                "loading adapter-matched AMF runtime: " + WideToUtf8(adapterAmfDll));
        std::string fallbackErr;
        if (TryInitFromDll(adapterAmfDll, true, encodeD3D11Device, fallbackErr)) {
            if (HasAnyHardwareEncoder()) {
                return true;
            }
            errorOut = "Adapter-matched AMF runtime (" + loadedDllPath_ +
                       ") initialized DX11 context, but neither HEVC nor AVC encoder is available.";
            Shutdown();
            return false;
        }
        errorOut = "Standard amfrt64.dll did not expose encoder on encode GPU, and adapter-matched fallback failed: " +
                   fallbackErr;
        return false;
    }

    if (primaryOk) {
        // Leave primary initialized only if caller wants probe diagnostics, otherwise report clear error.
        errorOut = "amfrt64.dll initialized DX11 context, but neither HEVC nor AVC hardware encoder is exposed on this adapter.";
        Shutdown();
        return false;
    }

    errorOut = primaryErr;
    return false;
}

void AmfRuntime::Shutdown() {
    if (context_) {
        context_->Terminate();
        context_.Release();
    }
    factory_ = nullptr;
    runtimeVersion_ = 0;
    negotiatedVersion_ = 0;
    loadedDllPath_.clear();
    dll_.Reset();
}

AmfCodecProbeResult AmfRuntime::ProbeEncoder(bool hevc, int32_t testWidth, int32_t testHeight) const {
    AmfCodecProbeResult out{};
    out.codecLabel = hevc ? "HEVC (AMFVideoEncoderHW_HEVC)" : "AVC (AMFVideoEncoderVCE_AVC)";

    if (!IsInitialized()) {
        out.error = "AMF runtime is not initialized.";
        return out;
    }

    const wchar_t* componentId = hevc ? AMFVideoEncoder_HEVC : AMFVideoEncoderVCE_AVC;
    amf::AMFComponentPtr encoder;
    AMF_RESULT res = factory_->CreateComponent(Context(), componentId, &encoder);
    if (res != AMF_OK || !encoder) {
        out.error = "CreateComponent failed: " + FormatAmfResult(res);
        return out;
    }
    out.componentCreated = true;

    amf::AMFCapsPtr caps;
    res = encoder->GetCaps(&caps);
    if (res == AMF_OK && caps) {
        out.capsQueried = true;
        amf::AMF_ACCELERATION_TYPE accel = caps->GetAccelerationType();
        out.accelTypeName = AccelTypeToString(accel);
        out.hardwareAccelerated = (accel == amf::AMF_ACCEL_HARDWARE || accel == amf::AMF_ACCEL_GPU);

        amf::AMFIOCapsPtr inCaps;
        if (caps->GetInputCaps(&inCaps) == AMF_OK && inCaps) {
            inCaps->GetWidthRange(&out.minWidth, &out.maxWidth);
            inCaps->GetHeightRange(&out.minHeight, &out.maxHeight);
            out.vertAlign = inCaps->GetVertAlign();

            amf_int32 numFormats = inCaps->GetNumOfFormats();
            for (amf_int32 i = 0; i < numFormats; ++i) {
                amf::AMF_SURFACE_FORMAT fmt = amf::AMF_SURFACE_UNKNOWN;
                amf_bool native = false;
                if (inCaps->GetFormatAt(i, &fmt, &native) == AMF_OK && fmt == amf::AMF_SURFACE_NV12) {
                    out.nv12Supported = true;
                }
            }

            amf_int32 numMem = inCaps->GetNumOfMemoryTypes();
            for (amf_int32 i = 0; i < numMem; ++i) {
                amf::AMF_MEMORY_TYPE memType = amf::AMF_MEMORY_UNKNOWN;
                amf_bool native = false;
                if (inCaps->GetMemoryTypeAt(i, &memType, &native) == AMF_OK && memType == amf::AMF_MEMORY_DX11) {
                    out.dx11Supported = true;
                }
            }
        }

        if (hevc) {
            amf_int64 val = 0;
            amf_bool bval = false;
            if (caps->GetProperty(AMF_VIDEO_ENCODER_HEVC_CAP_MAX_BITRATE, &val) == AMF_OK) out.maxBitrate = val;
            if (caps->GetProperty(AMF_VIDEO_ENCODER_HEVC_CAP_MAX_PROFILE, &val) == AMF_OK) out.maxProfile = val;
            if (caps->GetProperty(AMF_VIDEO_ENCODER_HEVC_CAP_MAX_LEVEL, &val) == AMF_OK) out.maxLevel = val;
            if (caps->GetProperty(AMF_VIDEO_ENCODER_HEVC_CAP_NUM_OF_HW_INSTANCES, &val) == AMF_OK) out.numHwInstances = val;
            if (caps->GetProperty(AMF_VIDEO_ENCODER_HEVC_CAP_QUERY_TIMEOUT_SUPPORT, &bval) == AMF_OK) out.queryTimeoutSupported = bval;
            out.bFramesSupported = false;
        } else {
            amf_int64 val = 0;
            amf_bool bval = false;
            if (caps->GetProperty(AMF_VIDEO_ENCODER_CAP_MAX_BITRATE, &val) == AMF_OK) out.maxBitrate = val;
            if (caps->GetProperty(AMF_VIDEO_ENCODER_CAP_MAX_PROFILE, &val) == AMF_OK) out.maxProfile = val;
            if (caps->GetProperty(AMF_VIDEO_ENCODER_CAP_MAX_LEVEL, &val) == AMF_OK) out.maxLevel = val;
            if (caps->GetProperty(AMF_VIDEO_ENCODER_CAP_NUM_OF_HW_INSTANCES, &val) == AMF_OK) out.numHwInstances = val;
            if (caps->GetProperty(AMF_VIDEO_ENCODER_CAP_QUERY_TIMEOUT_SUPPORT, &bval) == AMF_OK) out.queryTimeoutSupported = bval;
            if (caps->GetProperty(AMF_VIDEO_ENCODER_CAP_BFRAMES, &bval) == AMF_OK) out.bFramesSupported = bval;
        }
    }

    // Configure VCN 1.0 safe parameters and run a real Init() + NV12 DX11 surface allocation test.
    if (hevc) {
        res = encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_USAGE, static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_USAGE_TRANSCODING));
        if (res != AMF_OK) {
            out.error = "SetProperty(HEVC_USAGE) failed: " + FormatAmfResult(res);
            encoder->Terminate();
            return out;
        }
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET, static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_QUALITY));
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_PROFILE, static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN));
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_TIER, static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_TIER_MAIN));
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_PROFILE_LEVEL, static_cast<amf_int64>(AMF_LEVEL_4_1));
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_MAX_NUM_REFRAMES, static_cast<amf_int64>(2));
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, AMFConstructSize(testWidth, testHeight));
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMERATE, AMFConstructRate(60, 1));
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD, static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_CONSTANT_QP));
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_QP_I, static_cast<amf_int64>(18));
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_QP_P, static_cast<amf_int64>(20));
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, static_cast<amf_int64>(120));
    } else {
        res = encoder->SetProperty(AMF_VIDEO_ENCODER_USAGE, static_cast<amf_int64>(AMF_VIDEO_ENCODER_USAGE_TRANSCODING));
        if (res != AMF_OK) {
            out.error = "SetProperty(AVC_USAGE) failed: " + FormatAmfResult(res);
            encoder->Terminate();
            return out;
        }
        encoder->SetProperty(AMF_VIDEO_ENCODER_QUALITY_PRESET, static_cast<amf_int64>(AMF_VIDEO_ENCODER_QUALITY_PRESET_BALANCED));
        encoder->SetProperty(AMF_VIDEO_ENCODER_PROFILE, static_cast<amf_int64>(AMF_VIDEO_ENCODER_PROFILE_HIGH));
        encoder->SetProperty(AMF_VIDEO_ENCODER_FRAMESIZE, AMFConstructSize(testWidth, testHeight));
        encoder->SetProperty(AMF_VIDEO_ENCODER_FRAMERATE, AMFConstructRate(60, 1));
        encoder->SetProperty(AMF_VIDEO_ENCODER_B_PIC_PATTERN, static_cast<amf_int64>(0)); // VCN 1.0: disable B-frames
        encoder->SetProperty(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD, static_cast<amf_int64>(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CONSTANT_QP));
        encoder->SetProperty(AMF_VIDEO_ENCODER_QP_I, static_cast<amf_int64>(22));
        encoder->SetProperty(AMF_VIDEO_ENCODER_QP_P, static_cast<amf_int64>(22));
        encoder->SetProperty(AMF_VIDEO_ENCODER_QP_B, static_cast<amf_int64>(22));
        encoder->SetProperty(AMF_VIDEO_ENCODER_IDR_PERIOD, static_cast<amf_int64>(120));
    }

    res = encoder->Init(amf::AMF_SURFACE_NV12, testWidth, testHeight);
    if (res != AMF_OK) {
        out.error = "AMFComponent::Init(NV12, " + std::to_string(testWidth) + "x" +
                    std::to_string(testHeight) + ") failed: " + FormatAmfResult(res);
        encoder->Terminate();
        return out;
    }
    out.initSucceeded = true;

    amf::AMFVariant extraVar;
    const wchar_t* extraProp = hevc ? AMF_VIDEO_ENCODER_HEVC_EXTRADATA : AMF_VIDEO_ENCODER_EXTRADATA;
    if (encoder->GetProperty(extraProp, &extraVar) == AMF_OK &&
        extraVar.type == amf::AMF_VARIANT_INTERFACE &&
        extraVar.pInterface != nullptr) {
        amf::AMFBufferPtr extraBuf(extraVar.pInterface);
        if (extraBuf) {
            out.extraDataBytes = extraBuf->GetSize();
        }
    }

    amf::AMFSurfacePtr testSurface;
    res = context_->AllocSurface(amf::AMF_MEMORY_DX11, amf::AMF_SURFACE_NV12, testWidth, testHeight, &testSurface);
    if (res == AMF_OK && testSurface) {
        out.surfaceAllocSucceeded = true;
    } else {
        out.error = "AMFContext::AllocSurface(DX11, NV12) failed: " + FormatAmfResult(res);
    }

    encoder->Terminate();
    return out;
}

} // namespace dualamd
