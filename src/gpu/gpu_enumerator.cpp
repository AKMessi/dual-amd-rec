#include "gpu/gpu_enumerator.hpp"
#include "common/hr_util.hpp"

#include <d3d10.h>

#include <algorithm>
#include <cwctype>
#include <iomanip>
#include <iostream>
#include <sstream>

namespace dualamd {

namespace {

bool ContainsCaseInsensitive(const std::wstring& haystack, const std::wstring& needle) {
    if (needle.empty()) {
        return true;
    }
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needle.begin(), needle.end(),
        [](wchar_t a, wchar_t b) {
            return std::towlower(a) == std::towlower(b);
        });
    return it != haystack.end();
}

std::string FormatLuid(const LUID& luid) {
    std::ostringstream oss;
    oss << std::hex << std::uppercase << std::setw(8) << std::setfill('0')
        << static_cast<uint32_t>(luid.HighPart) << ":"
        << std::setw(8) << std::setfill('0') << static_cast<uint32_t>(luid.LowPart);
    return oss.str();
}

} // namespace

bool GpuEnumerator::EnumerateAdapters(std::vector<GpuAdapterInfo>& outAdapters, std::string& errorOut) {
    outAdapters.clear();

    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        errorOut = "CreateDXGIFactory1 failed: " + FormatHResult(hr);
        return false;
    }

    for (UINT idx = 0;; ++idx) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        hr = factory->EnumAdapters1(idx, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        if (FAILED(hr)) {
            errorOut = "IDXGIFactory1::EnumAdapters1(" + std::to_string(idx) + ") failed: " + FormatHResult(hr);
            return false;
        }

        DXGI_ADAPTER_DESC1 desc{};
        hr = adapter->GetDesc1(&desc);
        if (FAILED(hr)) {
            errorOut = "IDXGIAdapter1::GetDesc1(" + std::to_string(idx) + ") failed: " + FormatHResult(hr);
            return false;
        }

        GpuAdapterInfo info{};
        info.adapterIndex = idx;
        info.description = desc.Description;
        info.vendorId = desc.VendorId;
        info.deviceId = desc.DeviceId;
        info.subSysId = desc.SubSysId;
        info.revision = desc.Revision;
        info.dedicatedVideoMemory = desc.DedicatedVideoMemory;
        info.dedicatedSystemMemory = desc.DedicatedSystemMemory;
        info.sharedSystemMemory = desc.SharedSystemMemory;
        info.adapterLuid = desc.AdapterLuid;
        info.flags = desc.Flags;
        info.isSoftware = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
        info.isAmd = (desc.VendorId == kAmdVendorId) && !info.isSoftware;
        info.isVega = info.isAmd && ContainsCaseInsensitive(info.description, L"Vega");

        for (UINT outIdx = 0;; ++outIdx) {
            Microsoft::WRL::ComPtr<IDXGIOutput> output;
            HRESULT outHr = adapter->EnumOutputs(outIdx, &output);
            if (outHr == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (FAILED(outHr)) {
                continue;
            }

            DXGI_OUTPUT_DESC outDesc{};
            if (FAILED(output->GetDesc(&outDesc))) {
                continue;
            }

            OutputInfo outInfo{};
            outInfo.outputIndex = outIdx;
            outInfo.deviceName = outDesc.DeviceName;
            outInfo.desktopCoordinates = outDesc.DesktopCoordinates;
            outInfo.attachedToDesktop = (outDesc.AttachedToDesktop != FALSE);
            outInfo.width = static_cast<uint32_t>(
                std::max<LONG>(0, outDesc.DesktopCoordinates.right - outDesc.DesktopCoordinates.left));
            outInfo.height = static_cast<uint32_t>(
                std::max<LONG>(0, outDesc.DesktopCoordinates.bottom - outDesc.DesktopCoordinates.top));
            outInfo.isPrimary = outInfo.attachedToDesktop &&
                                outDesc.DesktopCoordinates.left == 0 &&
                                outDesc.DesktopCoordinates.top == 0;

            // Query true physical current display mode (unaffected by DPI scaling) + refresh rate.
            DEVMODEW curMode{};
            curMode.dmSize = sizeof(curMode);
            if (EnumDisplaySettingsExW(outDesc.DeviceName, ENUM_CURRENT_SETTINGS, &curMode, 0) != FALSE) {
                if (curMode.dmPelsWidth > 0 && curMode.dmPelsHeight > 0) {
                    outInfo.width = curMode.dmPelsWidth;
                    outInfo.height = curMode.dmPelsHeight;
                }
                if (curMode.dmDisplayFrequency > 1) {
                    outInfo.refreshHz = curMode.dmDisplayFrequency;
                }
            }

            outInfo.maxWidth = outInfo.width;
            outInfo.maxHeight = outInfo.height;
            outInfo.maxRefreshHz = outInfo.refreshHz;

            auto recordSupportedMode = [&](uint32_t mw, uint32_t mh, uint32_t hz) {
                if (mw == 0 || mh == 0) return;
                const uint64_t area = static_cast<uint64_t>(mw) * static_cast<uint64_t>(mh);
                const uint64_t bestArea = static_cast<uint64_t>(outInfo.maxWidth) * static_cast<uint64_t>(outInfo.maxHeight);
                if (area > bestArea || (area == bestArea && hz > outInfo.maxRefreshHz)) {
                    outInfo.maxWidth = mw;
                    outInfo.maxHeight = mh;
                }
                if (hz > outInfo.maxRefreshHz) {
                    outInfo.maxRefreshHz = hz;
                }
                if (mw >= 1920u && mh >= 1080u) outInfo.supports1080p = true;
                if (mw >= 2560u && mh >= 1440u) outInfo.supports1440p = true;
                if (mw >= 3840u && mh >= 2160u) outInfo.supports4k = true;
            };
            recordSupportedMode(outInfo.width, outInfo.height, outInfo.refreshHz);

            // Enumerate all display modes via DXGI (preferred) and GDI EnumDisplaySettingsExW (fallback)
            // so we reliably detect true 1440p / 4K panel capability even if Windows is scaled or set lower.
            UINT numModes = 0;
            constexpr UINT kModeFlags = DXGI_ENUM_MODES_INTERLACED | DXGI_ENUM_MODES_SCALING;
            if (SUCCEEDED(output->GetDisplayModeList(DXGI_FORMAT_B8G8R8A8_UNORM, kModeFlags, &numModes, nullptr)) &&
                numModes > 0) {
                std::vector<DXGI_MODE_DESC> modes(numModes);
                if (SUCCEEDED(output->GetDisplayModeList(DXGI_FORMAT_B8G8R8A8_UNORM, kModeFlags, &numModes, modes.data()))) {
                    for (UINT m = 0; m < numModes; ++m) {
                        uint32_t hz = 0;
                        if (modes[m].RefreshRate.Denominator > 0) {
                            hz = static_cast<uint32_t>(
                                (static_cast<uint64_t>(modes[m].RefreshRate.Numerator) +
                                 modes[m].RefreshRate.Denominator / 2) /
                                modes[m].RefreshRate.Denominator);
                        }
                        recordSupportedMode(modes[m].Width, modes[m].Height, hz);
                    }
                }
            }

            DEVMODEW enumMode{};
            enumMode.dmSize = sizeof(enumMode);
            for (DWORD modeNum = 0; EnumDisplaySettingsExW(outDesc.DeviceName, modeNum, &enumMode, 0) != FALSE; ++modeNum) {
                recordSupportedMode(enumMode.dmPelsWidth, enumMode.dmPelsHeight, enumMode.dmDisplayFrequency);
            }

            if (outInfo.isPrimary) {
                info.hasPrimaryOutput = true;
            }
            info.outputs.push_back(std::move(outInfo));
        }

        outAdapters.push_back(std::move(info));
    }

    if (outAdapters.empty()) {
        errorOut = "No DXGI adapters were found on this system.";
        return false;
    }

    return true;
}

bool GpuEnumerator::SelectGpus(
    const std::vector<GpuAdapterInfo>& adapters,
    std::optional<uint32_t> captureOverride,
    std::optional<uint32_t> encodeOverride,
    SelectedGpus& outSelected,
    std::string& errorOut) {
    if (adapters.empty()) {
        errorOut = "Adapter list is empty.";
        return false;
    }

    // 1. Resolve Capture GPU (must own an active display output for DXGI Desktop Duplication)
    std::optional<uint32_t> capIdx;
    uint32_t capOutIdx = 0;

    if (captureOverride.has_value()) {
        if (*captureOverride >= adapters.size()) {
            errorOut = "--capture-gpu index " + std::to_string(*captureOverride) +
                       " is out of range (found " + std::to_string(adapters.size()) + " adapters).";
            return false;
        }
        capIdx = *captureOverride;
        const auto& a = adapters[*capIdx];
        bool foundOut = false;
        for (const auto& o : a.outputs) {
            if (o.isPrimary) {
                capOutIdx = o.outputIndex;
                foundOut = true;
                break;
            }
        }
        if (!foundOut && !a.outputs.empty()) {
            for (const auto& o : a.outputs) {
                if (o.attachedToDesktop) {
                    capOutIdx = o.outputIndex;
                    foundOut = true;
                    break;
                }
            }
            if (!foundOut) {
                capOutIdx = a.outputs.front().outputIndex;
            }
        }
    } else {
        // Auto-detect: adapter owning the primary active IDXGIOutput
        for (const auto& a : adapters) {
            if (a.isSoftware) continue;
            for (const auto& o : a.outputs) {
                if (o.isPrimary) {
                    capIdx = a.adapterIndex;
                    capOutIdx = o.outputIndex;
                    break;
                }
            }
            if (capIdx.has_value()) break;
        }
        // Fallback: any hardware adapter with an attached desktop output
        if (!capIdx.has_value()) {
            for (const auto& a : adapters) {
                if (a.isSoftware) continue;
                for (const auto& o : a.outputs) {
                    if (o.attachedToDesktop) {
                        capIdx = a.adapterIndex;
                        capOutIdx = o.outputIndex;
                        break;
                    }
                }
                if (capIdx.has_value()) break;
            }
        }
        // Final fallback: adapter 0
        if (!capIdx.has_value()) {
            capIdx = 0;
            capOutIdx = 0;
        }
    }

    // 2. Resolve Encode GPU (Explicitly Vega 8, falling back to secondary AMD 0x1002 adapter)
    std::optional<uint32_t> encIdx;

    if (encodeOverride.has_value()) {
        if (*encodeOverride >= adapters.size()) {
            errorOut = "--encode-gpu index " + std::to_string(*encodeOverride) +
                       " is out of range (found " + std::to_string(adapters.size()) + " adapters).";
            return false;
        }
        if (adapters[*encodeOverride].isSoftware) {
            errorOut = "--encode-gpu index " + std::to_string(*encodeOverride) +
                       " is a software adapter and cannot run AMF hardware encoding.";
            return false;
        }
        encIdx = *encodeOverride;
    } else {
        // Priority 1: Distinct AMD Vega iGPU adapter
        for (const auto& a : adapters) {
            if (a.isVega && a.adapterIndex != *capIdx) {
                encIdx = a.adapterIndex;
                break;
            }
        }
        // Priority 2: Secondary AMD hardware adapter (VendorId == 0x1002) distinct from capture GPU
        if (!encIdx.has_value()) {
            for (const auto& a : adapters) {
                if (a.isAmd && a.adapterIndex != *capIdx) {
                    encIdx = a.adapterIndex;
                    break;
                }
            }
        }
        // Priority 3: Any AMD hardware adapter (single-GPU fallback)
        if (!encIdx.has_value()) {
            for (const auto& a : adapters) {
                if (a.isAmd) {
                    encIdx = a.adapterIndex;
                    break;
                }
            }
        }
        if (!encIdx.has_value()) {
            errorOut = "No AMD GPU (VendorId 0x1002) found for AMF hardware encoding. Use --list-gpus to inspect adapters.";
            return false;
        }
    }

    outSelected.captureAdapterIndex = *capIdx;
    outSelected.captureOutputIndex = capOutIdx;
    outSelected.encodeAdapterIndex = *encIdx;
    outSelected.captureInfo = adapters[*capIdx];
    outSelected.encodeInfo = adapters[*encIdx];
    return true;
}

void GpuEnumerator::PrintAdapterList(
    const std::vector<GpuAdapterInfo>& adapters,
    const SelectedGpus* selected) {
    std::cout << "DXGI Adapters (" << adapters.size() << " found):\n";
    std::cout << "------------------------------------------------------------------------\n";

    for (const auto& a : adapters) {
        std::string tags;
        if (selected != nullptr) {
            if (a.adapterIndex == selected->captureAdapterIndex) tags += " [CAPTURE]";
            if (a.adapterIndex == selected->encodeAdapterIndex) tags += " [ENCODE]";
        }
        if (a.isVega) tags += " [VEGA]";
        if (a.isSoftware) tags += " [SOFTWARE]";

        std::cout << "  [" << a.adapterIndex << "] " << WideToUtf8(a.description) << tags << "\n";
        std::cout << "      VendorId: 0x" << std::hex << std::uppercase << std::setw(4) << std::setfill('0')
                  << a.vendorId
                  << " | DeviceId: 0x" << std::setw(4) << a.deviceId
                  << std::dec
                  << " | LUID: " << FormatLuid(a.adapterLuid) << "\n";
        std::cout << "      VRAM: " << (a.dedicatedVideoMemory / (1024ull * 1024ull)) << " MiB"
                  << " | Shared SysMem: " << (a.sharedSystemMemory / (1024ull * 1024ull)) << " MiB\n";

        if (a.outputs.empty()) {
            std::cout << "      Outputs: (none - headless / compute / encode adapter)\n";
        } else {
            for (const auto& o : a.outputs) {
                std::cout << "      Output [" << o.outputIndex << "] " << WideToUtf8(o.deviceName)
                          << " " << o.width << "x" << o.height;
                if (o.refreshHz > 0) {
                    std::cout << " @ " << o.refreshHz << " Hz";
                }
                if (o.maxWidth > o.width || o.maxHeight > o.height) {
                    std::cout << " (Max: " << o.maxWidth << "x" << o.maxHeight << ")";
                }
                std::cout << " @ (" << o.desktopCoordinates.left << "," << o.desktopCoordinates.top << ")"
                          << (o.attachedToDesktop ? " [Desktop]" : " [Detached]")
                          << (o.isPrimary ? " [PRIMARY]" : "") << "\n";
            }
        }
    }
    std::cout << "------------------------------------------------------------------------\n";
}

bool GpuEnumerator::CreateDeviceForAdapter(
    uint32_t adapterIndex,
    bool enableMultithreadProtection,
    D3D11DeviceBundle& outBundle,
    std::string& errorOut) {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        errorOut = "CreateDXGIFactory1 failed: " + FormatHResult(hr);
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    hr = factory->EnumAdapters1(adapterIndex, &adapter);
    if (FAILED(hr)) {
        errorOut = "EnumAdapters1(" + std::to_string(adapterIndex) + ") failed: " + FormatHResult(hr);
        return false;
    }

    DXGI_ADAPTER_DESC1 desc{};
    hr = adapter->GetDesc1(&desc);
    if (FAILED(hr)) {
        errorOut = "IDXGIAdapter1::GetDesc1 failed: " + FormatHResult(hr);
        return false;
    }

    // Explicit adapter binding: MUST pass D3D_DRIVER_TYPE_UNKNOWN and non-null adapter.
    constexpr D3D_FEATURE_LEVEL kFeatureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };

    UINT creationFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL achievedLevel = D3D_FEATURE_LEVEL_11_0;

    hr = D3D11CreateDevice(
        adapter.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        creationFlags,
        kFeatureLevels,
        static_cast<UINT>(std::size(kFeatureLevels)),
        D3D11_SDK_VERSION,
        &device,
        &achievedLevel,
        &context);

    // Some adapters without video decode/encode engine (e.g., RX 6400) may reject VIDEO_SUPPORT; retry cleanly.
    if (FAILED(hr)) {
        creationFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        hr = D3D11CreateDevice(
            adapter.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            creationFlags,
            kFeatureLevels,
            static_cast<UINT>(std::size(kFeatureLevels)),
            D3D11_SDK_VERSION,
            &device,
            &achievedLevel,
            &context);
    }

    if (FAILED(hr)) {
        errorOut = "D3D11CreateDevice on adapter [" + std::to_string(adapterIndex) + "] (" +
                   WideToUtf8(desc.Description) + ") failed: " + FormatHResult(hr);
        return false;
    }

    // Verify the created device is truly bound to the requested adapter LUID.
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    hr = device.As(&dxgiDevice);
    if (FAILED(hr)) {
        errorOut = "ID3D11Device::QueryInterface(IDXGIDevice) failed: " + FormatHResult(hr);
        return false;
    }
    Microsoft::WRL::ComPtr<IDXGIAdapter> boundAdapter;
    hr = dxgiDevice->GetAdapter(&boundAdapter);
    if (FAILED(hr)) {
        errorOut = "IDXGIDevice::GetAdapter failed: " + FormatHResult(hr);
        return false;
    }
    DXGI_ADAPTER_DESC boundDesc{};
    hr = boundAdapter->GetDesc(&boundDesc);
    if (FAILED(hr)) {
        errorOut = "IDXGIAdapter::GetDesc failed: " + FormatHResult(hr);
        return false;
    }
    if (boundDesc.AdapterLuid.LowPart != desc.AdapterLuid.LowPart ||
        boundDesc.AdapterLuid.HighPart != desc.AdapterLuid.HighPart) {
        errorOut = "D3D11 device LUID mismatch! Expected " + FormatLuid(desc.AdapterLuid) +
                   " (" + WideToUtf8(desc.Description) + "), got " +
                   FormatLuid(boundDesc.AdapterLuid) + " (" + WideToUtf8(boundDesc.Description) + ").";
        return false;
    }

    if (enableMultithreadProtection) {
        Microsoft::WRL::ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(device.As(&mt)) && mt) {
            mt->SetMultithreadProtected(TRUE);
        }
    }

    outBundle.adapter = adapter;
    outBundle.device = device;
    outBundle.context = context;
    outBundle.featureLevel = achievedLevel;
    outBundle.info.adapterIndex = adapterIndex;
    outBundle.info.description = desc.Description;
    outBundle.info.vendorId = desc.VendorId;
    outBundle.info.deviceId = desc.DeviceId;
    outBundle.info.subSysId = desc.SubSysId;
    outBundle.info.revision = desc.Revision;
    outBundle.info.dedicatedVideoMemory = desc.DedicatedVideoMemory;
    outBundle.info.dedicatedSystemMemory = desc.DedicatedSystemMemory;
    outBundle.info.sharedSystemMemory = desc.SharedSystemMemory;
    outBundle.info.adapterLuid = desc.AdapterLuid;
    outBundle.info.flags = desc.Flags;
    outBundle.info.isSoftware = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
    outBundle.info.isAmd = (desc.VendorId == kAmdVendorId) && !outBundle.info.isSoftware;
    outBundle.info.isVega = outBundle.info.isAmd && ContainsCaseInsensitive(outBundle.info.description, L"Vega");
    return true;
}

bool GpuEnumerator::GetOutputForAdapter(
    IDXGIAdapter1* adapter,
    uint32_t outputIndex,
    Microsoft::WRL::ComPtr<IDXGIOutput1>& outOutput1,
    DXGI_OUTPUT_DESC& outDesc,
    std::string& errorOut) {
    if (adapter == nullptr) {
        errorOut = "GetOutputForAdapter received null adapter.";
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIOutput> output;
    HRESULT hr = adapter->EnumOutputs(outputIndex, &output);
    if (FAILED(hr)) {
        errorOut = "IDXGIAdapter1::EnumOutputs(" + std::to_string(outputIndex) + ") failed: " + FormatHResult(hr);
        return false;
    }

    hr = output->GetDesc(&outDesc);
    if (FAILED(hr)) {
        errorOut = "IDXGIOutput::GetDesc failed: " + FormatHResult(hr);
        return false;
    }

    hr = output.As(&outOutput1);
    if (FAILED(hr)) {
        errorOut = "IDXGIOutput::QueryInterface(IDXGIOutput1) failed: " + FormatHResult(hr);
        return false;
    }

    return true;
}

std::string GpuEnumerator::FeatureLevelToString(D3D_FEATURE_LEVEL fl) {
    switch (fl) {
        case D3D_FEATURE_LEVEL_12_1: return "12.1";
        case D3D_FEATURE_LEVEL_12_0: return "12.0";
        case D3D_FEATURE_LEVEL_11_1: return "11.1";
        case D3D_FEATURE_LEVEL_11_0: return "11.0";
        case D3D_FEATURE_LEVEL_10_1: return "10.1";
        case D3D_FEATURE_LEVEL_10_0: return "10.0";
        default: return "Unknown";
    }
}

} // namespace dualamd
