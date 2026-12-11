# AsyncWarp

**AsyncWarp** is an experimental, open-source Windows 11 **Asynchronous Camera Reprojection Overlay** written in C++20, Direct3D 11, DXGI, Win32, and HLSL.

It captures any borderless or windowed game externally via **Windows.Graphics.Capture** (zero DLL injection, zero game memory reads/writes), samples high-frequency **Win32 Raw Input** mouse deltas on a `THREAD_PRIORITY_TIME_CRITICAL` thread, and continuously warps the latest captured frame at the monitor's native refresh rate (120–360+ Hz) onto a click-through `WDA_EXCLUDEFROMCAPTURE` Waitable Flip-Model overlay.

---

## Key Features & Pipeline

- **Zero-Injection Capture & Anti-Loop Overlay:**
  - `Direct3D11CaptureFramePool::CreateFreeThreaded` for zero-copy `ID3D11Texture2D` frame acquisition off the UI thread.
  - Click-through `WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW` overlay with `SetWindowDisplayAffinity(..., WDA_EXCLUDEFROMCAPTURE)` and `IDXGISwapChain2` Waitable Flip-Model (`FLIP_DISCARD` + `ALLOW_TEARING`, `SetMaximumFrameLatency(1)`).
  - Multi-GPU / iGPU adapter selection for cross-adapter offload.
  - MMCSS `"Games"` thread priority on the render loop.
- **High-Frequency Raw Input & Menu Auto-Pause:**
  - Dedicated `RIDEV_INPUTSINK` thread timestamping every relative mouse packet with `QueryPerformanceCounter`.
  - Reads the freshest delta immediately before `Draw` + `Present` with configurable capture-to-present latency compensation.
  - Automatic cursor/clip detection (`GetCursorInfo` + `GetClipCursor`) smoothly pauses warping when in menus or inventories.
- **4-Pass HLSL Compute & Pixel Pipeline (with Hot-Reload):**
  - **Pass A (`Reproject.hlsl`):** 3DoF perspective ray reprojection (unproject UV -> inverse yaw/pitch rotation -> reproject) with toggleable 2D planar comparison and zero-lag SDF overlay crosshair.
  - **Pass B (`OpticalFlow.hlsl`):** 160x90 luma downscale + 12x6 sparse coarse-to-fine block matching + MAD outlier rejection + robust EMA auto-calibration of `degrees_per_count`.
  - **Pass C (`HudMask.hlsl`):** 1/2-res temporal persistence HUD mask comparing static UV difference vs camera-warped difference, followed by 5x5 dilation + feathering to keep crosshairs/minimaps/health bars locked in place.
  - **Pass D (`HistoryCache.hlsl`):** Extended-FOV (`1.35x`) persistent background panorama cache + selectable Edge Fill Modes (`Black`, `Clamped Edge`, `Soft Blur Stretch`, `Dithered Blend`) + optional experimental Forced Borderless Overscan.
- **Built-in 30 FPS Synthetic Test Harness (`AsyncWarpTestScene.exe`):**
  - Standalone D3D11 first-person room with textured grid walls, pillars, orbiting cubes, static HUD (crosshair, radar, HP/armor bars, FPS badge), Raw Input mouse look, and configurable FPS cap (defaults to 30 FPS).

---

## Building (Windows 10 2004+ / Windows 11 + MSVC + CMake 3.24+)

```bat
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
```

Outputs in `build/`:
- `AsyncWarp.exe`
- `AsyncWarpTestScene.exe`
- `shaders/*.hlsl`

---

## Quick Start & Testing

1. Launch `AsyncWarpTestScene.exe` (defaults to **30 FPS**).
2. Launch `AsyncWarp.exe`.
3. Select **AsyncWarp Test Scene** in the dropdown and click **Attach Overlay** (or focus the test scene and press **`Alt+Shift+R`**).
4. Click inside the 3D test scene viewport to lock the cursor and pan the mouse smoothly at 120–360+ Hz while the underlying scene renders at 30 FPS (or 20 FPS).
5. Press **`Alt+Shift+B`** to toggle the **A/B Split Screen** comparison, or switch the **Debug View** dropdown to inspect the **HUD Persistence Mask Heatmap**, **Optical Flow Motion Grid**, and **Background History Cache**.
6. Press **`Esc`** or **`Tab`** in the test scene to unlock the cursor and observe AsyncWarp automatically switching to **Menu Paused**.

### Automated Verification Flags

```bat
:: Run automated GPU shader, optical flow calibration, HUD mask, and config tests
AsyncWarp.exe --self-test

:: Run end-to-end live WGC + overlay smoke test against a running window
AsyncWarp.exe --smoke-attach "AsyncWarp Test Scene" 3
```
