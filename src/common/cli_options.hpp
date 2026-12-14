#pragma once

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>

namespace dualamd {

enum class VideoCodec {
    HEVC,
    AVC,
};

enum class QualityPreset {
    Speed,
    Balanced,
    Quality,
};

enum class ScaleFilter {
    Lanczos,
    Bilinear,
};

enum class OutputFormat {
    Auto,
    Mkv,
    Mp4,
};

struct CliOptions {
    bool showHelp = false;
    bool listGpus = false;
    bool listPresets = false;
    bool interactiveMenu = false;
    bool probe = false;

    std::optional<uint32_t> captureGpuIndex;
    std::optional<uint32_t> encodeGpuIndex;

    VideoCodec codec = VideoCodec::HEVC;
    QualityPreset preset = QualityPreset::Quality; // HEVC: quality (71+ fps on Vega 8); AVC auto-defaults to balanced
    bool presetExplicit = false;
    ScaleFilter scaleFilter = ScaleFilter::Lanczos;

    uint32_t width = 0;   // 0 = native capture output width
    uint32_t height = 0;  // 0 = native capture output height
    uint32_t fps = 60;

    int32_t qp = 20;                     // Default CQP (I=qp-2, P=qp)
    std::optional<uint32_t> bitrateKbps; // When set, switches to Peak-Constrained VBR + VBAQ

    bool captureCursor = true;
    bool enableDither = true;
    bool allowUpscale = false;
    OutputFormat outputFormat = OutputFormat::Auto;
    bool rawOnly = false;
    bool noAudio = false;
    bool waitHotkey = false;
    bool testPattern = false;
    uint32_t durationSeconds = 0; // 0 = record until F9 or Ctrl+C

    std::string presetId;
    std::string outputPath;
};

inline const char* CodecName(VideoCodec codec) {
    return codec == VideoCodec::HEVC ? "hevc" : "avc";
}

inline const char* PresetName(QualityPreset preset) {
    switch (preset) {
        case QualityPreset::Speed: return "speed";
        case QualityPreset::Balanced: return "balanced";
        case QualityPreset::Quality: return "quality";
    }
    return "quality";
}

inline const char* FilterName(ScaleFilter filter) {
    return filter == ScaleFilter::Lanczos ? "lanczos" : "bilinear";
}

inline OutputFormat ResolveOutputFormat(const CliOptions& opts) {
    if (opts.outputFormat == OutputFormat::Mp4) {
        return OutputFormat::Mp4;
    }
    if (opts.outputFormat == OutputFormat::Mkv) {
        return OutputFormat::Mkv;
    }
    if (opts.outputPath.size() >= 4) {
        std::string tail = opts.outputPath.substr(opts.outputPath.size() - 4);
        std::transform(tail.begin(), tail.end(), tail.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (tail == ".mp4") {
            return OutputFormat::Mp4;
        }
    }
    return OutputFormat::Mkv;
}

inline const char* FormatName(OutputFormat fmt) {
    return fmt == OutputFormat::Mp4 ? "mp4" : "mkv";
}

inline void PrintUsage(std::ostream& os = std::cout) {
    os << "DualAMDRec - Zero-Compositor, Zero-Hook Dual-AMD Windows 11 Game Recorder\n"
       << "Usage: DualAMDRec [options]\n\n"
       << "Discovery & Presets:\n"
       << "  --list-gpus              Enumerate DXGI adapters, displays (with max modes), and selected GPUs\n"
       << "  --list-presets           Detect display + encoder support and list available recording presets\n"
       << "  --menu, --interactive    Launch interactive preset selector (shows only supported resolutions)\n"
       << "  --preset-id <id>         Use a named preset (720p60, 1080p30, 1080p50, 1080p50-vbr, 1080p60,\n"
       << "                           1080p60-vbr, 1080p60-ultra, 1440p30, 1440p60, 1440p60-cqp, 4k30, 4k60)\n"
       << "  --probe                  Run encode GPU AMF capability & init self-test\n"
       << "  -h, --help               Show this help message\n\n"
       << "GPU Selection:\n"
       << "  --capture-gpu <idx>      Explicit DXGI adapter index for capture (default: primary output GPU)\n"
       << "  --encode-gpu <idx>       Explicit DXGI adapter index for AMF encode (default: secondary AMD iGPU/GPU)\n\n"
       << "Video Options:\n"
       << "  --codec <hevc|avc>       Hardware encoder codec (default: hevc)\n"
       << "  --preset <speed|balanced|quality>  AMF quality preset (default: quality)\n"
       << "  --filter <lanczos|bilinear>        Downscale filter on capture GPU (default: lanczos)\n"
       << "  --fps <n>                Target capture framerate 1..240 (default: 60)\n"
       << "  --width <px>             Output width (even, 0 = native capture width)\n"
       << "  --height <px>            Output height (even, 0 = native capture height)\n"
       << "  --qp <0..51>             Constant QP value for CQP mode (default: 20; I-frames use qp-2)\n"
       << "  --bitrate <kbps>         Enable Peak-Constrained VBR + VBAQ at target bitrate in kbps\n"
       << "  --no-cursor              Disable GPU hardware mouse cursor compositing\n"
       << "  --no-dither              Disable sub-LSB ordered Bayer dithering on Y luma plane\n"
       << "  --allow-upscale          Allow output resolution higher than active capture display\n\n"
       << "Output & Controls:\n"
       << "  --format <mkv|mp4>       Container format (default: mkv, or auto from -o .mp4; mp4 uses AAC-LC audio)\n"
       << "  -o, --output <path>      Output file path (default: auto timestamped .mkv/.mp4 or .h265/.h264)\n"
       << "  --raw-only               Write raw Annex-B elementary stream (.h265/.h264) without container/audio\n"
       << "  --no-audio               Disable WASAPI desktop audio loopback capture\n"
       << "  --wait-hotkey            Wait for F9 hotkey before starting the first recording\n"
       << "  --duration <sec>         Automatically stop after N seconds (0 = until F9 or Ctrl+C)\n"
       << "  --test-pattern           Render animated 1080p BGRA pattern on capture GPU (pipeline self-test)\n";
}

inline bool ParseCliOptions(int argc, char** argv, CliOptions& opts, std::string& errorOut) {
    auto parseUint = [&](int& i, const char* flag, uint32_t& outVal) -> bool {
        if (i + 1 >= argc) {
            errorOut = std::string("Missing value for ") + flag;
            return false;
        }
        try {
            unsigned long v = std::stoul(argv[++i]);
            outVal = static_cast<uint32_t>(v);
            return true;
        } catch (...) {
            errorOut = std::string("Invalid unsigned integer for ") + flag + ": " + argv[i];
            return false;
        }
    };

    auto toLower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        return s;
    };

    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            opts.showHelp = true;
        } else if (arg == "--list-gpus") {
            opts.listGpus = true;
        } else if (arg == "--list-presets") {
            opts.listPresets = true;
        } else if (arg == "--menu" || arg == "--interactive") {
            opts.interactiveMenu = true;
        } else if (arg == "--preset-id") {
            if (i + 1 >= argc) {
                errorOut = "Missing value for --preset-id";
                return false;
            }
            opts.presetId = argv[++i];
        } else if (arg == "--probe") {
            opts.probe = true;
        } else if (arg == "--capture-gpu") {
            uint32_t v = 0;
            if (!parseUint(i, "--capture-gpu", v)) return false;
            opts.captureGpuIndex = v;
        } else if (arg == "--encode-gpu") {
            uint32_t v = 0;
            if (!parseUint(i, "--encode-gpu", v)) return false;
            opts.encodeGpuIndex = v;
        } else if (arg == "--codec") {
            if (i + 1 >= argc) {
                errorOut = "Missing value for --codec";
                return false;
            }
            std::string val = toLower(argv[++i]);
            if (val == "hevc" || val == "h265" || val == "265") {
                opts.codec = VideoCodec::HEVC;
            } else if (val == "avc" || val == "h264" || val == "264") {
                opts.codec = VideoCodec::AVC;
            } else if (val == "av1") {
                errorOut = "AV1 hardware encoding is not supported in DualAMDRec. Use --codec hevc or --codec avc.";
                return false;
            } else {
                errorOut = "Unsupported codec '" + val + "'. Supported: hevc, avc.";
                return false;
            }
        } else if (arg == "--preset") {
            if (i + 1 >= argc) {
                errorOut = "Missing value for --preset";
                return false;
            }
            std::string val = toLower(argv[++i]);
            if (val == "speed") {
                opts.preset = QualityPreset::Speed;
                opts.presetExplicit = true;
            } else if (val == "balanced") {
                opts.preset = QualityPreset::Balanced;
                opts.presetExplicit = true;
            } else if (val == "quality") {
                opts.preset = QualityPreset::Quality;
                opts.presetExplicit = true;
            } else {
                errorOut = "Unsupported preset '" + val + "'. Supported: speed, balanced, quality.";
                return false;
            }
        } else if (arg == "--filter") {
            if (i + 1 >= argc) {
                errorOut = "Missing value for --filter";
                return false;
            }
            std::string val = toLower(argv[++i]);
            if (val == "lanczos") {
                opts.scaleFilter = ScaleFilter::Lanczos;
            } else if (val == "bilinear") {
                opts.scaleFilter = ScaleFilter::Bilinear;
            } else {
                errorOut = "Unsupported filter '" + val + "'. Supported: lanczos, bilinear.";
                return false;
            }
        } else if (arg == "--fps") {
            if (!parseUint(i, "--fps", opts.fps)) return false;
            if (opts.fps == 0 || opts.fps > 240) {
                errorOut = "--fps must be between 1 and 240.";
                return false;
            }
        } else if (arg == "--width") {
            if (!parseUint(i, "--width", opts.width)) return false;
            if (opts.width != 0 && (opts.width < 128 || (opts.width % 2) != 0)) {
                errorOut = "--width must be 0 (native) or an even integer >= 128.";
                return false;
            }
        } else if (arg == "--height") {
            if (!parseUint(i, "--height", opts.height)) return false;
            if (opts.height != 0 && (opts.height < 128 || (opts.height % 2) != 0)) {
                errorOut = "--height must be 0 (native) or an even integer >= 128.";
                return false;
            }
        } else if (arg == "--qp") {
            uint32_t v = 0;
            if (!parseUint(i, "--qp", v)) return false;
            if (v > 51) {
                errorOut = "--qp must be between 0 and 51.";
                return false;
            }
            opts.qp = static_cast<int32_t>(v);
        } else if (arg == "--bitrate") {
            uint32_t v = 0;
            if (!parseUint(i, "--bitrate", v)) return false;
            if (v < 250 || v > 200000) {
                errorOut = "--bitrate must be between 250 and 200000 kbps.";
                return false;
            }
            opts.bitrateKbps = v;
        } else if (arg == "--format") {
            if (i + 1 >= argc) {
                errorOut = "Missing value for --format";
                return false;
            }
            std::string val = toLower(argv[++i]);
            if (val == "mkv" || val == "matroska") {
                opts.outputFormat = OutputFormat::Mkv;
            } else if (val == "mp4") {
                opts.outputFormat = OutputFormat::Mp4;
            } else {
                errorOut = "Unsupported format '" + val + "'. Supported: mkv, mp4.";
                return false;
            }
        } else if (arg == "-o" || arg == "--output") {
            if (i + 1 >= argc) {
                errorOut = "Missing value for --output";
                return false;
            }
            opts.outputPath = argv[++i];
        } else if (arg == "--no-cursor") {
            opts.captureCursor = false;
        } else if (arg == "--no-dither") {
            opts.enableDither = false;
        } else if (arg == "--allow-upscale") {
            opts.allowUpscale = true;
        } else if (arg == "--raw-only") {
            opts.rawOnly = true;
        } else if (arg == "--no-audio") {
            opts.noAudio = true;
        } else if (arg == "--wait-hotkey") {
            opts.waitHotkey = true;
        } else if (arg == "--test-pattern") {
            opts.testPattern = true;
        } else if (arg == "--duration") {
            if (!parseUint(i, "--duration", opts.durationSeconds)) return false;
        } else {
            errorOut = "Unknown argument: " + std::string(arg);
            return false;
        }
    }

    if ((opts.width == 0) != (opts.height == 0)) {
        errorOut = "Specify both --width and --height together, or omit both for native resolution.";
        return false;
    }

    // Vega 8 VCN 1.0 sustains 100+ fps @ 1440p on HEVC 'quality', whereas AVC caps lower;
    // auto-select 'speed' at >=1440p50 or 'balanced' at 1080p for AVC unless overridden.
    if (opts.codec == VideoCodec::AVC && !opts.presetExplicit) {
        opts.preset = (opts.width >= 2560 && opts.fps >= 50) ? QualityPreset::Speed : QualityPreset::Balanced;
    }

    return true;
}

} // namespace dualamd
