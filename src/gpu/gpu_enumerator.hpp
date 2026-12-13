#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dualamd {

constexpr uint32_t kAmdVendorId = 0x1002;

struct OutputInfo {
    uint32_t outputIndex = 0;
    std::wstring deviceName;
    RECT desktopCoordinates{};
    bool attachedToDesktop = false;
    bool isPrimary = false;
    uint32_t width = 0;        // Current active physical desktop width
    uint32_t height = 0;       // Current active physical desktop height
    uint32_t refreshHz = 0;    // Current active refresh rate (Hz)
    uint32_t maxWidth = 0;     // Maximum panel/mode width supported by display
    uint32_t maxHeight = 0;    // Maximum panel/mode height supported by display
    uint32_t maxRefreshHz = 0; // Maximum refresh rate (Hz) reported across modes
    bool supports1080p = false;
    bool supports1440p = false;
    bool supports4k = false;
};

struct GpuAdapterInfo {
    uint32_t adapterIndex = 0;
    std::wstring description;
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    uint32_t subSysId = 0;
    uint32_t revision = 0;
    uint64_t dedicatedVideoMemory = 0;
    uint64_t dedicatedSystemMemory = 0;
    uint64_t sharedSystemMemory = 0;
    LUID adapterLuid{};
    uint32_t flags = 0;
    bool isSoftware = false;
    bool isAmd = false;
    bool isVega = false;
    bool hasPrimaryOutput = false;
    std::vector<OutputInfo> outputs;
};

struct SelectedGpus {
    uint32_t captureAdapterIndex = 0;
    uint32_t captureOutputIndex = 0;
    uint32_t encodeAdapterIndex = 0;
    GpuAdapterInfo captureInfo;
    GpuAdapterInfo encodeInfo;
};

struct D3D11DeviceBundle {
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_11_0;
    GpuAdapterInfo info;
};

class GpuEnumerator {
public:
    static bool EnumerateAdapters(std::vector<GpuAdapterInfo>& outAdapters, std::string& errorOut);

    static bool SelectGpus(
        const std::vector<GpuAdapterInfo>& adapters,
        std::optional<uint32_t> captureOverride,
        std::optional<uint32_t> encodeOverride,
        SelectedGpus& outSelected,
        std::string& errorOut);

    static void PrintAdapterList(
        const std::vector<GpuAdapterInfo>& adapters,
        const SelectedGpus* selected);

    static bool CreateDeviceForAdapter(
        uint32_t adapterIndex,
        bool enableMultithreadProtection,
        D3D11DeviceBundle& outBundle,
        std::string& errorOut);

    static bool GetOutputForAdapter(
        IDXGIAdapter1* adapter,
        uint32_t outputIndex,
        Microsoft::WRL::ComPtr<IDXGIOutput1>& outOutput1,
        DXGI_OUTPUT_DESC& outDesc,
        std::string& errorOut);

    static std::string FeatureLevelToString(D3D_FEATURE_LEVEL fl);
};

} // namespace dualamd
