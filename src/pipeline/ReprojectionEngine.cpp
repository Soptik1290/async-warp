#include "pipeline/ReprojectionEngine.h"
#include "core/Logger.h"
#include "core/WindowEnumerator.h"

#include <avrt.h>
#include <objbase.h>
#include <algorithm>
#include <cmath>

namespace asyncwarp {

namespace {
constexpr float kDegToRad = 0.017453292519943295f;
constexpr float kRadToDeg = 57.29577951308232f;

RECT ComputeTargetOverlayRect(HWND targetHwnd, bool forceFullMonitor) {
    HMONITOR mon = MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);

    if (forceFullMonitor || WindowEnumerator::IsBorderlessFullscreen(targetHwnd)) {
        return mi.rcMonitor;
    }

    RECT clientScreen{};
    if (WindowEnumerator::GetWindowClientRectOnScreen(targetHwnd, clientScreen)) {
        return clientScreen;
    }
    return mi.rcMonitor;
}
} // namespace

ReprojectionEngine::ReprojectionEngine(RawInputManager& rawInput)
    : m_rawInput(rawInput) {
}

ReprojectionEngine::~ReprojectionEngine() {
    Detach();
}

bool ReprojectionEngine::Attach(HWND targetHwnd, const AsyncWarpConfig& cfg) {
    Detach();
    if (!targetHwnd || !IsWindow(targetHwnd)) {
        AW_LOG_ERROR("ReprojectionEngine::Attach: invalid target HWND");
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_cfgMutex);
        m_cfg = cfg;
    }

    m_targetHwnd.store(targetHwnd);
    m_running.store(true);
    m_thread = std::thread(&ReprojectionEngine::RenderThreadMain, this);
    return true;
}

void ReprojectionEngine::Detach() {
    m_running.store(false);
    if (m_thread.joinable()) {
        m_thread.join();
    }
    m_targetHwnd.store(nullptr);
    m_overlayHwnd.store(nullptr);

    std::lock_guard<std::mutex> lock(m_telemetryMutex);
    m_telemetry.status = EngineStatus::Detached;
    m_telemetry.statusDetail = "Detached";
    m_telemetry.capturedGameFps = 0.0f;
    m_telemetry.overlayRefreshFps = 0.0f;
}

void ReprojectionEngine::UpdateConfig(const AsyncWarpConfig& cfg) {
    std::lock_guard<std::mutex> lock(m_cfgMutex);
    m_cfg = cfg;
}

void ReprojectionEngine::ResetCalibration(float degPerCount) {
    m_resetCalibValue.store(degPerCount);
    m_resetCalibRequested.store(true);
}

void ReprojectionEngine::RequestForceShaderReload() {
    m_forceReloadRequested.store(true);
}

void ReprojectionEngine::RequestClearHudMask() {
    m_clearHudMaskRequested.store(true);
}

void ReprojectionEngine::RequestClearHistoryCache() {
    m_clearHistoryRequested.store(true);
}

TelemetrySnapshot ReprojectionEngine::GetTelemetry() const {
    std::lock_guard<std::mutex> lock(m_telemetryMutex);
    return m_telemetry;
}

void ReprojectionEngine::PaceTearingFrame(int64_t frameStartQpc, int targetFps) {
    if (targetFps <= 0) return;
    const double targetMs = 1000.0 / static_cast<double>(targetFps);
    const int64_t targetTicks = MsToQpc(targetMs);
    const int64_t deadline = frameStartQpc + targetTicks;

    for (;;) {
        const int64_t now = QpcNow();
        if (now >= deadline) break;
        const double remMs = QpcToMs(deadline - now);
        if (remMs > 2.0) {
            Sleep(1);
        } else {
            YieldProcessor();
        }
    }
}

void ReprojectionEngine::RenderThreadMain() {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    DWORD mmcssTaskIdx = 0;
    HANDLE mmcssHandle = AvSetMmThreadCharacteristicsW(L"Games", &mmcssTaskIdx);
    if (!mmcssHandle) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    }

    HWND targetHwnd = m_targetHwnd.load();
    AsyncWarpConfig cfg{};
    {
        std::lock_guard<std::mutex> lock(m_cfgMutex);
        cfg = m_cfg;
    }

    Dx11Device dx;
    ReprojectionPipeline pipeline;
    GpuProfiler profiler;
    OverlayWindow overlay;
    WgcCapture capture;
    OverscanManager overscan;
    MenuDetector menuDetector;
    SensitivityCalibrator calibrator;

    calibrator.Reset(cfg.degreesPerCount);
    menuDetector.Reset();

    auto publishError = [&](const std::string& msg) {
        AW_LOG_ERROR("%s", msg.c_str());
        std::lock_guard<std::mutex> lock(m_telemetryMutex);
        m_telemetry.status = EngineStatus::Error;
        m_telemetry.statusDetail = msg;
    };

    uint32_t currentAdapterIdx = cfg.adapterIndex;
    if (!dx.Initialize(currentAdapterIdx)) {
        publishError("Failed to initialize D3D11 device on selected adapter");
        if (mmcssHandle) AvRevertMmThreadCharacteristics(mmcssHandle);
        if (SUCCEEDED(coHr)) CoUninitialize();
        m_running.store(false);
        return;
    }

    if (!pipeline.Initialize(dx.Device())) {
        publishError("Failed to initialize ReprojectionPipeline shaders/resources");
        dx.Shutdown();
        if (mmcssHandle) AvRevertMmThreadCharacteristics(mmcssHandle);
        if (SUCCEEDED(coHr)) CoUninitialize();
        m_running.store(false);
        return;
    }

    profiler.Initialize(dx.Device());

    RECT initialRect = ComputeTargetOverlayRect(targetHwnd, cfg.forceFullMonitorOverlay);
    if (!overlay.Create(dx.Device(), dx.Factory(), dx.IsTearingSupported(), initialRect)) {
        publishError("Failed to create OverlayWindow / Waitable SwapChain");
        profiler.Shutdown();
        pipeline.Shutdown();
        dx.Shutdown();
        if (mmcssHandle) AvRevertMmThreadCharacteristics(mmcssHandle);
        if (SUCCEEDED(coHr)) CoUninitialize();
        m_running.store(false);
        return;
    }
    m_overlayHwnd.store(overlay.GetHwnd());

    if (!capture.Start(dx.Device(), targetHwnd)) {
        publishError("Failed to start WGC capture for target window");
        overlay.Destroy();
        m_overlayHwnd.store(nullptr);
        profiler.Shutdown();
        pipeline.Shutdown();
        dx.Shutdown();
        if (mmcssHandle) AvRevertMmThreadCharacteristics(mmcssHandle);
        if (SUCCEEDED(coHr)) CoUninitialize();
        m_running.store(false);
        return;
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> stagingCaptureTex;
    int64_t lastEffectiveFrameQpc = QpcNow();
    int64_t prevEffectiveFrameQpc = lastEffectiveFrameQpc;
    int64_t lastCaptureArrivalQpc = 0;

    int64_t lastLoopQpc = QpcNow();
    int64_t fpsWindowStartQpc = lastLoopQpc;
    uint32_t overlayFramesInWindow = 0;
    uint32_t capturedFramesInWindow = 0;
    float measuredOverlayFps = 0.0f;
    float measuredCapturedFps = 0.0f;

    RingHistory<120> fpsHist;
    RingHistory<120> gpuHist;
    bool prevHudMaskEnabled = cfg.hudMaskEnabled;
    bool prevHistoryCacheEnabled = cfg.historyCacheEnabled;

    while (m_running.load(std::memory_order_relaxed)) {
        if (!IsWindow(targetHwnd) || capture.IsTargetClosed()) {
            AW_LOG_INFO("Target window closed; detaching overlay.");
            break;
        }

        {
            std::lock_guard<std::mutex> lock(m_cfgMutex);
            cfg = m_cfg;
        }

        // Handle adapter switch cleanly on the fly
        if (cfg.adapterIndex != currentAdapterIdx) {
            AW_LOG_INFO("Switching D3D11 adapter %u -> %u", currentAdapterIdx, cfg.adapterIndex);
            capture.Stop();
            overlay.Destroy();
            m_overlayHwnd.store(nullptr);
            stagingCaptureTex.Reset();
            profiler.Shutdown();
            pipeline.Shutdown();
            dx.Shutdown();

            currentAdapterIdx = cfg.adapterIndex;
            if (!dx.Initialize(currentAdapterIdx) ||
                !pipeline.Initialize(dx.Device()) ||
                !overlay.Create(dx.Device(), dx.Factory(), dx.IsTearingSupported(),
                                ComputeTargetOverlayRect(targetHwnd, cfg.forceFullMonitorOverlay)) ||
                !capture.Start(dx.Device(), targetHwnd)) {
                publishError("Adapter switch failed");
                break;
            }
            profiler.Initialize(dx.Device());
            m_overlayHwnd.store(overlay.GetHwnd());
        }

        if (m_resetCalibRequested.exchange(false)) {
            calibrator.Reset(m_resetCalibValue.load());
        }
        if (m_forceReloadRequested.exchange(false)) {
            pipeline.ForceReloadShaders();
        }
        if (m_clearHudMaskRequested.exchange(false) || (cfg.hudMaskEnabled != prevHudMaskEnabled)) {
            pipeline.ClearHudMask(dx.Context());
            prevHudMaskEnabled = cfg.hudMaskEnabled;
        }
        if (m_clearHistoryRequested.exchange(false) || (cfg.historyCacheEnabled != prevHistoryCacheEnabled)) {
            pipeline.ClearHistoryCache(dx.Context());
            prevHistoryCacheEnabled = cfg.historyCacheEnabled;
        }
        pipeline.CheckHotReload();

        // Wait on Flip-Model SwapChain latency object before warping
        overlay.WaitForNextFrame(50);

        const int64_t loopStartQpc = QpcNow();
        const float dtSec = static_cast<float>(QpcToSec(loopStartQpc - lastLoopQpc));
        lastLoopQpc = loopStartQpc;

        // Overscan update & overlay bounds tracking
        const OverscanUVBounds uvBounds = overscan.Update(targetHwnd, cfg.overscanEnabled, cfg.overscanMarginPct);
        const RECT overlayRect = ComputeTargetOverlayRect(
            targetHwnd, cfg.forceFullMonitorOverlay || cfg.overscanEnabled);
        overlay.UpdateBounds(overlayRect);

        // Update calibrator manual sensitivity if auto-calibrate is disabled
        if (!cfg.autoCalibrateSensitivity) {
            calibrator.SetManualDegPerCount(cfg.degreesPerCount);
        }

        profiler.CollectAvailableResults(dx.Context());
        profiler.BeginFrame(dx.Context());

        // Check if a new game frame arrived from WGC
        CapturedFrameInfo capInfo{};
        if (capture.TryAcquireLatestFrame(dx.Device(), dx.Context(), stagingCaptureTex.GetAddressOf(), capInfo)) {
            ++capturedFramesInWindow;
            lastCaptureArrivalQpc = capInfo.arrivalQpc;

            const int64_t effectiveQpc = capInfo.arrivalQpc - MsToQpc(cfg.latencyCompensationMs);
            const MouseDelta betweenDelta = m_rawInput.QueryDeltaBetween(lastEffectiveFrameQpc, effectiveQpc);
            prevEffectiveFrameQpc = lastEffectiveFrameQpc;
            lastEffectiveFrameQpc = effectiveQpc;

            const float activeDegPerCount = cfg.autoCalibrateSensitivity
                ? calibrator.Report().degreesPerCount
                : cfg.degreesPerCount;

            pipeline.ProcessNewGameFrame(
                dx.Context(),
                stagingCaptureTex.Get(),
                betweenDelta.dx,
                betweenDelta.dy,
                cfg,
                uvBounds,
                activeDegPerCount,
                &profiler);
        }

        // Non-blocking calibration readback
        pipeline.PollOpticalFlowCalibration(dx.Context(), calibrator, cfg);

        // Update menu/cursor pause state
        const MenuState menuState = menuDetector.Update(
            targetHwnd,
            cfg.menuPauseMode,
            cfg.keepActiveWhenUnfocused,
            dtSec);

        // Read freshest accumulated Raw Input mouse delta right before warping!
        // Re-evaluate latencyCompensationMs live every frame from lastCaptureArrivalQpc.
        const int64_t liveEffectiveFrameQpc = (lastCaptureArrivalQpc > 0)
            ? (lastCaptureArrivalQpc - MsToQpc(cfg.latencyCompensationMs))
            : lastEffectiveFrameQpc;
        const int64_t preWarpQpc = QpcNow();
        const MouseDelta freshDelta = m_rawInput.QueryDeltaSince(liveEffectiveFrameQpc);

        const float activeDegPerCount = cfg.autoCalibrateSensitivity
            ? calibrator.Report().degreesPerCount
            : cfg.degreesPerCount;
        const float maxWarpRad = cfg.maxWarpDeg * kDegToRad;

        float rawYawRad = static_cast<float>(freshDelta.dx) * activeDegPerCount * kDegToRad;
        float rawPitchRad = (cfg.invertY ? static_cast<float>(freshDelta.dy) : static_cast<float>(-freshDelta.dy))
                          * activeDegPerCount * kDegToRad;

        // Clamp maximum angular displacement & apply smooth menu blend
        rawYawRad = std::clamp(rawYawRad, -maxWarpRad, maxWarpRad) * menuState.warpBlend;
        rawPitchRad = std::clamp(rawPitchRad, -maxWarpRad, maxWarpRad) * menuState.warpBlend;

        // Pass A: Reproject & Present
        pipeline.RenderReprojected(
            dx.Context(),
            overlay.GetBackBufferRTV(),
            overlay.Width(),
            overlay.Height(),
            rawYawRad,
            rawPitchRad,
            cfg,
            uvBounds,
            &profiler);

        profiler.EndFrame(dx.Context());

        const bool useTearing = (cfg.presentMode == PresentMode::AllowTearing) && dx.IsTearingSupported();
        if (!overlay.Present(useTearing)) {
            publishError("SwapChain Present failed (device reset/lost)");
            break;
        }

        if (useTearing) {
            PaceTearingFrame(loopStartQpc, cfg.tearingTargetFps);
        }

        ++overlayFramesInWindow;
        const int64_t postPresentQpc = QpcNow();
        const double windowSec = QpcToSec(postPresentQpc - fpsWindowStartQpc);
        if (windowSec >= 0.35) {
            measuredOverlayFps = static_cast<float>(static_cast<double>(overlayFramesInWindow) / windowSec);
            measuredCapturedFps = static_cast<float>(static_cast<double>(capturedFramesInWindow) / windowSec);
            overlayFramesInWindow = 0;
            capturedFramesInWindow = 0;
            fpsWindowStartQpc = postPresentQpc;

            fpsHist.Push(measuredOverlayFps);
            gpuHist.Push(profiler.LatestTimings().totalWarpPassMs);
        }

        // Publish telemetry snapshot
        {
            std::lock_guard<std::mutex> lock(m_telemetryMutex);
            m_telemetry.status = menuState.pausedForMenu ? EngineStatus::MenuPaused : EngineStatus::Active;
            m_telemetry.statusDetail = menuState.pausedForMenu ? "Menu Paused" : "Active";
            m_telemetry.activeAdapterName = dx.AdapterName();
            m_telemetry.activeAdapterIndex = dx.AdapterIndex();
            m_telemetry.capturedGameFps = measuredCapturedFps;
            m_telemetry.overlayRefreshFps = measuredOverlayFps;
            m_telemetry.gpuTimings = profiler.LatestTimings();

            // Input-to-Warp latency: time from reading freshest mouse input to Present return + GPU warp time
            const float cpuDispatchToPresentMs = static_cast<float>(QpcToMs(postPresentQpc - preWarpQpc));
            m_telemetry.estimatedInputToWarpLatencyMs = cpuDispatchToPresentMs + profiler.LatestTimings().totalWarpPassMs;

            m_telemetry.currentDeltaX = freshDelta.dx;
            m_telemetry.currentDeltaY = freshDelta.dy;
            m_telemetry.currentWarpYawDeg = rawYawRad * kRadToDeg;
            m_telemetry.currentWarpPitchDeg = rawPitchRad * kRadToDeg;
            m_telemetry.warpBlend = menuState.warpBlend;
            m_telemetry.calibration = calibrator.Report();
            m_telemetry.menuState = menuState;
            m_telemetry.captureWidth = capInfo.width > 0 ? capInfo.width : m_telemetry.captureWidth;
            m_telemetry.captureHeight = capInfo.height > 0 ? capInfo.height : m_telemetry.captureHeight;
            m_telemetry.shaderReloadCount = pipeline.ShaderReloadCount();
            m_telemetry.lastShaderError = pipeline.LastShaderError();
            fpsHist.CopyOrdered(m_telemetry.overlayFpsHistory);
            gpuHist.CopyOrdered(m_telemetry.gpuWarpMsHistory);
        }
    }

    // Guaranteed cleanup in reverse order; always restore overscan window rect!
    overscan.Restore();
    capture.Stop();
    overlay.Destroy();
    m_overlayHwnd.store(nullptr);
    stagingCaptureTex.Reset();
    profiler.Shutdown();
    pipeline.Shutdown();
    dx.Shutdown();

    if (mmcssHandle) AvRevertMmThreadCharacteristics(mmcssHandle);
    if (SUCCEEDED(coHr)) CoUninitialize();
    m_running.store(false);
}

} // namespace asyncwarp
