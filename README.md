# DualAMDRec v2.4

Lightweight, zero-compositor, zero-hook Windows 11 x64 game recorder & YouTube Live streamer built in C++20 for dual-AMD systems—especially encoder-less RDNA 2 GPUs (**RX 6400 / RX 6500 XT**) paired with a Ryzen APU iGPU (developed & tested on **AMD Radeon RX 6400 + AMD Radeon Vega 8 / VCN 1.0**).

## Architecture (v2.4 Bare-Metal 4K/1440p Zero-Copy, Live Mic Mixer & YouTube RTMP/RTMPS)

```
RX 6400 (Capture GPU, Primary Output)
  ├── DXGI Desktop Duplication (IDXGIOutputDuplication, zero hooks / anti-cheat safe)
  │     ├── Exact rational pacing + soft DWM LastPresentTime PLL (locks ~1.5 ms post-VBlank)
  │     ├── Smooth CFR-snapped 100 ns timestamps + zero-drop frame duplication on static scenes
  │     ├── GPU Hardware Pointer Capture (Color / Monochrome AND-XOR / Masked Color)
  │     └── Auto-recovers from DXGI_ERROR_ACCESS_LOST (Alt-Tab, UAC, resolution change)
  ├── Embedded HLSL Compute Shader (cs_5_0, BT.709 limited-range)
  │     ├── Native 1:1 SrcTex.Load() (bit-exact) OR 16-tap Lanczos2 sharpening downscaler
  │     ├── RDNA 2 LDS (groupshared) chroma neighbor reuse (~30% fewer RX 6400 texture fetches, bit-exact)
  │     ├── Optional 4x4 ordered Bayer sub-LSB dithering (eliminates dark-scene gradient banding)
  │     └── Single-pass BGRA -> NV12 (R8_UNORM Y + R8G8_UNORM UV) + GPU cursor compositing
  └── 6-Slot Non-Blocking Staging FIFO (D3D11_MAP_FLAG_DO_NOT_WAIT, 1-in/1-out shock absorber) + Zero-GPU-Work Duplicate Bypass
          │  (never stalls capture clock; AVX2 VMOVNTDQA + L3-safe VMOVNTDQ readback for >=1440p)
          ▼
    Refcounted 64B-Aligned NV12 Pool (16-20 frames, freed on stop) + Bounded Lock-Free SPSC Queue (capacity 12 = 200 ms)
          │  (system RAM transfer — no cross-GPU shared handles across split AMD drivers)
          ▼
Vega 8 iGPU (Encode GPU, VCN 1.0)
  ├── Explicit ID3D11Device bound to Vega 8 adapter (never nullptr)
  ├── Dynamic AMF loader (amfrt64.dll + automatic split-branch DriverStore amfrtdrv64.dll fallback)
  ├── Zero-Copy Direct DX11 Dynamic Upload (12-slot D3D11_USAGE_DYNAMIC NV12 -> CreateSurfaceFromDX11Native)
  │     └── Eliminates Vega staging textures & CopyResource blits; unlocked AVX2 VMOVNTDQ streaming (~0.1ms Map)
  ├── VCN 1.0 SMU10 959 MHz Clock Keeper (auto-enabled on Vega for >=1440p: defeats idle 399 MHz VCLK lock, +2.6x FPS)
  └── Async SubmitInput + QueryOutput threads
        └── HEVC Main / AVC High, QUALITY/BALANCED/SPEED presets, 2-ref frames, I-frame QP = QP-2, VBAQ (VBR)
          │
          ├── + Dedicated WASAPI Loopback Thread (48 kHz 16-bit stereo PCM — captures Game + Discord)
          │     + Optional Toggleable WASAPI Microphone Thread (F10 live clickless mute, 80 Hz HPF, drift-locked
          │       soft-limiting AudioMixer, OFF by default on recording launchers)
          │     └── Built-in Windows Media Foundation AAC-LC Encoder (192 kbps stereo, used for MP4 & RTMP)
          ▼
Self-Contained Dual-Container Muxers & Live RTMP/RTMPS Publisher (Zero External DLLs)
  ├── MKV (.mkv, default): Crash-safe Matroska (0.1 ms TimestampScale, unknown-size Segment, per-keyframe
  │     flushed Clusters, lossless 48 kHz PCM audio, SeekHead + Cues + Duration patched on clean stop)
  ├── MP4 (.mp4, --format mp4): 64-bit ISO BMFF (>4 GB safe co64 + largesize mdat), universal hvc1/avc1 +
  │     BT.709 nclx colr + pasp + 192 kbps AAC-LC (mp4a/esds) + edts/elst A/V sync — instant edit/share ready
  └── Live Stream (Stream_YouTube.bat / --stream-url): Native Winsock2 + Windows Schannel TLS (rtmp/rtmps),
        YouTube Enhanced RTMP HEVC (hvc1) + H.264 (avc1) CBR + 192 kbps AAC-LC + optional simultaneous local save
```

### Split-Driver-Branch Dual-AMD Support
On Windows 11, RX 6400 (RDNA 2, `32.0.x` driver branch) and Vega 8 (Polaris/Vega, `31.0.x` driver branch) run on separate AMD driver branches. `C:\Windows\System32\amfrt64.dll` typically forwards to the newer RDNA 2 `amfrtdrv64.dll`, which reports `AMF_CODEC_NOT_SUPPORTED` when bound to Vega 8's D3D11 device. DualAMDRec loads `amfrt64.dll` first and, when no hardware encoder is exposed on the encode adapter, automatically resolves the encode GPU's matching DriverStore `amfrtdrv64.dll` via Windows Display Class metadata (`VEN_1002&DEV_xxxx`) with `LOAD_WITH_ALTERED_SEARCH_PATH`.

## Prerequisites

- **Windows 11 x64**
- **Visual Studio 2022 / 2026** (or Build Tools / user-local MSVC + Windows 11 SDK)
- **CMake 3.24+** and **Git** on `PATH`
- AMD drivers installed for both GPUs (Vega 8 enabled in BIOS/Device Manager)
- **Zero external runtime dependencies** (static CRT `/MT`, built-in OS DLLs only; AMF headers v1.5.3 fetched automatically at configure time via CMake `FetchContent`)

## Quick Start (Ready to Record)

**No Visual Studio or CMake needed:** grab the ready-to-run ~936 KB standalone binary + launchers from [**Releases (latest `win64.zip`)**](https://github.com/AKMessi/dual-amd-rec/releases/latest), unzip anywhere, and double-click **`Start_DualAMDRec.bat`** (for recording) or **`Stream_YouTube.bat`** (for YouTube Live streaming).

### Recommended: Smart Hardware-Aware Launcher (`Start_DualAMDRec.bat`)
Double-click **`Start_DualAMDRec.bat`** to auto-detect your active physical display resolution/refresh rate (DPI-aware, immune to Windows scaling) and your iGPU's AMF hardware encoder caps, showing **only the presets your system supports**:
- **Always available (`>= 720p`):** `720p60` (Lanczos2)
- **Available on `1080p+` displays:** `1080p30`, `1080p50` (`100 Hz ÷ 2`), `1080p50-vbr`, `1080p60`, `1080p60-vbr`, `1080p60-ultra`
- **Automatically unlocked ONLY on `1440p+` displays:** `1440p30` (CQP 20, L5.0), `1440p60` (45 Mbps VBR + VBAQ, `quality`, 0-drop on Vega 8, L5.0), and `1440p60-cqp` (CQP 20, `quality`, L5.0)
- **Automatically unlocked ONLY on `4K` displays:** `4k30` (55 Mbps VBR + VBAQ, `balanced`, locked 0-drop on Vega 8, L5.0) and `4k60` (80 Mbps VBR + VBAQ, `speed`, L5.1 — ~51 fps silicon ceiling on VCN 1.0, full 60 fps on VCN 2.0+)
- Toggle **MKV / MP4** (`M`) and **HEVC / AVC** (`C`) right inside the menu, and pick any preset by number or ID. If a 1440p/4K monitor is currently set lower in Windows Display Settings, DualAMDRec detects the panel max and tells you instead of silently upscaling.

### YouTube Live Streaming Launcher (`Stream_YouTube.bat`)
Double-click **`Stream_YouTube.bat`** for a dedicated YouTube Live wizard completely separate from your recording launchers:
- **YouTube Enhanced RTMP HEVC (`hvc1`) & Universal H.264 (`avc1`):** Presets for `1080p60` (`8,000` / `6,000` / `9,000 kbps`), `720p60` (`4,500 kbps`), `1080p30` (`4,500 kbps`), plus `1440p60` (`15,000 kbps`) and `4K30` (`20,000 kbps`) on supported displays — all in strict Vega 8 hardware **CBR** + `192 kbps` AAC-LC.
- **Hidden Stream Key Input:** Paste/type your YouTube stream key (`[K]`) with console echo disabled (safe while screen-sharing on Discord) and optional local save to gitignored `.youtube_key`. Never printed in logs.
- **Toggleable Microphone & Auto-Follow Audio (`[A]` / `[V]` / `[D]` / `[G]` / live `F10`):** Independent 48 kHz master-clock mixer with separate drift-locked desktop & mic rings, auto-follow on Windows default playback/mic switches, single-sided mic centering, 80 Hz rumble HPF, 10 ms clickless mute/unmute, soft-knee peak limiter, and live `D:` / `M:` dB signal meters.
- **Optional Simultaneous Local Save (`[R]`):** Stream-only (0 disk I/O), or save a local crash-safe `.mkv` or `.mp4` copy at the same time with virtually zero extra GPU/CPU overhead.
- **RTMP & Encrypted RTMPS (`[T]`):** Switch between standard TCP (`rtmp://`, port 1935) and Windows Schannel TLS (`rtmps://`, port 443), or enter any custom RTMP/RTMPS URL (`[U]`, e.g. Twitch/Kick).

### Direct 1-Click Preset Launchers
Pre-configured launchers save timestamped `.mkv` or `.mp4` files into `recordings\` by default (set the `DUALAMDREC_OUT` environment variable, e.g. `setx DUALAMDREC_OUT "D:\Recordings"`, to redirect all launchers to another folder or drive):

**Crash-Safe MKV Launchers (Lossless 48 kHz PCM audio, power-cut resilient):**
- **`Record_1080p60_HEVC.bat`** — **Daily Driver:** 1080p60 HEVC `quality`, CQP 20 (`I=18 / P=20`), Bayer dither (`F9` toggles start/stop, `Ctrl+C` cleanly finalizes).
- **`Record_1080p60_Action_VBR.bat`** — **Fast-Action / Racing (Forza, Shooters):** 1080p60 HEVC `speed`, Peak-Constrained VBR `28 Mbps` (`peak 42 Mbps`) + **VBAQ**.
- **`Record_1080p50_Action_VBR.bat`** — **100 Hz-Sync Fast-Action / Racing:** 1080p50 (`100 Hz ÷ 2`) HEVC `speed`, VBR `28 Mbps` + **VBAQ**.
- **`Record_1080p60_Ultra.bat`** — **Maximum Visual Fidelity (Scenic / Story Games like RDR2, Elden Ring):** 1080p60 HEVC `quality`, CQP 18 (`I=16 / P=18`).
- **`Record_1080p50_100HzSync.bat`** — **Zero-Judder 100 Hz Monitor Mode (Scenic):** 1080p50 HEVC `quality`, CQP 19 (`I=17 / P=19`).
- **`Record_1080p30_HEVC.bat`** — **Low-Overhead / Small Files:** 1080p30 HEVC `quality`, CQP 20 (HEVC Level 4.0).
- **`Record_720p60_HEVC.bat`** — **Lowest Overhead:** 720p60 HEVC `quality`, CQP 20 with **16-tap Lanczos2** GPU downscale.

**Direct MP4 Launchers (`hvc1` + 192 kbps AAC-LC, instant Discord / mobile / Premiere / CapCut ready):**
- **`Record_1080p60_HEVC_MP4.bat`** — **Daily Driver MP4:** 1080p60 HEVC `quality`, CQP 20 + 192 kbps AAC-LC.
- **`Record_1080p60_Action_VBR_MP4.bat`** — **Fast-Action / Racing MP4:** 1080p60 HEVC `speed`, 28 Mbps VBR + VBAQ + 192 kbps AAC-LC.
- **`Record_1080p50_Action_VBR_MP4.bat`** — **100 Hz-Sync Fast-Action MP4:** 1080p50 HEVC `speed`, 28 Mbps VBR + VBAQ + 192 kbps AAC-LC.
- **`Record_1080p30_HEVC_MP4.bat`** — **Low-Overhead MP4:** 1080p30 HEVC `quality`, CQP 20 + 192 kbps AAC-LC.
- *(Tip: Any launcher also accepts `--format mp4`, `--preset-id 1440p60`, `--preset-id 4k30`, etc., and passing `-o clip.mp4` auto-selects MP4!)*

**Diagnostics:**
- **`Probe_GPUs.bat`** — Verifies capture GPU + iGPU AMF encoders.

> **100 Hz FreeSync Smoothness Tip:** On 100 Hz FreeSync displays (50–100 Hz), for butter-smooth recordings either cap the game at **60 fps** (so FreeSync drops the display to 60 Hz for an exact 1:1 lock) or cap at **50 fps** and use **`Record_1080p50_Action_VBR.bat`** / **`Record_1080p50_100HzSync.bat`** (exact 2:1 integer lock with 100 Hz).

## Build (PowerShell + MSVC 2022)

Run the included build script (auto-detects either Visual Studio 2022 or the user-local MSVC 2022 + Windows 11 SDK + CMake toolchain):

```powershell
.\build.ps1
# Or for a clean rebuild:
.\build.ps1 -Clean
```

Or invoke CMake directly with Visual Studio:

```powershell
# Configure (fetches official AMD AMF headers via sparse FetchContent)
cmake -B build -A x64

# Build standalone static-CRT Release binary
cmake --build build --config Release
```

The compiled executable is placed at `build\bin\DualAMDRec.exe` (Ninja / `build.ps1`) or `build\bin\Release\DualAMDRec.exe` (Visual Studio generator).

## Hardware Verification

Before recording, verify dual-GPU detection and Vega 8 AMF hardware encoder initialization:

```powershell
# List all DXGI adapters, attached outputs, and auto-selected [CAPTURE] / [ENCODE] GPUs
.\build\bin\DualAMDRec.exe --list-gpus

# Run full Vega 8 AMF HEVC & AVC capability + 1080p60 NV12 Init self-test
.\build\bin\DualAMDRec.exe --probe
```

## Recommended Recording Presets

### 1080p60 Local Recording (Best Quality / Size Balance — HEVC Quality CQP 20)
```powershell
.\build\bin\DualAMDRec.exe --codec hevc --fps 60 --qp 20 --preset quality
```

### 1080p60 Archival / Ultra Quality (HEVC Quality CQP 18)
```powershell
.\build\bin\DualAMDRec.exe --codec hevc --fps 60 --qp 18 --preset quality
```

### 1080p50 Exact 100 Hz Divisor (Zero 3:2 Pulldown Judder on 100 Hz Displays)
```powershell
.\build\bin\DualAMDRec.exe --codec hevc --fps 50 --qp 19 --preset quality
```

### 720p60 Low-Overhead / Competitive Games (16-Tap Lanczos2 On-GPU Downscale)
```powershell
.\build\bin\DualAMDRec.exe --codec hevc --width 1280 --height 720 --fps 60 --qp 20 --preset quality --filter lanczos
```

### 1080p60 Maximum Editor Compatibility (H.264 / AVC, B-Frames Disabled for VCN 1.0)
```powershell
.\build\bin\DualAMDRec.exe --codec avc --fps 60 --qp 19 --preset balanced
```

### 1080p60 Fixed Target Bitrate (Peak-Constrained VBR + VBAQ Perceptual Allocation)
```powershell
.\build\bin\DualAMDRec.exe --codec hevc --fps 60 --bitrate 20000 --preset quality
```

### 1080p60 Direct MP4 (Instant Share / Edit — HEVC `hvc1` + 192 kbps AAC-LC)
```powershell
.\build\bin\DualAMDRec.exe --format mp4 --codec hevc --fps 60 --qp 20 --preset quality
# Or simply pass an .mp4 filename (auto-detects MP4):
.\build\bin\DualAMDRec.exe --codec avc --fps 60 --qp 19 -o gameplay.mp4
```

### Raw Elementary Video Stream Only (No Audio / No Container)
```powershell
.\build\bin\DualAMDRec.exe --raw-only --codec hevc --fps 60 --qp 20 -o capture.h265
```

## Controls & Live Telemetry

- **`F9` (Global Hotkey):** Toggle recording or live stream stop/start from inside any game. Each recording toggle writes a new timestamped `.mkv`/`.mp4` (or `_002`, `_003` suffix when `-o` is specified). Pass `--wait-hotkey` to launch idle until `F9` is pressed.
- **`F10` (Global Hotkey):** Toggle microphone **LIVE / MUTED** mid-game with a 10 ms clickless fade (also hot-enables mic mid-recording if you launched without `--mic` while desktop audio is active).
- **`Ctrl+C`:** Clean shutdown — stops capture, drains all frames through Vega 8 AMF until `AMF_EOF`, gracefully disconnects RTMP (if streaming), flushes the async disk writer, writes container index metadata, and closes the file.
- **Live Status (updated every 2 seconds):**
  ```text
  Cap FPS: 60.0 | Enc FPS: 60.0 | Dropped: 0 | Copy+Map: 0.40 ms | Output: 18.20 MB
  ```

## CLI Reference

| Flag | Default | Description |
|---|---|---|
| `--list-gpus` | off | Enumerate DXGI adapters, displays (active + max supported modes), and selected GPUs |
| `--list-audio` | off | Enumerate active Windows playback devices (Desktop / Game / Discord loopback) |
| `--list-mics` | off | Enumerate active Windows microphones (WASAPI capture endpoints) |
| `--list-presets` | off | Detect display & AMF encoder capabilities and list all supported presets for your monitor |
| `--menu`, `--interactive` | off | Open interactive preset selector (shows only resolutions supported by your display) |
| `--stream-menu` | off | Launch interactive YouTube Live streaming wizard (also launched by `Stream_YouTube.bat`) |
| `--preset-id <id>` | off | Select a named preset (`720p60`, `1080p30`, `1080p50`, `1080p50-vbr`, `1080p60`, `1080p60-vbr`, `1080p60-ultra`, `1440p30`, `1440p60`, `1440p60-cqp`, `4k30`, `4k60`) with display-support validation |
| `--probe` | off | Self-test encode GPU AMF HEVC & AVC caps, Init, ExtraData, and DX11 NV12 surfaces |
| `--capture-gpu <idx>` | auto (primary output) | Override capture DXGI adapter index |
| `--encode-gpu <idx>` | auto (Vega / 2nd AMD) | Override encode DXGI adapter index |
| `--codec <hevc\|avc>` | `hevc` | Hardware encoder (`av1` rejected; unsupported on VCN 1.0) |
| `--preset <speed\|balanced\|quality>` | `quality` | AMF quality/speed preset |
| `--fps <1..240>` | `60` | Rational waitable-timer + DWM PLL capture framerate |
| `--width <px>` / `--height <px>` | native | Output NV12 resolution (even integers; enables 1-pass GPU downscale) |
| `--filter <lanczos\|bilinear>` | `lanczos` | Downscale filter when output resolution differs from capture resolution |
| `--qp <0..51>` | `20` | Constant QP value (`I = qp-2`, `P = qp`; default rate control) |
| `--bitrate <kbps>` | off (CQP) | Switch to Peak-Constrained VBR (`peak = 1.5x target`, VBAQ enabled; or strict CBR with `--cbr`) |
| `--cbr` | off | Use strict Constant Bitrate (auto-enabled when streaming) |
| `--format <mkv\|mp4>` | `mkv` (auto from `-o .mp4`) | Container format: crash-safe `.mkv` (PCM audio) or universal 64-bit `.mp4` (`hvc1`/`avc1` + 192 kbps AAC-LC) |
| `-o, --output <path>` | timestamped `.mkv`/`.mp4` | Explicit output file path (ending in `.mp4` automatically selects MP4) |
| `--raw-only` | off | Write raw Annex-B `.h265`/`.h264` elementary stream without container or audio |
| `--no-audio` | off | Disable WASAPI desktop audio loopback |
| `--audio-device <idx>` | auto-follow Windows default | Pin playback device index from `--list-audio` |
| `--mic` | off | Enable lightweight WASAPI microphone capture & live mix (`F10` mute/unmute) |
| `--mic-muted` | off | Start microphone capture initialized in muted state (press `F10` to unmute live) |
| `--mic-device <idx>` | default Windows mic | Select microphone index from `--list-mics` (implies `--mic`) |
| `--mic-gain <dB>` | `0` | Microphone gain adjustment (`-24..+24` dB) |
| `--stream-url <url>` | off | RTMP/RTMPS ingest URL (e.g. `rtmp://a.rtmp.youtube.com/live2` or `rtmps://a.rtmps.youtube.com/live2`) |
| `--stream-key <key>` | `YOUTUBE_STREAM_KEY` env | Stream key (never printed or logged) |
| `--also-record` | off | Also save a local `.mkv`/`.mp4` copy simultaneously while streaming |
| `--no-cursor` | off | Hide GPU hardware mouse cursor overlay |
| `--no-dither` | off | Disable 4x4 ordered Bayer luma dithering |
| `--allow-upscale` | off | Allow recording above the active capture display resolution (blocked by default) |
| `--wait-hotkey` | off | Wait for `F9` before starting the first recording |
| `--duration <sec>` | `0` (manual) | Automatically stop and finalize after N seconds |

## Anti-Cheat & Crash Safety

- **Anti-Cheat Safe:** Uses only Windows Desktop Duplication (`IDXGIOutputDuplication`) and WASAPI loopback. No DLL injection, no graphics API hooks, no kernel drivers.
- **Crash & Disk-Full Safe:** Matroska `.mkv` files open with an unknown-size EBML `Segment`, write via a dedicated async disk thread with a 512 KiB stdio buffer, flush completed keyframe-aligned `Cluster`s directly to disk, cleanly finalize even when the console window's `X` button is clicked, and automatically finalize before the output drive drops below 250 MB free so the seek index is never lost.
- **Device-Switch & Resolution-Switch Resilient:** Automatically recovers from `DXGI_ERROR_ACCESS_LOST` (Alt-Tab / UAC / fullscreen transitions) and `AUDCLNT_E_DEVICE_INVALIDATED` (wireless headset sleep/disconnect or Windows audio output switch).
- **Universal Hardware Playback:** Stamps exact ITU-T HEVC levels (`Level 4.1` for 1080p60, `Level 4.0` for 720p60) and ITU-R BT.709 Type-0 left-sited 4:2:0 chroma so phones, tablets, TVs, VLC, MPV, and editors hardware-decode cleanly with zero chroma shift.
- **MKV vs MP4:** Choose **`.mkv`** (default) for long sessions where crash/power-cut resilience and lossless PCM audio matter most, or **`.mp4`** (`--format mp4` / `Record_*_MP4.bat` / `-o file.mp4`) for instant playback and drag-and-drop editing/sharing with zero remuxing. Both containers auto-finalize cleanly on `F9`, `Ctrl+C`, window `X`, and `< 250 MB` free disk space. (If you ever want to remux an existing `.mkv` to `.mp4` losslessly: `ffmpeg -i input.mkv -c:v copy -tag:v hvc1 -c:a aac -b:a 192k -movflags +faststart output.mp4`.)

## License

Released under the [MIT License](LICENSE). Third-party AMD AMF headers are fetched at build time from [GPUOpen-LibrariesAndSDKs/AMF](https://github.com/GPUOpen-LibrariesAndSDKs/AMF) under their respective MIT license.
