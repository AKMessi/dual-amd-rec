#include "amf/amf_runtime.hpp"
#include "audio/wasapi_capture.hpp"
#include "audio/wasapi_mic_capture.hpp"
#include "common/cli_options.hpp"
#include "common/hr_util.hpp"
#include "common/presets.hpp"
#include "common/stream_menu.hpp"
#include "gpu/gpu_enumerator.hpp"
#include "recorder.hpp"

#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr int kHotkeyToggleId = 1;
constexpr int kHotkeyMicToggleId = 2;

std::atomic<bool> gExitRequested{ false };
std::atomic<DWORD> gMainThreadId{ 0 };
std::atomic<HANDLE> gShutdownCompleteEvent{ nullptr };

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    switch (ctrlType) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_SHUTDOWN_EVENT: {
            gExitRequested.store(true, std::memory_order_release);
            DWORD tid = gMainThreadId.load(std::memory_order_acquire);
            if (tid != 0) {
                PostThreadMessageW(tid, WM_QUIT, 0, 0);
            }
            // For window close ('X' button) or system shutdown, Windows terminates the process
            // the instant ConsoleCtrlHandler returns. Hold the handler until RunRecorder()
            // finishes draining Vega 8 and writing MKV Cues/SeekHead/Duration (~150-300 ms).
            if (ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_SHUTDOWN_EVENT) {
                HANDLE ev = gShutdownCompleteEvent.load(std::memory_order_acquire);
                if (ev != nullptr) {
                    WaitForSingleObject(ev, 4500);
                }
            }
            return TRUE;
        }
        default:
            return FALSE;
    }
}

class ScopedHotkey {
public:
    ScopedHotkey(int id, UINT modifiers, UINT vk) : id_(id) {
        registered_ = (RegisterHotKey(nullptr, id_, modifiers, vk) != FALSE);
    }
    ~ScopedHotkey() {
        if (registered_) {
            UnregisterHotKey(nullptr, id_);
        }
    }
    ScopedHotkey(const ScopedHotkey&) = delete;
    ScopedHotkey& operator=(const ScopedHotkey&) = delete;

    bool IsRegistered() const { return registered_; }

private:
    int id_ = 0;
    bool registered_ = false;
};

std::string DefaultExtension(const dualamd::CliOptions& opts) {
    if (opts.rawOnly) {
        return opts.codec == dualamd::VideoCodec::HEVC ? ".h265" : ".h264";
    }
    return dualamd::ResolveOutputFormat(opts) == dualamd::OutputFormat::Mp4 ? ".mp4" : ".mkv";
}

std::string MakeOutputPath(const dualamd::CliOptions& opts, uint32_t takeNumber) {
    if (!opts.outputPath.empty()) {
        if (takeNumber <= 1) {
            return opts.outputPath;
        }
        std::filesystem::path p(opts.outputPath);
        std::ostringstream oss;
        oss << p.stem().string() << "_" << std::setw(3) << std::setfill('0') << takeNumber
            << p.extension().string();
        return (p.parent_path() / oss.str()).string();
    }

    auto now = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm localTm{};
    localtime_s(&localTm, &tt);

    std::ostringstream baseOss;
    baseOss << "DualAMDRec_" << std::put_time(&localTm, "%Y%m%d_%H%M%S");
    const std::string base = baseOss.str();
    const std::string ext = DefaultExtension(opts);

    std::string candidate = base + ext;
    std::error_code ec;
    for (uint32_t suffix = 2; std::filesystem::exists(candidate, ec) && suffix < 1000; ++suffix) {
        std::ostringstream alt;
        alt << base << "_" << std::setw(3) << std::setfill('0') << suffix << ext;
        candidate = alt.str();
    }
    return candidate;
}

void PrintSummary(const dualamd::RecordingSummary& s) {
    const double outMb = static_cast<double>(s.outputBytes) / (1024.0 * 1024.0);
    const double avgCapFps = (s.elapsedSeconds > 0.05) ? (static_cast<double>(s.capturedFrames) / s.elapsedSeconds) : 0.0;
    const double avgEncFps = (s.elapsedSeconds > 0.05) ? (static_cast<double>(s.encodedFrames) / s.elapsedSeconds) : 0.0;
    const double avgMbps = (s.elapsedSeconds > 0.05) ? ((static_cast<double>(s.outputBytes) * 8.0) / (s.elapsedSeconds * 1'000'000.0)) : 0.0;

    const double uniquePct = (s.capturedFrames > 0)
        ? (100.0 * static_cast<double>(s.uniqueFrames) / static_cast<double>(s.capturedFrames))
        : 0.0;

    std::ostringstream oss;
    if (s.streamed) {
        const double streamMb = static_cast<double>(s.streamBytesSent) / (1024.0 * 1024.0);
        const double avgUpMbps = (s.elapsedSeconds > 0.05)
            ? ((static_cast<double>(s.streamBytesSent) * 8.0) / (s.elapsedSeconds * 1'000'000.0))
            : 0.0;
        oss << "Live stream ended: " << s.streamEndpointMasked << "\n"
            << "  Duration:    " << std::fixed << std::setprecision(2) << s.elapsedSeconds << " s\n"
            << "  Video:       captured=" << s.capturedFrames << " (" << std::setprecision(1) << avgCapFps << " fps)"
            << ", unique=" << s.uniqueFrames << " (" << uniquePct << "%)"
            << ", encoded=" << s.encodedFrames << " (" << avgEncFps << " fps)"
            << ", dropped=" << s.droppedFrames
            << ", access-lost recoveries=" << s.accessLostRecoveries << "\n"
            << "  Copy+Map:    " << std::setprecision(2) << s.avgCopyMapMs << " ms avg\n"
            << "  Audio:       " << s.audioFrames << " PCM frames (48 kHz stereo)";
        if (s.micFrames > 0) {
            oss << " | Mic mixed: " << s.micFrames << " frames";
        }
        oss << "\n  Uploaded:    " << std::setprecision(2) << streamMb << " MB (" << avgUpMbps
            << " Mbps avg), net-dropped=" << s.streamDroppedVideo
            << ", reconnects=" << s.streamReconnects;
        if (!s.outputPath.empty()) {
            oss << "\n  Local Copy:  " << s.outputPath << " (" << std::setprecision(2) << outMb
                << " MB, " << avgMbps << " Mbps avg)";
        }
    } else {
        oss << "Recording finalized: " << s.outputPath << "\n"
            << "  Duration:    " << std::fixed << std::setprecision(2) << s.elapsedSeconds << " s\n"
            << "  Video:       captured=" << s.capturedFrames << " (" << std::setprecision(1) << avgCapFps << " fps)"
            << ", unique=" << s.uniqueFrames << " (" << uniquePct << "%)"
            << ", encoded=" << s.encodedFrames << " (" << avgEncFps << " fps)"
            << ", dropped=" << s.droppedFrames
            << ", access-lost recoveries=" << s.accessLostRecoveries << "\n"
            << "  Copy+Map:    " << std::setprecision(2) << s.avgCopyMapMs << " ms avg\n"
            << "  Audio:       " << s.audioFrames << " PCM frames (48 kHz stereo)";
        if (s.micFrames > 0) {
            oss << " | Mic mixed: " << s.micFrames << " frames";
        }
        oss << "\n"
            << "  Output Size: " << std::setprecision(2) << outMb << " MB (" << avgMbps << " Mbps avg)";
    }
    dualamd::LogInfo(oss.str());
}

void PrintProbeResult(const dualamd::AmfCodecProbeResult& r) {
    std::cout << "  Codec: " << r.codecLabel << "\n";
    if (!r.componentCreated) {
        std::cout << "    Status: FAILED (" << r.error << ")\n";
        return;
    }
    if (r.capsQueried) {
        std::cout << "    Acceleration: " << r.accelTypeName << "\n"
                  << "    Resolution:   " << r.minWidth << "x" << r.minHeight
                  << " .. " << r.maxWidth << "x" << r.maxHeight
                  << " (VertAlign: " << r.vertAlign << ")\n"
                  << "    NV12 Input:   " << (r.nv12Supported ? "YES" : "NO")
                  << " | DX11 Mem: " << (r.dx11Supported ? "YES" : "NO")
                  << " | QueryTimeout: " << (r.queryTimeoutSupported ? "YES" : "NO")
                  << " | B-Frames Cap: " << (r.bFramesSupported ? "YES (disabled for VCN 1.0)" : "NO") << "\n"
                  << "    MaxBitrate:   " << (r.maxBitrate / 1000000) << " Mbps"
                  << " | MaxProfile: " << r.maxProfile
                  << " | MaxLevel: " << r.maxLevel
                  << " | HW Instances: " << r.numHwInstances << "\n";
    }
    std::cout << "    Init Self-Test (1920x1080@60 NV12): " << (r.initSucceeded ? "PASS" : "FAIL")
              << " | ExtraData: " << r.extraDataBytes << " bytes\n"
              << "    DX11 NV12 Surface Alloc:             " << (r.surfaceAllocSucceeded ? "PASS" : "FAIL") << "\n";
    if (!r.error.empty()) {
        std::cout << "    Error: " << r.error << "\n";
    }
}

bool SetupDualGpuAndAmf(
    const dualamd::CliOptions& opts,
    bool printAdapterTable,
    dualamd::SelectedGpus& outSelected,
    dualamd::D3D11DeviceBundle& outCapture,
    dualamd::D3D11DeviceBundle& outEncode,
    dualamd::AmfRuntime& outAmf,
    std::string& errorOut) {
    std::vector<dualamd::GpuAdapterInfo> adapters;
    if (!dualamd::GpuEnumerator::EnumerateAdapters(adapters, errorOut)) {
        return false;
    }
    if (!dualamd::GpuEnumerator::SelectGpus(
            adapters, opts.captureGpuIndex, opts.encodeGpuIndex, outSelected, errorOut)) {
        dualamd::GpuEnumerator::PrintAdapterList(adapters, nullptr);
        return false;
    }
    if (printAdapterTable) {
        dualamd::GpuEnumerator::PrintAdapterList(adapters, &outSelected);
    }

    dualamd::LogInfo("Capture GPU: [" + std::to_string(outSelected.captureAdapterIndex) + "] " +
                     dualamd::WideToUtf8(outSelected.captureInfo.description) +
                     " (Output " + std::to_string(outSelected.captureOutputIndex) + ")");
    if (!dualamd::GpuEnumerator::CreateDeviceForAdapter(
            outSelected.captureAdapterIndex, false, outCapture, errorOut)) {
        return false;
    }

    dualamd::LogInfo("Encode GPU:  [" + std::to_string(outSelected.encodeAdapterIndex) + "] " +
                     dualamd::WideToUtf8(outSelected.encodeInfo.description));
    if (!dualamd::GpuEnumerator::CreateDeviceForAdapter(
            outSelected.encodeAdapterIndex, true, outEncode, errorOut)) {
        return false;
    }

    if (!outAmf.Initialize(
            outEncode.device.Get(),
            outEncode.info.vendorId,
            outEncode.info.deviceId,
            errorOut)) {
        return false;
    }

    dualamd::LogInfo("AMF Runtime: v" + dualamd::AmfRuntime::FormatAmfVersion(outAmf.RuntimeVersion()) +
                     " (negotiated v" + dualamd::AmfRuntime::FormatAmfVersion(outAmf.NegotiatedVersion()) +
                     ") -> " + outAmf.LoadedDllPath());
    return true;
}

int RunHardwareProbe(const dualamd::CliOptions& opts) {
    dualamd::SelectedGpus selected{};
    dualamd::D3D11DeviceBundle captureBundle{};
    dualamd::D3D11DeviceBundle encodeBundle{};
    dualamd::AmfRuntime amf;
    std::string err;

    if (!SetupDualGpuAndAmf(opts, true, selected, captureBundle, encodeBundle, amf, err)) {
        dualamd::LogError(err);
        return 1;
    }

    std::cout << "\nAMF Encoder Capability Self-Test on "
              << dualamd::WideToUtf8(encodeBundle.info.description) << ":\n"
              << "------------------------------------------------------------------------\n";
    auto hevcRes = amf.ProbeEncoder(true, 1920, 1080);
    PrintProbeResult(hevcRes);
    std::cout << "\n";
    auto avcRes = amf.ProbeEncoder(false, 1920, 1080);
    PrintProbeResult(avcRes);
    std::cout << "------------------------------------------------------------------------\n";

    bool allOk = hevcRes.initSucceeded && hevcRes.surfaceAllocSucceeded &&
                 avcRes.initSucceeded && avcRes.surfaceAllocSucceeded;
    if (allOk) {
        dualamd::LogInfo("Hardware probe PASSED: " +
                         dualamd::WideToUtf8(encodeBundle.info.description) +
                         " AMF HEVC & AVC hardware encoders initialized cleanly.");
        return 0;
    }

    dualamd::LogError("Hardware probe FAILED for one or more encoders.");
    return 1;
}

int RunListPresets(const dualamd::CliOptions& opts) {
    dualamd::SelectedGpus selected{};
    dualamd::D3D11DeviceBundle captureBundle{};
    dualamd::D3D11DeviceBundle encodeBundle{};
    dualamd::AmfRuntime amf;
    std::string err;

    if (!SetupDualGpuAndAmf(opts, false, selected, captureBundle, encodeBundle, amf, err)) {
        dualamd::LogError(err);
        return 1;
    }

    const auto caps = dualamd::BuildSystemCapabilities(selected, amf);
    const auto evaluated = dualamd::EvaluatePresetsForSystem(caps);
    dualamd::PrintSystemCapabilitiesAndPresets(caps, evaluated, std::cout);
    return 0;
}

int RunRecorder(const dualamd::CliOptions& initialOpts) {
    // Raise process priority above normal so DualAMDRec (~3% CPU) and AMF's internal
    // driver worker threads are never starved when 4-core games hit 100% CPU streaming spikes.
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    dualamd::ScopedTimerPeriod timerPeriod(1);

    dualamd::CliOptions opts = initialOpts;

    dualamd::SelectedGpus selected{};
    dualamd::D3D11DeviceBundle captureBundle{};
    dualamd::D3D11DeviceBundle encodeBundle{};
    dualamd::AmfRuntime amf;
    std::string err;

    if (!SetupDualGpuAndAmf(opts, false, selected, captureBundle, encodeBundle, amf, err)) {
        dualamd::LogError(err);
        return 1;
    }

    // Validate display & encoder support for named presets, interactive menus, or explicit resolutions.
    const bool needCapCheck = opts.interactiveMenu || opts.streamMenu || !opts.presetId.empty() ||
                              (!opts.testPattern && !opts.allowUpscale && (opts.width > 0 || opts.height > 0));
    if (needCapCheck) {
        const auto caps = dualamd::BuildSystemCapabilities(selected, amf);

        if (opts.streamMenu) {
            if (!dualamd::RunInteractiveStreamMenu(caps, opts)) {
                return 0;
            }
        } else if (opts.interactiveMenu) {
            if (!dualamd::RunInteractivePresetMenu(caps, opts)) {
                return 0;
            }
        } else if (!opts.presetId.empty()) {
            dualamd::RecordingPresetDef def{};
            if (!dualamd::FindPresetById(opts.presetId, def)) {
                dualamd::LogError("Unknown --preset-id '" + opts.presetId +
                                  "'. Run --list-presets to see valid presets for your display.");
                return 1;
            }
            if (!opts.testPattern && !opts.allowUpscale) {
                const auto evaluated = dualamd::EvaluatePresetsForSystem(caps);
                for (const auto& ep : evaluated) {
                    if (std::string(ep.def.id) == def.id && !ep.available) {
                        dualamd::LogError("Preset '" + std::string(def.id) + "' (" +
                                          std::to_string(def.width) + "x" + std::to_string(def.height) +
                                          "@" + std::to_string(def.fps) + ") is not available on this system: " +
                                          ep.unavailableReason +
                                          ". Run --list-presets to see supported presets.");
                        return 1;
                    }
                }
            }
            dualamd::ApplyPresetToOptions(def, opts);
        } else if (!opts.testPattern && !opts.allowUpscale && (opts.width > 0 || opts.height > 0)) {
            if (caps.activeWidth > 0 && caps.activeHeight > 0 &&
                (opts.width > caps.activeWidth || opts.height > caps.activeHeight)) {
                std::ostringstream oss;
                oss << "Requested output resolution " << opts.width << "x" << opts.height
                    << " exceeds active capture display " << caps.activeWidth << "x" << caps.activeHeight;
                if (caps.maxDisplayWidth >= opts.width && caps.maxDisplayHeight >= opts.height) {
                    oss << " (your monitor supports up to " << caps.maxDisplayWidth << "x"
                        << caps.maxDisplayHeight << " — raise Windows Display resolution first)";
                } else {
                    oss << " (panel max is " << caps.maxDisplayWidth << "x" << caps.maxDisplayHeight << ")";
                }
                oss << ". Run --list-presets to see supported modes, or pass --allow-upscale to override.";
                dualamd::LogError(oss.str());
                return 1;
            }
            if (opts.width > caps.maxEncodeWidth || opts.height > caps.maxEncodeHeight) {
                dualamd::LogError("Requested output resolution " + std::to_string(opts.width) + "x" +
                                  std::to_string(opts.height) + " exceeds encode GPU max " +
                                  std::to_string(caps.maxEncodeWidth) + "x" + std::to_string(caps.maxEncodeHeight) + ".");
                return 1;
            }
        }
    }

    dualamd::ScopedHandle shutdownDoneEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    gExitRequested.store(false, std::memory_order_release);
    gMainThreadId.store(GetCurrentThreadId(), std::memory_order_release);
    gShutdownCompleteEvent.store(shutdownDoneEvent.Get(), std::memory_order_release);
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    struct CtrlHandlerCleanup {
        HANDLE ev = nullptr;
        ~CtrlHandlerCleanup() {
            if (ev != nullptr) {
                SetEvent(ev);
            }
            SetConsoleCtrlHandler(ConsoleCtrlHandler, FALSE);
            gShutdownCompleteEvent.store(nullptr, std::memory_order_release);
        }
    } ctrlCleanup{ shutdownDoneEvent.Get() };

    // Ensure the main thread has a message queue before RegisterHotKey / PostThreadMessage.
    MSG initMsg{};
    PeekMessageW(&initMsg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    const bool isStreamMode = dualamd::IsStreaming(opts);
    ScopedHotkey hotkeyF9(kHotkeyToggleId, MOD_NOREPEAT, VK_F9);
    ScopedHotkey hotkeyF10(kHotkeyMicToggleId, MOD_NOREPEAT, VK_F10);
    const std::string actionNoun = isStreamMode ? "stream" : "recording";
    if (hotkeyF9.IsRegistered() && hotkeyF10.IsRegistered()) {
        dualamd::LogInfo("Controls: Press [F9] to toggle " + actionNoun + " start/stop | [F10] to toggle mic ON/MUTE | [Ctrl+C] to cleanly exit.");
    } else if (hotkeyF9.IsRegistered()) {
        dualamd::LogInfo("Controls: Press [F9] to toggle " + actionNoun + " start/stop | [Ctrl+C] to cleanly exit.");
        dualamd::LogWarn("Could not register global hotkey F10 (already in use by another app).");
    } else {
        dualamd::LogWarn("Could not register global hotkey F9 (already in use by another app). Use [Ctrl+C] to stop.");
    }

    dualamd::RecordingSession session;
    uint32_t takeCounter = 0;

    auto updateConsoleTitle = [&]() {
        if (!session.IsRunning()) {
            SetConsoleTitleW(opts.enableMic
                ? (opts.micStartMuted ? L"DualAMDRec [IDLE | Mic: MUTED]" : L"DualAMDRec [IDLE | Mic: ON]")
                : L"DualAMDRec [IDLE]");
        } else if (session.IsStreaming()) {
            if (session.IsMicActive()) {
                SetConsoleTitleW(session.IsMicMuted()
                    ? L"DualAMDRec [LIVE STREAM | Mic: MUTED]"
                    : L"DualAMDRec [LIVE STREAM | Mic: ON]");
            } else {
                SetConsoleTitleW(L"DualAMDRec [LIVE STREAM | Mic: OFF]");
            }
        } else if (session.IsMicActive()) {
            SetConsoleTitleW(session.IsMicMuted()
                ? L"DualAMDRec [REC | Mic: MUTED]"
                : L"DualAMDRec [REC | Mic: ON]");
        } else {
            SetConsoleTitleW(L"DualAMDRec [REC | Mic: OFF]");
        }
    };

    auto startNewTake = [&]() -> bool {
        ++takeCounter;
        const bool needLocalPath = !dualamd::IsStreaming(opts) || opts.alsoRecord || !opts.outputPath.empty();
        const std::string outPath = needLocalPath ? MakeOutputPath(opts, takeCounter) : std::string{};
        std::string startErr;
        if (!session.Start(opts, selected, captureBundle, encodeBundle, amf, outPath, startErr)) {
            dualamd::LogError("Failed to start " + actionNoun + ": " + startErr);
            return false;
        }
        updateConsoleTitle();
        return true;
    };

    auto stopActiveTake = [&]() -> bool {
        if (!session.IsRunning()) {
            return true;
        }
        dualamd::RecordingSummary summary{};
        std::string stopErr;
        bool ok = session.Stop(summary, stopErr);
        PrintSummary(summary);
        if (!ok && !stopErr.empty()) {
            dualamd::LogError("Recording finalization error: " + stopErr);
        }
        updateConsoleTitle();
        return ok;
    };

    if (opts.waitHotkey) {
        updateConsoleTitle();
        dualamd::LogInfo("Waiting for [F9] to begin " + actionNoun + " (tab into your game first, then press F9)...");
    } else {
        if (!startNewTake()) {
            return 1;
        }
    }

    bool cleanExitOk = true;
    while (!gExitRequested.load(std::memory_order_acquire)) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);

        MSG msg{};
        bool gotQuit = false;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                gotQuit = true;
                break;
            }
            if (msg.message == WM_HOTKEY && msg.wParam == kHotkeyToggleId) {
                if (session.IsRunning()) {
                    if (!stopActiveTake()) {
                        cleanExitOk = false;
                    }
                    dualamd::LogInfo("Idle. Press [F9] to start a new " + actionNoun + ", [F10] to toggle mic, or [Ctrl+C] to exit.");
                } else {
                    if (!startNewTake()) {
                        cleanExitOk = false;
                    }
                }
            } else if (msg.message == WM_HOTKEY && msg.wParam == kHotkeyMicToggleId) {
                if (session.IsRunning()) {
                    std::string micStatus;
                    const bool ok = session.ToggleMic(micStatus);
                    std::cout << "\n";
                    if (ok) {
                        dualamd::LogInfo(micStatus);
                    } else {
                        dualamd::LogWarn(micStatus);
                    }
                    updateConsoleTitle();
                } else {
                    if (!opts.enableMic) {
                        opts.enableMic = true;
                        opts.micStartMuted = false;
                        dualamd::LogInfo("Next take microphone: ON (press F10 to toggle).");
                    } else if (!opts.micStartMuted) {
                        opts.micStartMuted = true;
                        dualamd::LogInfo("Next take microphone: MUTED (press F10 to toggle).");
                    } else {
                        opts.enableMic = false;
                        opts.micStartMuted = false;
                        dualamd::LogInfo("Next take microphone: OFF (press F10 to toggle).");
                    }
                    updateConsoleTitle();
                }
            }
        }
        if (gotQuit) {
            break;
        }

        if (session.IsRunning()) {
            session.PollTelemetry();
            std::string autoStopReason;
            if (session.AutoStopRequested(autoStopReason)) {
                std::cout << "\n";
                dualamd::LogError(autoStopReason);
                if (!stopActiveTake()) {
                    cleanExitOk = false;
                }
                break;
            }
            if (opts.durationSeconds > 0 &&
                session.ElapsedSeconds() >= static_cast<double>(opts.durationSeconds)) {
                dualamd::LogInfo("Reached requested duration (" + std::to_string(opts.durationSeconds) + " s).");
                break;
            }
        }
    }

    if (session.IsRunning()) {
        if (!stopActiveTake()) {
            cleanExitOk = false;
        }
    }

    return cleanExitOk ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    // Request Per-Monitor DPI Awareness v2 so DXGI Desktop Duplication always sees physical pixels.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    dualamd::ScopedComInit comInit(COINIT_MULTITHREADED);
    if (!comInit.Ok()) {
        dualamd::LogError("CoInitializeEx failed: " + dualamd::FormatHResult(comInit.Result()));
        return 1;
    }

    dualamd::CliOptions opts{};
    std::string parseErr;
    if (!dualamd::ParseCliOptions(argc, argv, opts, parseErr)) {
        dualamd::LogError(parseErr);
        std::cerr << "\n";
        dualamd::PrintUsage(std::cerr);
        return 1;
    }

    if (opts.showHelp) {
        dualamd::PrintUsage(std::cout);
        return 0;
    }

    if (opts.listGpus) {
        std::vector<dualamd::GpuAdapterInfo> adapters;
        std::string err;
        if (!dualamd::GpuEnumerator::EnumerateAdapters(adapters, err)) {
            dualamd::LogError(err);
            return 1;
        }
        dualamd::SelectedGpus selected{};
        bool hasSelection = dualamd::GpuEnumerator::SelectGpus(
            adapters, opts.captureGpuIndex, opts.encodeGpuIndex, selected, err);
        dualamd::GpuEnumerator::PrintAdapterList(adapters, hasSelection ? &selected : nullptr);
        if (!hasSelection) {
            dualamd::LogWarn(err);
        }
        return 0;
    }

    if (opts.listAudio) {
        std::vector<dualamd::AudioOutputDeviceInfo> outputs;
        std::string err;
        if (!dualamd::WasapiLoopbackCapture::EnumerateDevices(outputs, err)) {
            dualamd::LogError(err);
            return 1;
        }
        dualamd::WasapiLoopbackCapture::PrintDeviceList(outputs, opts.audioDeviceIndex, std::cout);
        return 0;
    }

    if (opts.listMics) {
        std::vector<dualamd::MicDeviceInfo> mics;
        std::string err;
        if (!dualamd::WasapiMicCapture::EnumerateDevices(mics, err)) {
            dualamd::LogError(err);
            return 1;
        }
        dualamd::WasapiMicCapture::PrintDeviceList(mics, opts.micDeviceIndex, std::cout);
        return 0;
    }

    if (opts.listPresets) {
        return RunListPresets(opts);
    }

    if (opts.probe) {
        return RunHardwareProbe(opts);
    }

    return RunRecorder(opts);
}
