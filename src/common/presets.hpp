#pragma once

#include "amf/amf_runtime.hpp"
#include "audio/wasapi_capture.hpp"
#include "audio/wasapi_mic_capture.hpp"
#include "common/cli_options.hpp"
#include "common/hr_util.hpp"
#include "gpu/gpu_enumerator.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace dualamd {

struct RecordingPresetDef {
    const char* id = "";
    const char* label = "";
    const char* summary = "";
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    QualityPreset qualityPreset = QualityPreset::Quality;
    int32_t qp = 20;
    std::optional<uint32_t> bitrateKbps;
    bool highlight100Hz = false;
    bool warnVcn1Throughput = false; // e.g. 4K60 exceeds VCN 1.0 real-time rate (best on VCN 2.0+)
};

struct SystemCapabilities {
    std::string captureGpuName;
    std::string encodeGpuName;
    bool encodeIsVega = false;

    std::string displayDeviceName;
    uint32_t activeWidth = 0;
    uint32_t activeHeight = 0;
    uint32_t activeRefreshHz = 0;
    uint32_t maxDisplayWidth = 0;
    uint32_t maxDisplayHeight = 0;
    uint32_t maxDisplayRefreshHz = 0;

    uint32_t maxEncodeWidth = 4096;
    uint32_t maxEncodeHeight = 2160;
    bool hevcSupported = true;
    bool avcSupported = true;

    std::vector<AudioOutputDeviceInfo> audioOutputs;
    std::vector<MicDeviceInfo> mics;
};

struct EvaluatedPreset {
    RecordingPresetDef def{};
    bool available = false;
    bool panelSupportsHigherMode = false; // Display supports WxH, but Windows desktop is currently lower
    std::string unavailableReason;
};

inline const std::vector<RecordingPresetDef>& AllRecordingPresets() {
    static const std::vector<RecordingPresetDef> kPresets = {
        {
            "4k60", "4K 60fps", "Max-Rate VBR 80 Mbps + VBAQ (speed)",
            3840, 2160, 60, QualityPreset::Speed, 20, 80000u, false, true
        },
        {
            "4k30", "4K 30fps", "Locked 4K VBR 55 Mbps + VBAQ (balanced)",
            3840, 2160, 30, QualityPreset::Balanced, 20, 55000u, false, false
        },
        {
            "1440p60", "1440p 60fps", "Locked QHD VBR 45 Mbps + VBAQ (quality)",
            2560, 1440, 60, QualityPreset::Quality, 20, 45000u, false, false
        },
        {
            "1440p60-cqp", "1440p 60fps", "Archival QHD CQP 20 (quality)",
            2560, 1440, 60, QualityPreset::Quality, 20, std::nullopt, false, false
        },
        {
            "1440p30", "1440p 30fps", "Crisp QHD CQP 20 (quality)",
            2560, 1440, 30, QualityPreset::Quality, 20, std::nullopt, false, false
        },
        {
            "1080p60", "1080p 60fps", "Daily Quality CQP 20 (quality)",
            1920, 1080, 60, QualityPreset::Quality, 20, std::nullopt, false, false
        },
        {
            "1080p60-vbr", "1080p 60fps", "Fast-Action VBR 28 Mbps + VBAQ (speed)",
            1920, 1080, 60, QualityPreset::Speed, 20, 28000u, false, false
        },
        {
            "1080p60-ultra", "1080p 60fps", "Ultra Archival CQP 18 (quality)",
            1920, 1080, 60, QualityPreset::Quality, 18, std::nullopt, false, false
        },
        {
            "1080p50-vbr", "1080p 50fps", "100Hz/2 Action VBR 28 Mbps + VBAQ (speed)",
            1920, 1080, 50, QualityPreset::Speed, 20, 28000u, true, false
        },
        {
            "1080p50", "1080p 50fps", "100Hz/2 Scenic CQP 19 (quality)",
            1920, 1080, 50, QualityPreset::Quality, 19, std::nullopt, true, false
        },
        {
            "1080p30", "1080p 30fps", "Low-Overhead CQP 20 (quality, small files)",
            1920, 1080, 30, QualityPreset::Quality, 20, std::nullopt, false, false
        },
        {
            "720p60", "720p 60fps", "Lowest Load CQP 20 (Lanczos2 downscale)",
            1280, 720, 60, QualityPreset::Quality, 20, std::nullopt, false, false
        },
    };
    return kPresets;
}

inline SystemCapabilities BuildSystemCapabilities(
    const SelectedGpus& selected,
    const AmfRuntime& amfRuntime) {
    SystemCapabilities caps{};
    caps.captureGpuName = WideToUtf8(selected.captureInfo.description);
    caps.encodeGpuName = WideToUtf8(selected.encodeInfo.description);
    caps.encodeIsVega = selected.encodeInfo.isVega;

    // Locate the active capture output metadata
    for (const auto& o : selected.captureInfo.outputs) {
        if (o.outputIndex == selected.captureOutputIndex) {
            caps.displayDeviceName = WideToUtf8(o.deviceName);
            caps.activeWidth = o.width;
            caps.activeHeight = o.height;
            caps.activeRefreshHz = o.refreshHz;
            caps.maxDisplayWidth = std::max(o.width, o.maxWidth);
            caps.maxDisplayHeight = std::max(o.height, o.maxHeight);
            caps.maxDisplayRefreshHz = std::max(o.refreshHz, o.maxRefreshHz);
            break;
        }
    }

    // Query AMF hardware encoder max resolution (HEVC primary, AVC secondary)
    const AmfCodecProbeResult hevcProbe = amfRuntime.ProbeEncoder(true, 1920, 1080);
    const AmfCodecProbeResult avcProbe = amfRuntime.ProbeEncoder(false, 1920, 1080);
    caps.hevcSupported = hevcProbe.initSucceeded;
    caps.avcSupported = avcProbe.initSucceeded;

    if (hevcProbe.capsQueried && hevcProbe.maxWidth > 0 && hevcProbe.maxHeight > 0) {
        caps.maxEncodeWidth = static_cast<uint32_t>(hevcProbe.maxWidth);
        caps.maxEncodeHeight = static_cast<uint32_t>(hevcProbe.maxHeight);
    } else if (avcProbe.capsQueried && avcProbe.maxWidth > 0 && avcProbe.maxHeight > 0) {
        caps.maxEncodeWidth = static_cast<uint32_t>(avcProbe.maxWidth);
        caps.maxEncodeHeight = static_cast<uint32_t>(avcProbe.maxHeight);
    }

    std::string audioEnumErr;
    WasapiLoopbackCapture::EnumerateDevices(caps.audioOutputs, audioEnumErr);
    std::string micEnumErr;
    WasapiMicCapture::EnumerateDevices(caps.mics, micEnumErr);

    return caps;
}

inline std::vector<EvaluatedPreset> EvaluatePresetsForSystem(const SystemCapabilities& caps) {
    std::vector<EvaluatedPreset> out;
    const auto& all = AllRecordingPresets();
    out.reserve(all.size());

    for (const auto& def : all) {
        EvaluatedPreset ep{};
        ep.def = def;

        const bool activeFits = (caps.activeWidth >= def.width && caps.activeHeight >= def.height);
        const bool panelFits = (caps.maxDisplayWidth >= def.width && caps.maxDisplayHeight >= def.height);
        const bool encFits = (caps.maxEncodeWidth >= def.width && caps.maxEncodeHeight >= def.height);

        if (!encFits) {
            ep.available = false;
            ep.unavailableReason = "exceeds encode GPU max " +
                                   std::to_string(caps.maxEncodeWidth) + "x" +
                                   std::to_string(caps.maxEncodeHeight);
        } else if (!activeFits) {
            ep.available = false;
            ep.panelSupportsHigherMode = panelFits;
            if (panelFits) {
                ep.unavailableReason = "display currently set to " +
                                       std::to_string(caps.activeWidth) + "x" +
                                       std::to_string(caps.activeHeight) +
                                       " (panel supports up to " +
                                       std::to_string(caps.maxDisplayWidth) + "x" +
                                       std::to_string(caps.maxDisplayHeight) + ")";
            } else {
                ep.unavailableReason = "display max is " +
                                       std::to_string(caps.maxDisplayWidth) + "x" +
                                       std::to_string(caps.maxDisplayHeight);
            }
        } else {
            ep.available = true;
        }
        out.push_back(std::move(ep));
    }
    return out;
}

inline bool FindPresetById(const std::string& rawId, RecordingPresetDef& outDef) {
    std::string needle = rawId;
    std::transform(needle.begin(), needle.end(), needle.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    for (const auto& def : AllRecordingPresets()) {
        if (needle == def.id) {
            outDef = def;
            return true;
        }
    }
    return false;
}

inline void ApplyPresetToOptions(const RecordingPresetDef& def, CliOptions& opts) {
    opts.width = def.width;
    opts.height = def.height;
    opts.fps = def.fps;
    opts.preset = def.qualityPreset;
    opts.presetExplicit = true;
    opts.qp = def.qp;
    opts.bitrateKbps = def.bitrateKbps;
    // Keep AVC safe on VCN 1.0 if user toggled codec to AVC on a high-res 50/60fps preset.
    if (opts.codec == VideoCodec::AVC && opts.fps >= 50) {
        if (opts.width >= 2560) {
            opts.preset = QualityPreset::Speed;
        } else if (opts.preset == QualityPreset::Quality && opts.width >= 1920) {
            opts.preset = QualityPreset::Balanced;
        }
    }
}

inline void PrintSystemCapabilitiesAndPresets(
    const SystemCapabilities& caps,
    const std::vector<EvaluatedPreset>& evaluated,
    std::ostream& os = std::cout) {
    os << "========================================================================\n"
       << " DualAMDRec v2.4.1 - Hardware-Detected Recording Presets\n"
       << "========================================================================\n"
       << " Capture GPU : " << caps.captureGpuName << "\n"
       << " Display     : " << (caps.displayDeviceName.empty() ? "(primary)" : caps.displayDeviceName)
       << "  " << caps.activeWidth << "x" << caps.activeHeight;
    if (caps.activeRefreshHz > 0) {
        os << " @ " << caps.activeRefreshHz << " Hz";
    }
    os << "  (Panel Max: " << caps.maxDisplayWidth << "x" << caps.maxDisplayHeight;
    if (caps.maxDisplayRefreshHz > 0) {
        os << " @ " << caps.maxDisplayRefreshHz << " Hz";
    }
    os << ")\n"
       << " Encode GPU  : " << caps.encodeGpuName
       << " (AMF up to " << caps.maxEncodeWidth << "x" << caps.maxEncodeHeight << ")\n"
       << "------------------------------------------------------------------------\n"
       << " Available Presets for Your Display (" << caps.activeWidth << "x" << caps.activeHeight << "):\n";

    std::vector<std::string> hiddenDisplayIds;
    std::vector<std::string> lowerDesktopIds;
    int idx = 1;
    for (const auto& ep : evaluated) {
        if (ep.available) {
            const bool isNative1to1 = (ep.def.width == caps.activeWidth && ep.def.height == caps.activeHeight);
            os << "  [" << std::right << std::setw(2) << idx++ << "] "
               << std::left << std::setw(14) << ep.def.id
               << " | " << std::setw(12) << ep.def.label
               << " | " << ep.def.summary;
            if (isNative1to1) {
                os << " [1:1]";
            }
            if (ep.def.highlight100Hz && caps.activeRefreshHz == 100) {
                os << " *100Hz Sync*";
            }
            if (ep.def.warnVcn1Throughput && caps.encodeIsVega) {
                os << " (VCN 1.0 max ~51fps; 60fps on VCN 2.0+)";
            }
            os << "\n";
        } else {
            if (ep.panelSupportsHigherMode) {
                lowerDesktopIds.push_back(ep.def.id);
            } else {
                hiddenDisplayIds.push_back(ep.def.id);
            }
        }
    }

    if (!lowerDesktopIds.empty()) {
        os << "------------------------------------------------------------------------\n"
           << " Locked (display supports " << caps.maxDisplayWidth << "x" << caps.maxDisplayHeight
           << ", Windows currently at " << caps.activeWidth << "x" << caps.activeHeight << "):\n   ";
        for (size_t i = 0; i < lowerDesktopIds.size(); ++i) {
            if (i > 0) os << ", ";
            os << lowerDesktopIds[i];
        }
        os << "\n   -> Switch Windows Display resolution higher to unlock these presets.\n";
    }
    if (!hiddenDisplayIds.empty()) {
        os << "------------------------------------------------------------------------\n"
           << " Hidden (not supported by this display, max "
           << caps.maxDisplayWidth << "x" << caps.maxDisplayHeight << "): ";
        for (size_t i = 0; i < hiddenDisplayIds.size(); ++i) {
            if (i > 0) os << ", ";
            os << hiddenDisplayIds[i];
        }
        os << "\n";
    }
    os << "========================================================================\n";
}

// Runs the interactive console preset picker; returns true if the user selected a preset to record.
inline bool RunInteractivePresetMenu(
    const SystemCapabilities& caps,
    CliOptions& opts) {
    const auto evaluated = EvaluatePresetsForSystem(caps);
    std::vector<RecordingPresetDef> available;
    for (const auto& ep : evaluated) {
        if (ep.available) {
            available.push_back(ep.def);
        }
    }
    if (available.empty()) {
        LogError("No compatible recording presets were found for this display/encoder configuration.");
        return false;
    }

    // Default container to MKV unless caller already passed --format mp4 or -o *.mp4.
    if (opts.outputFormat == OutputFormat::Auto) {
        opts.outputFormat = ResolveOutputFormat(opts);
    }

    auto selectedMicLabel = [&]() -> std::string {
        if (caps.mics.empty()) {
            return "(no active microphone detected)";
        }
        if (opts.micDeviceIndex.has_value() && *opts.micDeviceIndex < caps.mics.size()) {
            return "[" + std::to_string(*opts.micDeviceIndex) + "] " + caps.mics[*opts.micDeviceIndex].name;
        }
        for (const auto& m : caps.mics) {
            if (m.isDefault) {
                return "[" + std::to_string(m.index) + "] " + m.name + " (Default)";
            }
        }
        return "[0] " + caps.mics[0].name;
    };

    for (;;) {
        std::cout << "\n";
        PrintSystemCapabilitiesAndPresets(caps, evaluated, std::cout);

        std::error_code ec;
        const std::string curDir = std::filesystem::current_path(ec).string();
        std::cout << " Output Folder : " << (opts.outputPath.empty() ? curDir : opts.outputPath) << "\n"
                  << " Format        : "
                  << (opts.outputFormat == OutputFormat::Mp4
                          ? "MP4 (hvc1/avc1 + 192 kbps AAC-LC, instant share/edit)"
                          : "MKV (Crash-Safe Matroska + lossless 48 kHz PCM)")
                  << "   [M to toggle]\n"
                  << " Codec         : "
                  << (opts.codec == VideoCodec::HEVC ? "HEVC (H.265)" : "AVC (H.264)")
                  << "   [C to toggle]\n"
                  << " Microphone    : ";
        if (opts.enableMic && !caps.mics.empty()) {
            std::cout << (opts.micStartMuted ? "MUTED " : "ON ") << selectedMicLabel()
                      << " (F10 live mute/unmute)   [V to toggle"
                      << (caps.mics.size() > 1 ? ", D to switch" : "") << "]\n";
        } else if (caps.mics.empty()) {
            std::cout << "UNAVAILABLE (no active Windows mic found)\n";
        } else {
            std::cout << "OFF (desktop + Discord only; press F10 live anytime)   [V to toggle"
                      << (caps.mics.size() > 1 ? ", D to pick" : "") << "]\n";
        }
        std::cout << "------------------------------------------------------------------------\n"
                  << " Select preset [1-" << available.size()
                  << "], [M] MKV/MP4, [C] HEVC/AVC, [V] Mic"
                  << (caps.mics.size() > 1 ? ", [D] Mic Device" : "")
                  << ", or [Q] Quit: " << std::flush;

        std::string input;
        if (!std::getline(std::cin, input)) {
            return false;
        }

        // Trim whitespace
        const size_t first = input.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            continue;
        }
        const size_t last = input.find_last_not_of(" \t\r\n");
        input = input.substr(first, last - first + 1);

        if (input == "q" || input == "Q") {
            return false;
        }
        if (input == "m" || input == "M") {
            opts.outputFormat = (opts.outputFormat == OutputFormat::Mp4)
                ? OutputFormat::Mkv
                : OutputFormat::Mp4;
            if (!opts.outputPath.empty()) {
                std::filesystem::path p(opts.outputPath);
                std::string ext = p.extension().string();
                std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
                    return static_cast<char>(std::tolower(c));
                });
                if (ext == ".mkv" || ext == ".mp4") {
                    p.replace_extension(opts.outputFormat == OutputFormat::Mp4 ? ".mp4" : ".mkv");
                    opts.outputPath = p.string();
                }
            }
            continue;
        }
        if (input == "c" || input == "C") {
            if (opts.codec == VideoCodec::HEVC && caps.avcSupported) {
                opts.codec = VideoCodec::AVC;
            } else if (caps.hevcSupported) {
                opts.codec = VideoCodec::HEVC;
            }
            continue;
        }
        if (input == "v" || input == "V") {
            if (caps.mics.empty()) {
                std::cout << "[WARN] No active Windows microphones detected.\n";
            } else {
                opts.enableMic = !opts.enableMic;
                opts.micStartMuted = false;
            }
            continue;
        }
        if ((input == "d" || input == "D") && caps.mics.size() > 1) {
            uint32_t currentIdx = 0;
            if (opts.micDeviceIndex.has_value() && *opts.micDeviceIndex < caps.mics.size()) {
                currentIdx = *opts.micDeviceIndex;
            } else {
                for (const auto& m : caps.mics) {
                    if (m.isDefault) {
                        currentIdx = m.index;
                        break;
                    }
                }
            }
            opts.micDeviceIndex = static_cast<uint32_t>((currentIdx + 1) % caps.mics.size());
            opts.enableMic = true;
            opts.micStartMuted = false;
            continue;
        }

        // Allow either numeric index [1..N] OR typing a preset ID directly (e.g. "1080p30", "1440p60").
        try {
            size_t pos = 0;
            unsigned long choice = std::stoul(input, &pos);
            if (pos == input.size() && choice >= 1 && choice <= available.size()) {
                ApplyPresetToOptions(available[choice - 1], opts);
                std::cout << "\n[INFO] Selected preset: " << available[choice - 1].id
                          << " (" << available[choice - 1].label << " - "
                          << available[choice - 1].summary << ") ["
                          << FormatName(ResolveOutputFormat(opts)) << ", "
                          << CodecName(opts.codec)
                          << (opts.enableMic ? ", mic=ON" : ", mic=OFF") << "]\n\n";
                return true;
            }
        } catch (...) {
            // Fall through to ID match
        }

        std::string lowerInput = input;
        std::transform(lowerInput.begin(), lowerInput.end(), lowerInput.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        for (const auto& def : available) {
            if (lowerInput == def.id) {
                ApplyPresetToOptions(def, opts);
                std::cout << "\n[INFO] Selected preset: " << def.id
                          << " (" << def.label << " - " << def.summary << ") ["
                          << FormatName(ResolveOutputFormat(opts)) << ", "
                          << CodecName(opts.codec)
                          << (opts.enableMic ? ", mic=ON" : ", mic=OFF") << "]\n\n";
                return true;
            }
        }

        std::cout << "[WARN] Invalid selection '" << input
                  << "'. Enter a number 1-" << available.size()
                  << ", M, C, V" << (caps.mics.size() > 1 ? ", D" : "") << ", or Q.\n";
    }
}

} // namespace dualamd
