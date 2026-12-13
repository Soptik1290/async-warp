# AsyncWarp

**AsyncWarp** is an experimental, open-source Windows 11 **Asynchronous Camera Reprojection Overlay** built with **C++20, Direct3D 11, DXGI 1.3+, Win32, HLSL Shader Model 5.0**, and optional **ONNX Runtime + DirectML** (vendor-agnostic: runs on NVIDIA, AMD, and Intel GPUs with zero proprietary SDK dependencies).

Unlike frame interpolation (FrameGen / Optical Flow Frame Generation) which buffers frames and **adds** presentation latency, AsyncWarp captures any borderless or windowed game **externally without DLL injection or memory access**, samples high-frequency **Win32 Raw Input** mouse & WASD deltas on a `THREAD_PRIORITY_TIME_CRITICAL` thread, and continuously warps the freshest captured game frame onto a click-through full-screen overlay at your monitor's native refresh rate (**120–360+ Hz**) with sub-millisecond GPU overhead (`~0.02 ms` warp + `~0.03–0.05 ms` Pull-Push Inpainting).

---

## Highlights

- **Zero-Injection & Anti-Cheat-Safe:** Uses `Windows.Graphics.Capture` (`Direct3D11CaptureFramePool::CreateFreeThreaded`) + `SetWindowDisplayAffinity(..., WDA_EXCLUDEFROMCAPTURE)` to capture the game underneath cleanly with zero process injection or capture feedback loops.
- **True Click-Through Waitable Flip-Model Overlay:** `WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW` with `LWA_ALPHA` (255), `WM_MOUSEACTIVATE` focus guard, Per-Monitor DPI Awareness V2, exact client-rect border/titlebar cropping (`DWMWA_EXTENDED_FRAME_BOUNDS`), `DXGI_SWAP_EFFECT_FLIP_DISCARD`, `SetMaximumFrameLatency(1)`, and `SetGPUThreadPriority(7)`.
- **3 Motion Reprojection Modes:**
  1. `3DoF Pure Rotation + WASD History Guard` (zero distortion, adaptive history TTL during WASD)
  2. `3DoF + Dense Residual Flow` (3-level rotation-compensated HLSL motion pyramid + 7x7 confidence diffusion)
  3. `6DoF Async 2.5D AI Depth` (off-thread `Depth Anything V2 Small` via DirectML at **4.68–6.64 ms** + Huber-IRLS 3D translation solver + 10-step relief parallax-occlusion warp)
- **Self-Calibrating Sensitivity & Latency:** GPU 160x90 sparse block-matching (`OpticalFlow.hlsl` with Lowe's ratio test, MAD outlier rejection, and strafe/parallax guard) + 1D coarse-to-fine QPC `LatencyCalibrator` (`-20..+120 ms`).
- **Universal Translucent HUD Protection (No Manual Boxes):** Strictly automatic `HudMask.hlsl` detects opaque and 50%-alpha translucent HUD panels (crosshair, radar, HP/ammo bars, FPS badges), erases baked-in HUD ghosting before background warping, and pins static UI cleanly on top.
- **Reflex 2-Inspired Edge & Hole Reconstruction:** 6-frame 6DoF `HistoryRing.hlsl` paired with a 5-level GPU `InpaintPullPush.hlsl` mip-pyramid (`0.00%` black border pixels).

---

## Architecture Overview

```mermaid
flowchart LR
    subgraph Input["Raw Input Thread (TIME_CRITICAL)"]
        RI["Mouse + WASD Keyboard<br/>QPC Ring Buffer & Brake"]
    end

    subgraph Capture["Game-Rate Capture & Analysis (30-60+ Hz)"]
        WGC["WGC Free-Threaded<br/>ID3D11Texture2D Copy"] --> OF["OpticalFlow.hlsl<br/>Sens & Latency Calib"]
        WGC --> HM["HudMask.hlsl<br/>Opaque + Alpha Interior Fill"]
        WGC --> HR["HistoryRing.hlsl<br/>6-Slot 6DoF Ring Buffer"]
        WGC --> DRF["DenseResidualFlow.hlsl<br/>Rotation-Compensated Parallax"]
        DRF --> TE["TranslationEstimator<br/>Huber-IRLS 3D Solver"]
        WGC -.->|"Non-blocking 336x196"| AI["DepthEstimator (Worker)<br/>DirectML Depth Anything V2"]
        AI -.-> TE
    end

    subgraph Overlay["Overlay Render Loop (360 Hz MMCSS Games)"]
        WL["Waitable Flip-Model<br/>SetMaximumFrameLatency(1)"] --> LAT["Freshest Raw Input Delta<br/>+ Optional Late Latch"]
        LAT --> REP["Reproject.hlsl<br/>3DoF / DenseFlow / 2.5D Relief<br/>+ HUD Ghost Hole-Out"]
        REP --> PP["InpaintPullPush.hlsl<br/>5-Level Hole Fill"]
        PP --> PR["Present (VSync / Allow Tearing)<br/>WDA_EXCLUDEFROMCAPTURE"]
    end

    RI --> LAT
    RI --> OF
    HR --> REP
    HM --> REP
    DRF --> REP
    AI --> REP
    TE --> LAT
```

The 360 Hz render loop **never waits** for Optical Flow readbacks, Dense Residual Flow dispatches (run after `Present()`), or AI Depth inference (which runs asynchronously on a dedicated worker thread and publishes double-buffered `R16_FLOAT` depth maps lock-free).

---

## Reprojection Modes & Pipeline Passes

### Motion Reprojection Modes

| Mode | Algorithm | Per-Game-Frame Cost | Per-360Hz-Frame Cost | Best Use Case |
| :--- | :--- | :---: | :---: | :--- |
| **Mode 1: `3DoF Pure Rotation`** | Pinhole ray unproject → `R(Δyaw, Δpitch)` → reproject + WASD-adaptive 65 ms History Ring TTL | `~1.0–1.5 ms` (`OpticalFlow` + `HudMask` + `HistoryRing`) | `~0.06 ms` (`Reproject` + `PullPush`) | Cleanest rigid geometry, zero flow/depth edge artifacts, mouse-look dominated gameplay |
| **Mode 2: `3DoF + Dense Residual Flow`** | 3-level rotation-compensated HLSL luma pyramid + 7x7 confidence diffusion + WASD braking | `+0.12 ms` (`DenseResidualFlow.hlsl`) | `~0.066 ms` | Zero-AI-dependency translation extrapolation during steady strafing |
| **Mode 3: `6DoF Async 2.5D AI Depth`** | Off-thread DirectML `Depth Anything V2 Small` (`336x196`) + Huber-IRLS `(tx, ty, tz)` solver + 10-step near-to-far relief search + disocclusion hole routing | `+0.07 ms` GPU + `~6.64 ms` async DML worker | `~0.052 ms` | Best balance of 360 Hz mouse smoothness + near/far pillar parallax at 30 FPS |

### HLSL Shader Pipeline (`shaders/`)

- **`Reproject.hlsl`:** 3DoF perspective ray warp (plus 2D planar & raw pass-through toggles), Mode A dense-flow sampling (`smoothstep` confidence blend), Mode B 10-step relief intersection & trailing disocclusion detection, dilated HUD ghost rejection, 6-slot 6DoF History Ring lookup, `Catmull-Rom 5-Tap` vs `Bilinear` sampling, edge fill modes (`Black`, `ClampedEdge`, `SoftBlurStretch`, `DitheredBlend`, `PullPushInpaint`), zero-lag SDF crosshair, and 7 debug views.
- **`HudMask.hlsl`:** 1/2-res temporal persistence seeding (3-condition edge contrast + rotation threshold + static-vs-warped diff) followed by strided horizontal & vertical bounded enclosure scans (`radius = 92/72` half-res px, supporting wide bars like HP/armor and translucent alpha panels via temporal hysteresis) and 3x3 feathering.
- **`OpticalFlow.hlsl`:** 160x90 luma downscale + 12x6 sparse SAD block matching with variance gating, Lowe's ratio test (`0.80`) against periodic textures, MAD outlier rejection, and parallax/strafe divergence detection.
- **`DenseResidualFlow.hlsl`:** `CSWarpPrevRotation` → 3-level pyramid → coarse-to-fine matching → 7x7 spatial confidence diffusion → HUD masking → `16x9` grid readback + `336x196` BGRA depth input downscale.
- **`HistoryRing.hlsl` / `InpaintPullPush.hlsl`:** 6-frame `Texture2DArray` storing untouched real game frames + per-frame `(yaw, pitch, tx, ty, tz, flow)` metadata with configurable TTL, backed by a 5-level Pull-Push mip inpainting pass.

---

## Measured Performance & 3-Mode Benchmark

Measured on **NVIDIA GeForce RTX 4090** driving a **360 Hz (3440x1440)** display against `AsyncWarpTestScene.exe` (`30 FPS`, `1280x720`, FOV `90.0°`, `VSync`, `CatmullRom5Tap`, `PullPushInpaint`, `HudMask=ON`, `HistoryRing=ON`) across automated `SendInput` phases: smooth yaw sweeps (**Phase A**), fast flick reversals (**Phase B**), counter-strafe (`D`/left & `A`/right, **Phase C**), and pure WASD close-pillar movement + sudden release (**Phase D**):

| Metric | `Mode1_3DoF_WASDGuard` | `Mode2_DenseResidualFlow` | `Mode3_Async25D_AIDepth` |
| :--- | :---: | :---: | :---: |
| **Overlay Refresh (Avg / P01)** | `351.24 / 194.88 Hz` | `353.71 / 308.21 Hz` | **`354.87 / 312.63 Hz`** |
| **Input → Scanout Age (avg)** | `0.174 ms` | `0.179 ms` | **`0.163 ms`** |
| **GPU Warp + Pull-Push Inpaint** | **`0.0162 + 0.0440 ms`** | `0.0206 + 0.0453 ms` | `0.0197 + 0.0323 ms` |
| **GPU Dense Flow (per game frame)** | `—` | `0.1198 ms` | `0.0669 ms` |
| **DirectML AI Depth (async off-thread)** | `—` | `—` | **`6.64 ms`** (`4.68 ms` synthetic warm avg) |
| **Phase A Snap RMS (Smooth Yaw)** | `2.48 px` | `2.39 px` | **`2.36 px`** |
| **Calibrated `Deg/Count` (Truth `0.05000`)** | `0.04356` (`-12.88%`) | `0.03043` (`-39.14%`) | **`0.05119` (`+2.39%`)** |
| **Black Border Pixels %** | `0.00%` | `0.00%` | `0.00%` |

### DirectML Inference Optimization Notes
Initial dynamic-shape `model_fp16.onnx` runs took `~73.5 ms` live (`62.32 ms` synthetic warm avg) because ORT could not constant-fold DINOv2's bicubic positional-embedding `Resize` (`42.59 ms` on `CPUExecutionProvider` + `4.40 ms MemcpyToHost`). Binding static dimensions (`1x3x196x336`) via `AddFreeDimensionOverrideByName`, switching to standard-ops `depth_anything_v2_vits_dynamic.onnx` (`0` CPU fallback nodes, 100% DML-partitioned), and replacing `std::exp` in `ApplyBilateral3x3` cut inference latency to **`8.56 ms` cold / `4.68 ms` 10-run warm avg** (`6.64 ms` live in Sweep #2b).

---

## Building from Source

### Prerequisites
- **OS:** Windows 10 (2004+) or Windows 11
- **Toolchain:** Visual Studio 2022 / MSVC Build Tools (C++20, Windows SDK 10.0.20348+ / 10.0.26100+)
- **Build System:** CMake 3.24+ & Ninja (recommended)
- **Auto-Fetched Dependencies (CMake `FetchContent`):**
  - `Dear ImGui v1.91.8`
  - `Microsoft.ML.OnnxRuntime.DirectML 1.20.1` (when `ASYNCWARP_ENABLE_DEPTH_AI=ON`, default) + `C:\Windows\System32\DirectML.dll`

### Configure & Build (Release)

From an **x64 Native Tools Command Prompt** (or after calling `vcvars64.bat`):

```bat
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --clean-first
```

To build **without** ONNX Runtime / AI Depth (Mode 1 & Mode 2 only):

```bat
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DASYNCWARP_ENABLE_DEPTH_AI=OFF
cmake --build build --config Release --clean-first
```

> **Note:** On localized non-English MSVC installations (e.g. Czech `"Poznámka: Včetně souboru:"`), Ninja header dependency tracking may miss `.h` edits; pass `--clean-first` after header changes.

### Optional AI Depth Model Setup (For Mode 3)

Download **Depth Anything V2 Small (dynamic standard-ops ONNX)** into `models/` (~94.5 MB, git-ignored):

```powershell
New-Item -ItemType Directory -Force models | Out-Null
curl.exe -L -o models/depth_anything_v2_vits_dynamic.onnx "https://github.com/fabio-sim/Depth-Anything-ONNX/releases/latest/download/depth_anything_v2_vits_dynamic.onnx"
```

If no ONNX model is present in `models/`, AsyncWarp degrades gracefully with a clear UI status message while Mode 1 and Mode 2 continue operating normally.

---

## Quick Start & Hotkeys

1. Launch `.\build\AsyncWarpTestScene.exe` (defaults to **30 FPS** with textured grid room, pillars, orbiting cubes, translucent radar, HP/ARM bars, and FPS counter).
2. Launch `.\build\AsyncWarp.exe`.
3. Select **AsyncWarp Test Scene** in **Target Window** and click **Attach Overlay** (or press **`Alt+Shift+R`**).
4. Choose a **Quick Preset** (`Recommended (Balanced)`, `Ultra-Low Latency`, `Singleplayer Smooth`) or switch **Motion Reprojection** (`3DoF Pure Rotation`, `Dense Residual Flow`, `6DoF Async 2.5D AI Depth`) live while attached.
5. Click directly inside the test scene viewport to lock the mouse and pan/strafe smoothly at native 120–360+ Hz over the 30 FPS game.
6. Press **`Esc`** or **`Tab`** to unlock the cursor — AsyncWarp automatically transitions to **`[MENU PAUSED]`** pass-through; click back into the game at any time without detaching (OS-level `WS_EX_LAYERED` click-through passes clicks cleanly through the overlay).

### Global Hotkeys

| Hotkey | Action |
| :--- | :--- |
| **`Alt + Shift + R`** | Attach / Detach overlay to foreground or selected window |
| **`Alt + Shift + B`** | Toggle **A/B Split Screen** comparison (`Final Output` ↔ `A/B Split`) |
| **`Alt + Shift + U`** | Show / Hide / Focus the **AsyncWarp Control Panel** window |

Expand **Advanced & Diagnostics** in the Control Panel to inspect all **7 Debug Views** (`Final Output`, `A/B Split Screen`, `HUD Persistence Mask Heatmap`, `Optical Flow Vectors / Motion Grid`, `Background History Cache`, `Dense Residual Flow`, `Depth Map Heatmap`), switch `Sampling Filter` / `Present Mode` / `Timestamp Source`, toggle `Late Latching (JIT Scanout)` or `Forced Borderless Overscan`, and tune extrapolation/braking/disocclusion parameters live.

---

## CLI Reference & Automated Verification

`AsyncWarp.exe` provides built-in headless GPU tests, DirectML profiling, and automated desktop benchmarking:

```bat
:: 1. Run full 13-test GPU, shader, calibrator, HUD mask, 2.5D warp, and DirectML self-test suite
build\AsyncWarp.exe --self-test

:: 2. Profile DepthEstimator ONNX Runtime / DirectML execution node-by-node
build\AsyncWarp.exe --profile-depth --lock-dims --dims 336x196 --model models\depth_anything_v2_vits_dynamic.onnx

:: 3. Run live WGC + overlay smoke attach against an open window
build\AsyncWarp.exe --smoke-attach "AsyncWarp Test Scene" 3

:: 4. Run automated 3-mode SendInput sweep (Phases A-D) against AsyncWarpTestScene.exe
build\AsyncWarp.exe --sweep --sweep-dir bench_results\phase7
```

`--self-test` verifies:
- **Test 1–2b:** HLSL compilation & periodic-grid Optical Flow sensitivity stability (`0.30%` error).
- **Test 3, 3b, 8, 11:** Solid & `50%`-alpha translucent HUD interior confidence (`0.861 > 0.65`), zero flat-wall false positives (`0.000 < 0.05`), and HUD ghost eradication.
- **Test 4–7:** All 5 Edge Fill Modes & 7 Debug Views, JSON config round-trip, QPC Raw Input windowing, and `Catmull-Rom 5-Tap` 1:1 identity sharpness (`maxErr = 0/255`).
- **Test 9:** Automatic `LatencyCalibrator` convergence (`48.5 ms` and `72.0 ms`, `0.00 ms` error).
- **Test 10:** 6-frame History Ring + Pull-Push Inpainting (`0` black holes, `0.041 ms` Pull-Push).
- **Test 12:** Rotation-compensated `DenseResidualFlow` (`0.006 px` pillar error, `0.000 px` HUD flow, `0.166 ms` GPU, WASD release brake decay).
- **Test 13:** Huber-IRLS `TranslationEstimator` (`0.0000` error with 15% outliers), 2.5D relief warp (`0` black px), and real ONNX Runtime DirectML inference (`cold = 8.56 ms`, `warmAvg(10) = 4.68 ms`).

---

## Directory Structure

```text
AsyncWarp/
├── CMakeLists.txt
├── README.md
├── models/                         # Git-ignored ONNX depth weights (depth_anything_v2_vits_dynamic.onnx)
├── shaders/
│   ├── Reproject.hlsl              # Pass A: 3DoF / DenseFlow / 2.5D relief warp + HUD hole-out & composite
│   ├── OpticalFlow.hlsl            # Pass B: 160x90 luma downscale + sparse 12x6 calibration flow
│   ├── HudMask.hlsl                # Pass C: Persistence edge seed + strided translucent fill + feathering
│   ├── HistoryRing.hlsl            # Pass D: 6-frame 6DoF Texture2DArray ring slot writer
│   ├── HistoryCache.hlsl           # Legacy panorama cache shader
│   ├── InpaintPullPush.hlsl        # 5-level GPU Pull-Push hole inpainting pyramid
│   └── DenseResidualFlow.hlsl      # Rotation-compensated 3-level dense flow + 336x196 depth downscale
└── src/
    ├── main.cpp                    # App entry, --self-test (1-13), --profile-depth, --smoke-attach, --sweep
    ├── core/                       # Config JSON, QPC timer, hotkeys, logger, window enumerator
    ├── input/                      # RawInputManager (mouse + WASD keyboard), MenuDetector
    ├── capture/                    # WinRT Windows.Graphics.Capture CreateFreeThreaded manager
    ├── overlay/                    # Click-through WDA_EXCLUDEFROMCAPTURE Waitable SwapChain & OverscanManager
    ├── pipeline/                   # Dx11Device, ShaderManager, GpuProfiler, Calibrators, TranslationEstimator, Engine
    ├── depth/                      # Async ONNX Runtime + DirectML DepthEstimator worker
    ├── bench/                      # Automated SendInput Phase A-D sweep + backbuffer PNG & CSV/JSON exporter
    ├── ui/                         # Dear ImGui dark-themed Control Panel & live telemetry graphs
    └── test_app/                   # Standalone 30 FPS 3D synthetic test scene (AsyncWarpTestScene.exe)
```

---

## Known Limitations & Trade-Offs

- **Borderless / Windowed Only:** `Windows.Graphics.Capture` cannot capture legacy Exclusive Fullscreen (`FSE`) windows; target games must run in Borderless Windowed or Windowed mode.
- **Screen-Space Disocclusion Limits:** Without game-engine depth or motion vectors, occluded pixels revealed behind fast-moving foreground geometry during rapid counter-strafing must be reconstructed via Pull-Push Inpainting (showing minor silhouette seams in Mode 3) or dense 2D flow (showing minor wavy boundaries across periodic grids in Mode 2). Use **Mode 1 (`3DoF Pure Rotation`)** for zero geometric distortion on fast competitive mouse panning, or **Mode 3 (`6DoF Async 2.5D AI Depth`)** for smooth translational parallax in 30 FPS single-player titles.
- **`WDA_EXCLUDEFROMCAPTURE` & Screenshots:** Because the overlay excludes itself from desktop capture to prevent WGC feedback loops, standard desktop screenshots/OBS Display Capture show the unwarped underlying game. Inspect reprojected frames directly via **A/B Split (`Alt+Shift+B`)**, on monitor, or via the built-in backbuffer PNG dumps written by `--sweep`.
