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
    bool listAudio = false;
    bool listMics = false;
    bool listPresets = false;
    bool interactiveMenu = false;
    bool streamMenu = false;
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
    std::optional<uint32_t> bitrateKbps; // When set, switches to Peak-Constrained VBR + VBAQ (or CBR with --cbr)
    bool useCbr = false;                 // Strict CBR mode (auto-enabled for live streaming)

    // Live RTMP / RTMPS streaming (YouTube Live HEVC Enhanced RTMP or H.264 RTMP)
    std::string streamUrl;
    std::string streamKey;
    bool alsoRecord = false;             // Simultaneous local MKV/MP4 save alongside live stream

    bool captureCursor = true;
    bool enableDither = true;
    bool allowUpscale = false;
    OutputFormat outputFormat = OutputFormat::Auto;
    bool rawOnly = false;
    bool noAudio = false;
    std::optional<uint32_t> audioDeviceIndex;
    bool enableMic = false;
    bool micStartMuted = false;
    std::optional<uint32_t> micDeviceIndex;
    float micGainDb = 0.0f;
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

inline bool IsStreaming(const CliOptions& opts) {
    return !opts.streamUrl.empty();
}

inline void PrintUsage(std::ostream& os = std::cout) {
    os << "DualAMDRec - Zero-Compositor, Zero-Hook Dual-AMD Windows 11 Game Recorder\n"
       << "Usage: DualAMDRec [options]\n\n"
       << "Discovery & Presets:\n"
       << "  --list-gpus              Enumerate DXGI adapters, displays (with max modes), and selected GPUs\n"
       << "  --list-audio             Enumerate active Windows playback devices (Desktop / Game / Discord audio)\n"
       << "  --list-mics              Enumerate active Windows microphones (WASAPI capture endpoints)\n"
       << "  --list-presets           Detect display + encoder support and list available recording presets\n"
       << "  --menu, --interactive    Launch interactive preset selector (shows only supported resolutions)\n"
       << "  --stream-menu            Launch interactive YouTube Live streaming wizard (with mic & optional local save)\n"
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
       << "  --cbr                    Use strict Constant Bitrate (CBR, auto-enabled when streaming)\n"
       << "  --no-cursor              Disable GPU hardware mouse cursor compositing\n"
       << "  --no-dither              Disable sub-LSB ordered Bayer dithering on Y luma plane\n"
       << "  --allow-upscale          Allow output resolution higher than active capture display\n\n"
       << "Output & Controls:\n"
       << "  --format <mkv|mp4>       Container format (default: mkv, or auto from -o .mp4; mp4 uses AAC-LC audio)\n"
       << "  -o, --output <path>      Output file path (default: auto timestamped .mkv/.mp4 or .h265/.h264)\n"
       << "  --raw-only               Write raw Annex-B elementary stream (.h265/.h264) without container/audio\n"
       << "  --no-audio               Disable WASAPI desktop audio loopback capture\n"
       << "  --audio-device <idx>     Pin playback device index from --list-audio (default: auto-follow Windows default)\n"
       << "  --mic                    Enable lightweight WASAPI microphone capture & live mix (F10 mute/unmute)\n"
       << "  --mic-muted              Start with microphone capture initialized in muted state (press F10 to unmute)\n"
       << "  --mic-device <idx>       Select microphone index from --list-mics (implies --mic; default: Windows default)\n"
       << "  --mic-gain <dB>          Microphone gain adjustment in dB (-24..+24, default: 0)\n"
       << "  --wait-hotkey            Wait for F9 hotkey before starting the first recording\n"
       << "  --duration <sec>         Automatically stop after N seconds (0 = until F9 or Ctrl+C)\n"
       << "  --test-pattern           Render animated 1080p BGRA pattern on capture GPU (pipeline self-test)\n\n"
       << "Live Streaming (YouTube / RTMP / RTMPS):\n"
       << "  --stream-url <url>       RTMP/RTMPS ingest URL (e.g. rtmp://a.rtmp.youtube.com/live2)\n"
       << "  --stream-key <key>       Stream key (or set YOUTUBE_STREAM_KEY env var; never printed in logs)\n"
       << "  --also-record            Also save a local MKV/MP4 copy simultaneously while streaming\n";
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
        } else if (arg == "--list-audio") {
            opts.listAudio = true;
        } else if (arg == "--list-mics") {
            opts.listMics = true;
        } else if (arg == "--list-presets") {
            opts.listPresets = true;
        } else if (arg == "--menu" || arg == "--interactive") {
            opts.interactiveMenu = true;
        } else if (arg == "--stream-menu") {
            opts.streamMenu = true;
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
        } else if (arg == "--cbr") {
            opts.useCbr = true;
        } else if (arg == "--stream-url") {
            if (i + 1 >= argc) {
                errorOut = "Missing value for --stream-url";
                return false;
            }
            opts.streamUrl = argv[++i];
        } else if (arg == "--stream-key") {
            if (i + 1 >= argc) {
                errorOut = "Missing value for --stream-key";
                return false;
            }
            opts.streamKey = argv[++i];
        } else if (arg == "--also-record") {
            opts.alsoRecord = true;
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
        } else if (arg == "--audio-device") {
            uint32_t v = 0;
            if (!parseUint(i, "--audio-device", v)) return false;
            opts.audioDeviceIndex = v;
        } else if (arg == "--mic") {
            opts.enableMic = true;
            opts.micStartMuted = false;
        } else if (arg == "--mic-muted") {
            opts.enableMic = true;
            opts.micStartMuted = true;
        } else if (arg == "--mic-device") {
            uint32_t v = 0;
            if (!parseUint(i, "--mic-device", v)) return false;
            opts.micDeviceIndex = v;
            opts.enableMic = true;
        } else if (arg == "--mic-gain") {
            if (i + 1 >= argc) {
                errorOut = "Missing value for --mic-gain";
                return false;
            }
            try {
                float db = std::stof(argv[++i]);
                if (db < -24.0f || db > 24.0f) {
                    errorOut = "--mic-gain must be between -24 and +24 dB.";
                    return false;
                }
                opts.micGainDb = db;
            } catch (...) {
                errorOut = std::string("Invalid number for --mic-gain: ") + argv[i];
                return false;
            }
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

    if (!opts.streamUrl.empty()) {
        opts.useCbr = true;
        if (!opts.outputPath.empty()) {
            opts.alsoRecord = true;
        }
        if (!opts.bitrateKbps.has_value()) {
            if (opts.width >= 3840) {
                opts.bitrateKbps = 20000u;
            } else if (opts.width >= 2560) {
                opts.bitrateKbps = 15000u;
            } else if (opts.width > 0 && opts.width <= 1280) {
                opts.bitrateKbps = 4500u;
            } else if (opts.fps <= 30) {
                opts.bitrateKbps = 4500u;
            } else {
                opts.bitrateKbps = 8000u;
            }
        }
        if (opts.streamKey.empty()) {
            char* envKey = nullptr;
            size_t envLen = 0;
            if (_dupenv_s(&envKey, &envLen, "YOUTUBE_STREAM_KEY") == 0 && envKey != nullptr) {
                opts.streamKey = envKey;
                free(envKey);
            }
        }
    }

    // Vega 8 VCN 1.0 sustains 100+ fps @ 1440p on HEVC 'quality', whereas AVC caps lower;
    // auto-select 'speed' at >=1440p50 or 'balanced' at 1080p for AVC unless overridden.
    if (opts.codec == VideoCodec::AVC && !opts.presetExplicit) {
        opts.preset = (opts.width >= 2560 && opts.fps >= 50) ? QualityPreset::Speed : QualityPreset::Balanced;
    }

    return true;
}

} // namespace dualamd
