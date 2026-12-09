#pragma once

#include "common/hr_util.hpp"

#include <d3d11.h>

#include <core/Context.h>
#include <core/Factory.h>
#include <core/Version.h>

#include <cstdint>
#include <string>

namespace dualamd {

struct AmfCodecProbeResult {
    std::string codecLabel;
    bool componentCreated = false;
    bool capsQueried = false;
    bool hardwareAccelerated = false;
    bool nv12Supported = false;
    bool dx11Supported = false;
    bool queryTimeoutSupported = false;
    bool bFramesSupported = false;
    bool initSucceeded = false;
    bool surfaceAllocSucceeded = false;
    int32_t minWidth = 0;
    int32_t maxWidth = 0;
    int32_t minHeight = 0;
    int32_t maxHeight = 0;
    int32_t vertAlign = 0;
    int64_t maxBitrate = 0;
    int64_t maxProfile = 0;
    int64_t maxLevel = 0;
    int64_t numHwInstances = 0;
    size_t extraDataBytes = 0;
    std::string accelTypeName;
    std::string error;
};

class AmfRuntime {
public:
    AmfRuntime() = default;
    ~AmfRuntime();

    AmfRuntime(const AmfRuntime&) = delete;
    AmfRuntime& operator=(const AmfRuntime&) = delete;

    // Dynamically loads amfrt64.dll (falling back to the encode adapter's own DriverStore
    // amfrtdrv64.dll on split-branch dual-AMD systems such as RX 6400 + Vega 8), resolves
    // AMFQueryVersion / AMFInit, creates AMFContext, and binds it explicitly to encodeD3D11Device.
    bool Initialize(
        ID3D11Device* encodeD3D11Device,
        uint32_t encodeVendorId,
        uint32_t encodeDeviceId,
        std::string& errorOut);
    void Shutdown();

    bool IsInitialized() const { return context_ != nullptr && factory_ != nullptr; }

    amf_uint64 RuntimeVersion() const { return runtimeVersion_; }
    amf_uint64 NegotiatedVersion() const { return negotiatedVersion_; }
    const std::string& LoadedDllPath() const { return loadedDllPath_; }
    amf::AMFFactory* Factory() const { return factory_; }
    amf::AMFContext* Context() const { return static_cast<amf::AMFContext*>(context_); }

    static std::string FormatAmfVersion(amf_uint64 version);

    // Self-test encoder capabilities, Init/Terminate, and DX11 NV12 surface allocation on Vega 8.
    AmfCodecProbeResult ProbeEncoder(bool hevc, int32_t testWidth = 1920, int32_t testHeight = 1080) const;

private:
    bool TryInitFromDll(
        const std::wstring& dllPath,
        bool alteredSearchPath,
        ID3D11Device* encodeD3D11Device,
        std::string& errorOut);
    bool HasAnyHardwareEncoder() const;
    static std::wstring FindAdapterDriverStoreAmfDll(uint32_t vendorId, uint32_t deviceId);

    ScopedLibrary dll_;
    amf::AMFFactory* factory_ = nullptr;
    amf::AMFContextPtr context_;
    amf_uint64 runtimeVersion_ = 0;
    amf_uint64 negotiatedVersion_ = 0;
    std::string loadedDllPath_;
};

} // namespace dualamd
