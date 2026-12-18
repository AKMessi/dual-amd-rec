#pragma once

#include "common/cli_options.hpp"
#include "common/presets.hpp"
#include "net/rtmp_publisher.hpp"

#include <Windows.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace dualamd {

struct StreamPresetDef {
    const char* id = "";
    const char* label = "";
    const char* summary = "";
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    VideoCodec codec = VideoCodec::HEVC;
    QualityPreset qualityPreset = QualityPreset::Quality;
    uint32_t bitrateKbps = 8000;
};

inline const std::vector<StreamPresetDef>& AllYouTubeStreamPresets() {
    static const std::vector<StreamPresetDef> kPresets = {
        {
            "yt-1080p60-hevc", "1080p60 HEVC", "8,000 kbps CBR  (Recommended for YouTube — sharpest per Mbps)",
            1920, 1080, 60, VideoCodec::HEVC, QualityPreset::Quality, 8000u
        },
        {
            "yt-1080p60-hevc-med", "1080p60 HEVC", "6,000 kbps CBR  (Medium upload ~8-10 Mbps)",
            1920, 1080, 60, VideoCodec::HEVC, QualityPreset::Quality, 6000u
        },
        {
            "yt-1080p60-avc", "1080p60 H.264", "9,000 kbps CBR  (Universal RTMP — YouTube / Twitch)",
            1920, 1080, 60, VideoCodec::AVC, QualityPreset::Balanced, 9000u
        },
        {
            "yt-720p60-hevc", "720p60  HEVC", "4,500 kbps CBR  (Low upload ~6 Mbps / lowest system load)",
            1280, 720, 60, VideoCodec::HEVC, QualityPreset::Quality, 4500u
        },
        {
            "yt-720p60-avc", "720p60  H.264", "4,500 kbps CBR  (Low upload universal RTMP)",
            1280, 720, 60, VideoCodec::AVC, QualityPreset::Balanced, 4500u
        },
        {
            "yt-1080p30-hevc", "1080p30 HEVC", "4,500 kbps CBR  (Low upload, crisp 1080p detail)",
            1920, 1080, 30, VideoCodec::HEVC, QualityPreset::Quality, 4500u
        },
        {
            "yt-1440p60-hevc", "1440p60 HEVC", "15,000 kbps CBR (QHD YouTube Live + VCN 959MHz Boost)",
            2560, 1440, 60, VideoCodec::HEVC, QualityPreset::Quality, 15000u
        },
        {
            "yt-4k30-hevc", "4K30    HEVC", "20,000 kbps CBR (4K30 YouTube Live + VCN 959MHz Boost)",
            3840, 2160, 30, VideoCodec::HEVC, QualityPreset::Balanced, 20000u
        },
    };
    return kPresets;
}

inline std::string TrimWhitespace(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

inline std::string MaskStreamKey(const std::string& key) {
    if (key.empty()) return "(not set)";
    if (key.size() <= 4) return "****";
    return "****-" + key.substr(key.size() - 4);
}

inline std::filesystem::path ResolveStreamKeyFilePath() {
    char* envPath = nullptr;
    size_t envLen = 0;
    if (_dupenv_s(&envPath, &envLen, "DUALAMDREC_KEY_FILE") == 0 && envPath != nullptr) {
        std::string p(envPath);
        free(envPath);
        p = TrimWhitespace(p);
        if (!p.empty()) {
            return std::filesystem::path(Utf8ToWide(p));
        }
    }
    return std::filesystem::path(L".youtube_key");
}

inline std::string LoadSavedStreamKey(const std::filesystem::path& keyPath) {
    std::ifstream ifs(keyPath);
    if (!ifs.is_open()) return {};
    std::string line;
    std::getline(ifs, line);
    return TrimWhitespace(line);
}

inline bool SaveStreamKeyToFile(const std::filesystem::path& keyPath, const std::string& key) {
    std::ofstream ofs(keyPath, std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs << key << "\n";
    return ofs.good();
}

// Reads a stream key from stdin with console echo disabled so screen-sharing never leaks it.
inline std::string PromptHiddenStreamKey(const std::string& prompt) {
    std::cout << prompt << std::flush;
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    DWORD origMode = 0;
    const bool hasConsoleMode = (hIn != INVALID_HANDLE_VALUE && GetConsoleMode(hIn, &origMode) != FALSE);
    if (hasConsoleMode) {
        SetConsoleMode(hIn, origMode & ~ENABLE_ECHO_INPUT);
    }

    std::string line;
    std::getline(std::cin, line);

    if (hasConsoleMode) {
        SetConsoleMode(hIn, origMode);
        std::cout << "\n";
    }
    return TrimWhitespace(line);
}

inline bool RunInteractiveStreamMenu(
    const SystemCapabilities& caps,
    CliOptions& opts) {
    constexpr const char* kYtRtmpUrl = "rtmp://a.rtmp.youtube.com/live2";
    constexpr const char* kYtRtmpsUrl = "rtmps://a.rtmps.youtube.com/live2";

    std::vector<StreamPresetDef> available;
    for (const auto& def : AllYouTubeStreamPresets()) {
        const bool displayOk = (caps.activeWidth >= def.width && caps.activeHeight >= def.height);
        const bool encOk = (caps.maxEncodeWidth >= def.width && caps.maxEncodeHeight >= def.height);
        const bool codecOk = (def.codec == VideoCodec::HEVC) ? caps.hevcSupported : caps.avcSupported;
        if (displayOk && encOk && codecOk) {
            available.push_back(def);
        }
    }
    if (available.empty()) {
        LogError("No compatible YouTube stream presets found for this display/encoder configuration.");
        return false;
    }

    if (opts.streamUrl.empty()) {
        opts.streamUrl = kYtRtmpUrl;
    }

    const std::filesystem::path keyFilePath = ResolveStreamKeyFilePath();
    if (opts.streamKey.empty()) {
        char* envKey = nullptr;
        size_t envLen = 0;
        if (_dupenv_s(&envKey, &envLen, "YOUTUBE_STREAM_KEY") == 0 && envKey != nullptr) {
            opts.streamKey = TrimWhitespace(envKey);
            free(envKey);
        }
    }
    if (opts.streamKey.empty()) {
        opts.streamKey = LoadSavedStreamKey(keyFilePath);
    }

    // Default mic ON in the streaming wizard when an active Windows microphone is present.
    if (!caps.mics.empty() && !opts.noAudio) {
        opts.enableMic = true;
    }

    // 0 = stream only, 1 = stream + local MKV, 2 = stream + local MP4
    int localSaveMode = 0;
    if (opts.alsoRecord || !opts.outputPath.empty()) {
        localSaveMode = (ResolveOutputFormat(opts) == OutputFormat::Mp4) ? 2 : 1;
    }

    const std::vector<float> gainSteps = { 0.0f, 3.0f, 6.0f, 9.0f, -3.0f };

    auto selectedAudioLabel = [&]() -> std::string {
        if (caps.audioOutputs.empty()) return "(no active playback device detected)";
        if (opts.audioDeviceIndex.has_value() && *opts.audioDeviceIndex < caps.audioOutputs.size()) {
            return "[" + std::to_string(*opts.audioDeviceIndex) + "] " + caps.audioOutputs[*opts.audioDeviceIndex].name + " (Pinned)";
        }
        for (const auto& a : caps.audioOutputs) {
            if (a.isDefault) {
                return "Auto -> " + a.name + " (follows Windows Default)";
            }
        }
        return "Auto -> " + caps.audioOutputs[0].name;
    };

    auto selectedMicLabel = [&]() -> std::string {
        if (caps.mics.empty()) return "(no active microphone detected)";
        if (opts.micDeviceIndex.has_value() && *opts.micDeviceIndex < caps.mics.size()) {
            return "[" + std::to_string(*opts.micDeviceIndex) + "] " + caps.mics[*opts.micDeviceIndex].name + " (Pinned)";
        }
        for (const auto& m : caps.mics) {
            if (m.isDefault) {
                return "Auto -> " + m.name + " (follows Windows Default)";
            }
        }
        return "Auto -> " + caps.mics[0].name;
    };

    auto promptAndSaveKey = [&]() -> bool {
        std::cout << "\n  Find your Stream Key in YouTube Studio -> Go Live -> Stream Settings.\n";
        std::string entered = PromptHiddenStreamKey("  Paste/type YouTube Stream Key (input hidden): ");
        if (entered.empty()) {
            std::cout << "[WARN] Stream key unchanged.\n";
            return false;
        }
        opts.streamKey = entered;
        std::cout << "  Key set (" << MaskStreamKey(opts.streamKey)
                  << "). Save locally to " << keyFilePath.filename().string()
                  << " for next time? [Y/n]: " << std::flush;
        std::string ans;
        if (std::getline(std::cin, ans)) {
            ans = TrimWhitespace(ans);
            if (ans.empty() || ans[0] == 'y' || ans[0] == 'Y') {
                if (SaveStreamKeyToFile(keyFilePath, opts.streamKey)) {
                    std::cout << "  [INFO] Saved stream key locally (gitignored).\n";
                } else {
                    std::cout << "  [WARN] Could not save key file; using for this session only.\n";
                }
            }
        }
        return true;
    };

    for (;;) {
        std::cout << "\n========================================================================\n"
                  << " DualAMDRec v2.4.1 - YouTube Live Streamer (Zero-Hook Dual-AMD)\n"
                  << "========================================================================\n"
                  << " Capture GPU : " << caps.captureGpuName
                  << "  (" << caps.activeWidth << "x" << caps.activeHeight;
        if (caps.activeRefreshHz > 0) std::cout << " @ " << caps.activeRefreshHz << " Hz";
        std::cout << ")\n"
                  << " Encode GPU  : " << caps.encodeGpuName << " (Hardware CBR + 192 kbps AAC-LC)\n"
                  << "------------------------------------------------------------------------\n"
                  << " YouTube Live Presets:\n";
        for (size_t i = 0; i < available.size(); ++i) {
            const auto& p = available[i];
            std::cout << "  [" << std::right << std::setw(2) << (i + 1) << "] "
                      << std::left << std::setw(14) << p.label
                      << " | " << p.summary << "\n";
        }
        std::cout << "------------------------------------------------------------------------\n"
                  << " Ingest URL  : " << opts.streamUrl
                  << (opts.streamUrl.rfind("rtmps://", 0) == 0 ? " (TLS Encrypted)" : " (Standard TCP)")
                  << "   [T to switch, U custom]\n"
                  << " Stream Key  : " << MaskStreamKey(opts.streamKey) << "   [K to set/change]\n"
                  << " Desktop Aud : " << selectedAudioLabel()
                  << (caps.audioOutputs.size() > 1 ? "   [A to switch]\n" : "\n")
                  << " Microphone  : ";
        if (opts.enableMic && !caps.mics.empty()) {
            std::cout << "ON  " << selectedMicLabel() << " ("
                      << std::showpos << std::fixed << std::setprecision(0) << opts.micGainDb << std::noshowpos
                      << " dB)   [V toggle"
                      << (caps.mics.size() > 1 ? ", D switch" : "") << ", G gain]\n";
        } else if (caps.mics.empty()) {
            std::cout << "UNAVAILABLE (no active Windows mic found)\n";
        } else {
            std::cout << "OFF (desktop + Discord only; press F10 live anytime)   [V toggle]\n";
        }
        std::cout << " Local Save  : ";
        if (localSaveMode == 0) {
            std::cout << "OFF (Stream only — zero disk usage)   [R to toggle]\n";
        } else if (localSaveMode == 1) {
            std::cout << "ON  (Simultaneous crash-safe .mkv copy)   [R to toggle]\n";
        } else {
            std::cout << "ON  (Simultaneous .mp4 copy)   [R to toggle]\n";
        }
        std::cout << " Hotkeys     : [F9] Start/Stop Stream  |  [F10] Live Mic ON/MUTE\n"
                  << "------------------------------------------------------------------------\n"
                  << " Pick preset [1-" << available.size()
                  << "], [K] Key"
                  << (caps.audioOutputs.size() > 1 ? ", [A] Audio" : "")
                  << ", [V] Mic" << (caps.mics.size() > 1 ? ", [D] MicDev" : "")
                  << ", [G] Gain, [R] Save, [T] TLS, or [Q] Quit: " << std::flush;

        std::string input;
        if (!std::getline(std::cin, input)) {
            return false;
        }
        input = TrimWhitespace(input);
        if (input.empty()) continue;

        if (input == "q" || input == "Q") {
            return false;
        }
        if (input == "k" || input == "K") {
            promptAndSaveKey();
            continue;
        }
        if (input == "t" || input == "T") {
            opts.streamUrl = (opts.streamUrl == kYtRtmpsUrl) ? kYtRtmpUrl : kYtRtmpsUrl;
            continue;
        }
        if (input == "u" || input == "U") {
            std::cout << "  Enter custom rtmp:// or rtmps:// server URL: " << std::flush;
            std::string customUrl;
            if (std::getline(std::cin, customUrl)) {
                customUrl = TrimWhitespace(customUrl);
                if (customUrl.rfind("rtmp://", 0) == 0 || customUrl.rfind("rtmps://", 0) == 0) {
                    opts.streamUrl = customUrl;
                } else if (!customUrl.empty()) {
                    std::cout << "  [WARN] URL must start with rtmp:// or rtmps://\n";
                }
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
        if ((input == "a" || input == "A") && caps.audioOutputs.size() > 1) {
            // Cycle: Auto (follow default) -> [0] -> [1] -> ... -> Auto
            if (!opts.audioDeviceIndex.has_value()) {
                opts.audioDeviceIndex = 0u;
            } else if (*opts.audioDeviceIndex + 1 < caps.audioOutputs.size()) {
                opts.audioDeviceIndex = *opts.audioDeviceIndex + 1;
            } else {
                opts.audioDeviceIndex.reset();
            }
            continue;
        }
        if ((input == "d" || input == "D") && caps.mics.size() > 1) {
            // Cycle: Auto (follow default) -> [0] -> [1] -> ... -> Auto
            if (!opts.micDeviceIndex.has_value()) {
                opts.micDeviceIndex = 0u;
            } else if (*opts.micDeviceIndex + 1 < caps.mics.size()) {
                opts.micDeviceIndex = *opts.micDeviceIndex + 1;
            } else {
                opts.micDeviceIndex.reset();
            }
            opts.enableMic = true;
            opts.micStartMuted = false;
            continue;
        }
        if (input == "g" || input == "G") {
            size_t nextIdx = 0;
            for (size_t i = 0; i < gainSteps.size(); ++i) {
                if (std::fabs(opts.micGainDb - gainSteps[i]) < 0.5f) {
                    nextIdx = (i + 1) % gainSteps.size();
                    break;
                }
            }
            opts.micGainDb = gainSteps[nextIdx];
            continue;
        }
        if (input == "r" || input == "R") {
            localSaveMode = (localSaveMode + 1) % 3;
            continue;
        }

        // Preset selection
        try {
            size_t pos = 0;
            unsigned long choice = std::stoul(input, &pos);
            if (pos == input.size() && choice >= 1 && choice <= available.size()) {
                if (opts.streamKey.empty()) {
                    std::cout << "\n[INFO] Please enter your YouTube Stream Key before going live:\n";
                    if (!promptAndSaveKey() || opts.streamKey.empty()) {
                        continue;
                    }
                }

                std::string masked;
                std::string valErr;
                if (!RtmpPublisher::ValidateAndMaskEndpoint(opts.streamUrl, opts.streamKey, masked, valErr)) {
                    std::cout << "[ERROR] " << valErr << "\n";
                    continue;
                }

                const auto& p = available[choice - 1];
                opts.width = p.width;
                opts.height = p.height;
                opts.fps = p.fps;
                opts.codec = p.codec;
                opts.preset = p.qualityPreset;
                opts.presetExplicit = true;
                opts.bitrateKbps = p.bitrateKbps;
                opts.useCbr = true;
                opts.rawOnly = false;
                opts.alsoRecord = (localSaveMode != 0);
                opts.outputFormat = (localSaveMode == 2) ? OutputFormat::Mp4 : OutputFormat::Mkv;
                opts.waitHotkey = true; // Wait for F9 so user can tab into The Forest before going live!

                std::cout << "\n[INFO] Ready to stream: " << p.label << " @ " << p.bitrateKbps
                          << " kbps CBR -> " << masked
                          << (opts.enableMic ? " [Mic: ON]" : " [Mic: OFF]")
                          << (opts.alsoRecord
                                  ? (std::string(" [Local Save: .") + FormatName(opts.outputFormat) + "]")
                                  : " [Stream Only]")
                          << "\n\n";
                return true;
            }
        } catch (...) {
        }

        std::cout << "[WARN] Invalid option '" << input << "'. Enter 1-" << available.size()
                  << ", K, V, G, R, T, U, or Q.\n";
    }
}

} // namespace dualamd
