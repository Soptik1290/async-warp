#include "pipeline/ReprojectionEngine.h"
#include "core/Logger.h"
#include "core/WindowEnumerator.h"

#include <avrt.h>
#include <dwmapi.h>
#include <objbase.h>
#include <wincodec.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <numeric>

namespace asyncwarp {

namespace {
constexpr float kDegToRad = 0.017453292519943295f;
constexpr float kRadToDeg = 57.29577951308232f;

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

void WaitUntilQpc(HANDLE hiResTimer, int64_t targetQpc) {
    for (;;) {
        const int64_t now = QpcNow();
        if (now >= targetQpc) break;
        const double remMs = QpcToMs(targetQpc - now);
        if (hiResTimer && remMs > 1.2) {
            const double sleepMs = remMs - 0.8;
            LARGE_INTEGER li{};
            li.QuadPart = -static_cast<LONGLONG>(sleepMs * 10000.0);
            if (SetWaitableTimer(hiResTimer, &li, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(hiResTimer, 20);
                continue;
            }
        }
        YieldProcessor();
    }
}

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

bool SaveBackbufferPngAndMeasureBorder(
    ID3D11Device* device,
    ID3D11DeviceContext* ctx,
    ID3D11Texture2D* backBuffer,
    const std::string& pngPath,
    float& outBlackBorderPct) {

    outBlackBorderPct = 0.0f;
    if (!device || !ctx || !backBuffer || pngPath.empty()) return false;

    D3D11_TEXTURE2D_DESC desc{};
    backBuffer->GetDesc(&desc);
    if (desc.Width == 0 || desc.Height == 0) return false;

    D3D11_TEXTURE2D_DESC stgDesc = desc;
    stgDesc.Usage = D3D11_USAGE_STAGING;
    stgDesc.BindFlags = 0;
    stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stgDesc.MiscFlags = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&stgDesc, nullptr, &staging))) {
        return false;
    }

    ctx->CopyResource(staging.Get(), backBuffer);
    ctx->Flush();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return false;
    }

    const uint32_t w = desc.Width;
    const uint32_t h = desc.Height;
    const uint32_t bx = (std::max)(1u, static_cast<uint32_t>(static_cast<float>(w) * 0.08f));
    const uint32_t by = (std::max)(1u, static_cast<uint32_t>(static_cast<float>(h) * 0.08f));

    uint64_t borderTotal = 0;
    uint64_t borderBlack = 0;
    std::vector<uint8_t> opaqueBgra(static_cast<size_t>(w) * h * 4u);

    for (uint32_t y = 0; y < h; ++y) {
        const auto* srcRow = reinterpret_cast<const uint32_t*>(
            static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch);
        auto* dstRow = reinterpret_cast<uint32_t*>(opaqueBgra.data() + static_cast<size_t>(y) * w * 4u);
        const bool isBorderRow = (y < by || y >= h - by);

        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t px = srcRow[x];
            dstRow[x] = px | 0xFF000000u;
            if (isBorderRow || x < bx || x >= w - bx) {
                ++borderTotal;
                if ((px & 0x00FFFFFFu) == 0u) {
                    ++borderBlack;
                }
            }
        }
    }
    ctx->Unmap(staging.Get(), 0);

    outBlackBorderPct = (borderTotal > 0)
        ? (100.0f * static_cast<float>(borderBlack) / static_cast<float>(borderTotal))
        : 0.0f;

    std::error_code ec;
    const std::filesystem::path fsPath(pngPath);
    if (fsPath.has_parent_path()) {
        std::filesystem::create_directories(fsPath.parent_path(), ec);
    }

    Microsoft::WRL::ComPtr<IWICImagingFactory> wicFactory;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&wicFactory));
    if (FAILED(hr) || !wicFactory) return false;

    Microsoft::WRL::ComPtr<IWICStream> stream;
    hr = wicFactory->CreateStream(&stream);
    if (FAILED(hr)) return false;

    hr = stream->InitializeFromFilename(fsPath.wstring().c_str(), GENERIC_WRITE);
    if (FAILED(hr)) return false;

    Microsoft::WRL::ComPtr<IWICBitmapEncoder> encoder;
    hr = wicFactory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (FAILED(hr)) return false;

    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return false;

    Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame;
    hr = encoder->CreateNewFrame(&frame, nullptr);
    if (FAILED(hr)) return false;

    hr = frame->Initialize(nullptr);
    if (FAILED(hr)) return false;

    hr = frame->SetSize(w, h);
    if (FAILED(hr)) return false;

    WICPixelFormatGUID pixFmt = GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&pixFmt);
    if (FAILED(hr)) return false;

    hr = frame->WritePixels(h, w * 4u, static_cast<UINT>(opaqueBgra.size()), opaqueBgra.data());
    if (FAILED(hr)) return false;

    hr = frame->Commit();
    if (FAILED(hr)) return false;

    hr = encoder->Commit();
    return SUCCEEDED(hr);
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

void ReprojectionEngine::ResetLatencyCalibration(float latencyMs) {
    m_resetLatencyValue.store(latencyMs);
    m_resetLatencyRequested.store(true);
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

void ReprojectionEngine::BeginBenchWindow() {
    std::lock_guard<std::mutex> lock(m_benchMutex);
    m_benchDtMs.clear();
    m_benchDtMs.reserve(2048);
    m_benchScanoutAgeSum = 0.0;
    m_benchLatchDelaySum = 0.0;
    m_benchGpuWarpSum = 0.0;
    m_benchGpuInpaintSum = 0.0;
    m_benchGpuFlowSum = 0.0;
    m_benchGpuDenseFlowSum = 0.0;
    m_benchGpuLatewarpSum = 0.0;
    m_benchDepthInferSum = 0.0;
    m_benchCount = 0;
    m_benchLastFrameQpc = 0;
    m_hasDumpStats = false;
    m_lastDumpBlackBorderPct = 0.0f;
    m_benchActive.store(true);
}

BenchFrameStats ReprojectionEngine::EndBenchWindow() {
    m_benchActive.store(false);
    BenchFrameStats out{};

    std::lock_guard<std::mutex> lock(m_benchMutex);
    out.blackBorderPct = m_lastDumpBlackBorderPct;
    out.sampleCount = m_benchCount;

    if (!m_benchDtMs.empty()) {
        const double totalMs = std::accumulate(m_benchDtMs.begin(), m_benchDtMs.end(), 0.0);
        const double meanDt = totalMs / static_cast<double>(m_benchDtMs.size());
        out.overlayHzAvg = (meanDt > 0.01) ? static_cast<float>(1000.0 / meanDt) : 0.0f;

        std::vector<float> sorted = m_benchDtMs;
        std::sort(sorted.begin(), sorted.end());
        const size_t p99Idx = (std::min)(sorted.size() - 1, static_cast<size_t>(static_cast<double>(sorted.size()) * 0.99));
        out.frameTimeP99Ms = sorted[p99Idx];
        out.overlayHzP01 = (out.frameTimeP99Ms > 0.01f) ? (1000.0f / out.frameTimeP99Ms) : 0.0f;
    }

    if (m_benchCount > 0) {
        const double inv = 1.0 / static_cast<double>(m_benchCount);
        out.inputToScanoutAgeAvgMs = static_cast<float>(m_benchScanoutAgeSum * inv);
        out.lateLatchDelayAvgMs = static_cast<float>(m_benchLatchDelaySum * inv);
        out.gpuWarpAvgMs = static_cast<float>(m_benchGpuWarpSum * inv);
        out.gpuInpaintAvgMs = static_cast<float>(m_benchGpuInpaintSum * inv);
        out.gpuFlowAvgMs = static_cast<float>(m_benchGpuFlowSum * inv);
        out.gpuDenseFlowAvgMs = static_cast<float>(m_benchGpuDenseFlowSum * inv);
        out.gpuLatewarpAvgMs = static_cast<float>(m_benchGpuLatewarpSum * inv);
        out.depthInferAvgMs = static_cast<float>(m_benchDepthInferSum * inv);
    }
    return out;
}

void ReprojectionEngine::RequestBackbufferDump(const std::string& pngPath) {
    std::lock_guard<std::mutex> lock(m_benchMutex);
    m_pendingDumpPath = pngPath;
}

bool ReprojectionEngine::ConsumeBackbufferDumpStats(float& outBlackBorderPct) {
    std::lock_guard<std::mutex> lock(m_benchMutex);
    if (!m_hasDumpStats) return false;
    outBlackBorderPct = m_lastDumpBlackBorderPct;
    m_hasDumpStats = false;
    return true;
}

void ReprojectionEngine::PaceTearingFrame(HANDLE hiResTimer, int64_t frameStartQpc, int targetFps) {
    if (targetFps <= 0) return;
    const double targetMs = 1000.0 / static_cast<double>(targetFps);
    const int64_t targetTicks = MsToQpc(targetMs);
    WaitUntilQpc(hiResTimer, frameStartQpc + targetTicks);
}

void ReprojectionEngine::RenderThreadMain() {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    HANDLE hiResTimer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!hiResTimer) {
        hiResTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }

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
    LatencyCalibrator latencyCalibrator;
    TranslationEstimator translationEstimator;
    DepthEstimator depthEstimator;

    calibrator.Reset(cfg.degreesPerCount);
    latencyCalibrator.Reset(cfg.latencyCompensationMs);
    translationEstimator.Reset();
    menuDetector.Reset();

    bool depthInitAttempted = false;
    std::vector<uint16_t> latestDepthR16;
    std::vector<float> latestDepthFloat;
    uint32_t latestDepthW = 0;
    uint32_t latestDepthH = 0;
    float latestDepthInferMs = 0.0f;

    auto publishError = [&](const std::string& msg) {
        AW_LOG_ERROR("%s", msg.c_str());
        std::lock_guard<std::mutex> lock(m_telemetryMutex);
        m_telemetry.status = EngineStatus::Error;
        m_telemetry.statusDetail = msg;
    };

    uint32_t currentAdapterIdx = cfg.adapterIndex;
        if (!dx.Initialize(currentAdapterIdx)) {
        publishError("Failed to initialize D3D11 device on selected adapter");
        if (hiResTimer) CloseHandle(hiResTimer);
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
    int64_t lastCaptureBaseQpc = 0;
    int64_t prevCaptureBaseQpc = 0;
    bool lastUsedSysRelTime = false;

    double avgFrameIntervalMs = 33.33;
    float measuredJitterMs = 0.0f;
    float residualRateUvPerSecX = 0.0f;
    float residualRateUvPerSecY = 0.0f;
    float measuredLateLatchDelayMs = 0.0f;
    int64_t predictedScanoutQpc = 0;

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
            depthEstimator.Shutdown();
            depthInitAttempted = false;
            latestDepthFloat.clear();
            latestDepthW = 0;
            latestDepthH = 0;
            translationEstimator.Reset();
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
        if (m_resetLatencyRequested.exchange(false)) {
            latencyCalibrator.Reset(m_resetLatencyValue.load());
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

        const bool usesAiDepth = (cfg.motionMode == MotionReprojectionMode::Async25DDepth) ||
                                 (cfg.motionMode == MotionReprojectionMode::NvidiaLatewarp);
        if (usesAiDepth && !depthInitAttempted) {
            depthInitAttempted = true;
            depthEstimator.Initialize(currentAdapterIdx);
        }

        // Wait on Flip-Model SwapChain latency object before warping
        overlay.WaitForNextFrame(50);

        // Late Latching (JIT Scanout Pacing): wait until shortly before next VBlank scanout
        // using the target monitor's actual refresh rate (never stalling on a 60 Hz DWM secondary period).
        measuredLateLatchDelayMs = 0.0f;
        predictedScanoutQpc = 0;
        if (cfg.lateLatchingEnabled && cfg.presentMode == PresentMode::VSyncMonitorRefresh) {
            int64_t monitorPeriod = 0;
            HMONITOR mon = MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(mon, &mi)) {
                DEVMODEW dm{};
                dm.dmSize = sizeof(dm);
                if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
                    dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 1000) {
                    monitorPeriod = QpcFrequency() / static_cast<int64_t>(dm.dmDisplayFrequency);
                }
            }

            DWM_TIMING_INFO dti{};
            dti.cbSize = sizeof(dti);
            if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &dti)) &&
                dti.qpcVBlank > 0 && dti.qpcRefreshPeriod > 0) {
                const int64_t nowQpc = QpcNow();
                int64_t period = static_cast<int64_t>(dti.qpcRefreshPeriod);
                if (monitorPeriod > 0 && period > static_cast<int64_t>(static_cast<double>(monitorPeriod) * 1.15)) {
                    period = monitorPeriod;
                }
                int64_t nextVb = static_cast<int64_t>(dti.qpcVBlank);
                if (nextVb <= nowQpc) {
                    const int64_t steps = (nowQpc - nextVb) / period + 1;
                    nextVb += steps * period;
                }
                predictedScanoutQpc = nextVb;
                const int64_t safetyTicks = MsToQpc(static_cast<double>(std::clamp(cfg.scanoutSafetyMarginMs, 0.1f, 2.5f)));
                const int64_t targetDispatch = nextVb - safetyTicks;
                if (targetDispatch > nowQpc && (targetDispatch - nowQpc) < period) {
                    const int64_t latchWaitStart = nowQpc;
                    WaitUntilQpc(hiResTimer, targetDispatch);
                    measuredLateLatchDelayMs = static_cast<float>(QpcToMs(QpcNow() - latchWaitStart));
                }
            }
        }

        const int64_t loopStartQpc = QpcNow();
        const float dtSec = static_cast<float>(QpcToSec(loopStartQpc - lastLoopQpc));
        lastLoopQpc = loopStartQpc;

        // Update menu/cursor pause state upfront so calibration & HUD learning respect paused state
        const MenuState menuState = menuDetector.Update(
            targetHwnd,
            cfg.menuPauseMode,
            cfg.keepActiveWhenUnfocused,
            dtSec);

        // Overscan update & overlay bounds tracking
        const OverscanUVBounds uvBounds = overscan.Update(targetHwnd, cfg.overscanEnabled, cfg.overscanMarginPct);
        const RECT overlayRect = ComputeTargetOverlayRect(
            targetHwnd, cfg.forceFullMonitorOverlay || cfg.overscanEnabled);
        overlay.UpdateBounds(overlayRect);

        if (!cfg.autoCalibrateSensitivity) {
            calibrator.SetManualDegPerCount(cfg.degreesPerCount);
        }
        if (!cfg.autoCalibrateLatency) {
            latencyCalibrator.SetManualLatencyMs(cfg.latencyCompensationMs);
        }

        const float activeLatencyMs = cfg.autoCalibrateLatency
            ? latencyCalibrator.Report().autoLatencyMs
            : cfg.latencyCompensationMs;

        profiler.CollectAvailableResults(dx.Context());
        profiler.BeginFrame(dx.Context());

        // Check if a new game frame arrived from WGC
        CapturedFrameInfo capInfo{};
        bool acquiredNewFrame = false;
        float newFrameDeltaYaw = 0.0f;
        float newFrameDeltaPitch = 0.0f;
        int64_t newFramePrevQpc = 0;
        int64_t newFrameCurrQpc = 0;
        float newFrameDtSec = 0.033f;

        if (capture.TryAcquireLatestFrame(dx.Device(), dx.Context(), stagingCaptureTex.GetAddressOf(), capInfo)) {
            ++capturedFramesInWindow;

            const bool useSysRel = (cfg.timestampSource == TimestampSource::WgcSystemRelativeTime) &&
                                   capInfo.usedSystemRelativeTime;
            const int64_t baseQpc = useSysRel ? capInfo.systemRelativeQpc : capInfo.arrivalQpc;
            lastUsedSysRelTime = useSysRel;

            float frameDtSec = 0.033f;
            if (lastCaptureBaseQpc > 0 && baseQpc > lastCaptureBaseQpc) {
                const double intervalMs = QpcToMs(baseQpc - lastCaptureBaseQpc);
                if (intervalMs > 1.0 && intervalMs < 250.0) {
                    const double devMs = std::abs(intervalMs - avgFrameIntervalMs);
                    avgFrameIntervalMs = avgFrameIntervalMs * 0.90 + intervalMs * 0.10;
                    measuredJitterMs = static_cast<float>(measuredJitterMs * 0.85 + devMs * 0.15);
                    frameDtSec = static_cast<float>(intervalMs * 0.001);
                }
            }
            prevCaptureBaseQpc = lastCaptureBaseQpc;
            lastCaptureBaseQpc = baseQpc;

            const int64_t latencyTicks = MsToQpc(static_cast<double>(activeLatencyMs));
            const MouseDelta betweenDelta = (prevCaptureBaseQpc > 0)
                ? m_rawInput.QueryDeltaBetween(prevCaptureBaseQpc - latencyTicks, baseQpc - latencyTicks)
                : MouseDelta{};

            const float activeDegPerCount = cfg.autoCalibrateSensitivity
                ? calibrator.Report().degreesPerCount
                : cfg.degreesPerCount;

            const bool freezeHudLearning = menuState.pausedForMenu || calibrator.Report().highParallaxStrafe;

            pipeline.ProcessNewGameFrame(
                dx.Context(),
                stagingCaptureTex.Get(),
                betweenDelta.dx,
                betweenDelta.dy,
                prevCaptureBaseQpc,
                baseQpc,
                frameDtSec,
                cfg,
                uvBounds,
                activeDegPerCount,
                &profiler,
                menuState.pausedForMenu,
                freezeHudLearning);

            acquiredNewFrame = true;
            newFrameDeltaYaw = static_cast<float>(betweenDelta.dx) * activeDegPerCount * kDegToRad;
            newFrameDeltaPitch = (cfg.invertY ? static_cast<float>(betweenDelta.dy) : static_cast<float>(-betweenDelta.dy))
                                 * activeDegPerCount * kDegToRad;
            newFramePrevQpc = prevCaptureBaseQpc;
            newFrameCurrQpc = baseQpc;
            newFrameDtSec = frameDtSec;
        }

        // Non-blocking poll for async DepthEstimator completion + pending downscaled RGB submit
        if ((cfg.motionMode == MotionReprojectionMode::Async25DDepth ||
             cfg.motionMode == MotionReprojectionMode::NvidiaLatewarp) && depthEstimator.IsReady()) {
            pipeline.TrySubmitDepthFrameNonBlocking(dx.Context(), depthEstimator);
            uint32_t dW = 0, dH = 0;
            float dMs = 0.0f;
            if (depthEstimator.TryConsumeLatestDepth(latestDepthR16, latestDepthFloat, dW, dH, dMs)) {
                pipeline.UploadDepthMapR16F(dx.Context(), latestDepthR16.data(), dW, dH);
                latestDepthW = dW;
                latestDepthH = dH;
                latestDepthInferMs = dMs;
            }
        }

        // Non-blocking poll for DenseResidualFlow 16x9 Grid -> TranslationEstimator + 6DoF History Ring
        {
            std::array<DenseFlowGridSample, ReprojectionPipeline::kDenseGridCount> gridSamples{};
            int64_t gPrevQpc = 0, gCurrQpc = 0;
            float gDtSec = 0.033f;
            bool gMenuPaused = false;
            if (pipeline.PollDenseFlowGrid(dx.Context(), gridSamples, gPrevQpc, gCurrQpc, gDtSec, gMenuPaused)) {
                translationEstimator.UpdateFromFrameFlow(
                    gridSamples.data(),
                    gridSamples.size(),
                    latestDepthFloat,
                    latestDepthW,
                    latestDepthH,
                    gDtSec,
                    gMenuPaused || menuState.pausedForMenu);

                // Compute weighted mean residual flow UV to accumulate into 6DoF History Ring slots
                double sumFx = 0.0, sumFy = 0.0, sumW = 0.0;
                for (const auto& s : gridSamples) {
                    if (s.confidence >= 0.25f) {
                        sumFx += static_cast<double>(s.flowUvX) * s.confidence;
                        sumFy += static_cast<double>(s.flowUvY) * s.confidence;
                        sumW += s.confidence;
                    }
                }
                const float medFlowX = (sumW > 0.1) ? static_cast<float>(sumFx / sumW) : 0.0f;
                const float medFlowY = (sumW > 0.1) ? static_cast<float>(sumFy / sumW) : 0.0f;
                pipeline.NotifyHistoryStepTranslation(translationEstimator.LastFrameTranslation(), medFlowX, medFlowY);
            }
        }

        // Non-blocking calibration readback -> runs ONLY when GPU OpticalFlow actually finished
        CompletedFlowSample completedFlow{};
        if (pipeline.PollOpticalFlowCalibration(
                dx.Context(), calibrator, cfg, &completedFlow, &m_rawInput, activeLatencyMs)) {
            const float activeDegPerCount = cfg.autoCalibrateSensitivity
                ? completedFlow.calibration.degreesPerCount
                : cfg.degreesPerCount;

            const bool unsaturatedFlow =
                !completedFlow.wasMenuPaused &&
                !menuState.pausedForMenu &&
                completedFlow.calibration.inlierBlockCount >= 10 &&
                std::abs(completedFlow.calibration.lastMeasuredDispPxX) <= 20.0f &&
                std::abs(completedFlow.calibration.lastMeasuredDispPxY) <= 13.0f &&
                std::abs(completedFlow.calibration.measuredYawDeg) <= 15.0f;

            if (unsaturatedFlow) {
                latencyCalibrator.ProcessObservation(
                    m_rawInput,
                    completedFlow.prevBaseQpc,
                    completedFlow.currBaseQpc,
                    completedFlow.calibration.measuredYawDeg,
                    completedFlow.calibration.measuredPitchDeg,
                    activeDegPerCount,
                    cfg.horizontalFovDeg,
                    overlay.Width(),
                    completedFlow.calibration.highParallaxStrafe,
                    cfg.autoCalibrateLatency,
                    cfg.freezeLatencyCalibration);
            }

            // Optional residual translational strafe rate (flow minus mouse-predicted rotation)
            if (cfg.strafeCompEnabled && !completedFlow.wasMenuPaused &&
                completedFlow.calibration.inlierBlockCount >= 10 &&
                completedFlow.frameDtSec > 0.002f) {
                const float tanHalfFovX = (std::max)(std::tan(0.5f * cfg.horizontalFovDeg * kDegToRad), 0.1f);
                const float aspect = static_cast<float>((std::max)(1u, overlay.Width())) /
                                     static_cast<float>((std::max)(1u, overlay.Height()));
                const float tanHalfFovY = tanHalfFovX / (std::max)(aspect, 0.25f);
                const int64_t latTicks = MsToQpc(static_cast<double>(activeLatencyMs));
                const MouseDelta matchedDelta = m_rawInput.QueryDeltaBetween(
                    completedFlow.prevBaseQpc - latTicks,
                    completedFlow.currBaseQpc - latTicks);

                const float predYawRad = static_cast<float>(matchedDelta.dx) * activeDegPerCount * kDegToRad;
                const float predDispPxX = -std::tan(predYawRad) / (2.0f * tanHalfFovX) *
                                          static_cast<float>(ReprojectionPipeline::kFlowW);
                const float predPitchRad = (cfg.invertY ? static_cast<float>(matchedDelta.dy) : static_cast<float>(-matchedDelta.dy))
                                           * activeDegPerCount * kDegToRad;
                const float predDispPxY = std::tan(predPitchRad) / (2.0f * tanHalfFovY) *
                                          static_cast<float>(ReprojectionPipeline::kFlowH);

                const float resPxX = completedFlow.calibration.lastMeasuredDispPxX - predDispPxX;
                const float resPxY = completedFlow.calibration.lastMeasuredDispPxY - predDispPxY;
                const float targetRateX = (std::abs(resPxX) >= 0.5f)
                    ? (resPxX / static_cast<float>(ReprojectionPipeline::kFlowW)) / completedFlow.frameDtSec
                    : 0.0f;
                const float targetRateY = (std::abs(resPxY) >= 0.5f)
                    ? (resPxY / static_cast<float>(ReprojectionPipeline::kFlowH)) / completedFlow.frameDtSec
                    : 0.0f;
                residualRateUvPerSecX = residualRateUvPerSecX * 0.65f + targetRateX * 0.35f;
                residualRateUvPerSecY = residualRateUvPerSecY * 0.65f + targetRateY * 0.35f;
            } else {
                residualRateUvPerSecX = 0.0f;
                residualRateUvPerSecY = 0.0f;
            }
        }

        // Read freshest accumulated Raw Input mouse delta right before warping!
        const float currentLatencyMs = cfg.autoCalibrateLatency
            ? latencyCalibrator.Report().autoLatencyMs
            : cfg.latencyCompensationMs;
        const int64_t liveEffectiveFrameQpc = (lastCaptureBaseQpc > 0)
            ? (lastCaptureBaseQpc - MsToQpc(static_cast<double>(currentLatencyMs)))
            : QpcNow();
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

        const float resStrafeUvX_unused = 0.0f;
        const float resStrafeUvY_unused = 0.0f;
        float resStrafeUvX = resStrafeUvX_unused;
        float resStrafeUvY = resStrafeUvY_unused;
        if (cfg.motionMode == MotionReprojectionMode::Pure3DoF && cfg.strafeCompEnabled && lastCaptureBaseQpc > 0) {
            const float sinceFrameSec = std::clamp(static_cast<float>(QpcToSec(preWarpQpc - lastCaptureBaseQpc)), 0.0f, 0.045f);
            resStrafeUvX = std::clamp(residualRateUvPerSecX * sinceFrameSec * cfg.strafeCompStrength * menuState.warpBlend, -0.04f, 0.04f);
            resStrafeUvY = std::clamp(residualRateUvPerSecY * sinceFrameSec * cfg.strafeCompStrength * menuState.warpBlend, -0.04f, 0.04f);
        }

        // Lock-free WASD keyboard state + mode-specific translation / extrapolation
        const MoveInputState moveState = m_rawInput.QueryMoveState(preWarpQpc);
        const float elapsedSinceFrameSec = (lastCaptureBaseQpc > 0 && preWarpQpc > lastCaptureBaseQpc)
            ? static_cast<float>(QpcToSec(preWarpQpc - lastCaptureBaseQpc))
            : 0.0f;
        const float avgDtSec = static_cast<float>((std::max)(avgFrameIntervalMs, 4.0) * 0.001);

        float extrapFactor = 0.0f;
        Translation3D predT{};
        if (!menuState.pausedForMenu && cfg.motionMode != MotionReprojectionMode::Pure3DoF) {
            float brake = 1.0f;
            if (!moveState.wasdActive && !moveState.jumpHeld && !moveState.crouchHeld) {
                const float tau = (std::max)(1.0f, cfg.wasdBrakeMs);
                brake = std::exp(-moveState.msSinceMoveKeyReleased / tau);
                if (brake < 0.02f) brake = 0.0f;
            }
            if (cfg.motionMode == MotionReprojectionMode::DenseResidualFlow) {
                extrapFactor = std::clamp(elapsedSinceFrameSec / avgDtSec, 0.0f, cfg.extrapolationStrength) * brake * menuState.warpBlend;
            } else if (cfg.motionMode == MotionReprojectionMode::Async25DDepth ||
                       cfg.motionMode == MotionReprojectionMode::NvidiaLatewarp) {
                predT = translationEstimator.PredictExtrapolation(
                    elapsedSinceFrameSec, avgDtSec, cfg.extrapolationStrength, cfg.wasdBrakeMs, moveState, menuState.pausedForMenu);
                predT.tx *= menuState.warpBlend;
                predT.ty *= menuState.warpBlend;
                predT.tz *= menuState.warpBlend;
                if (cfg.motionMode == MotionReprojectionMode::Async25DDepth && !pipeline.HasValidDepth()) {
                    // Graceful fallback to Dense Residual Flow if depth map is still warming up / missing model
                    extrapFactor = std::clamp(elapsedSinceFrameSec / avgDtSec, 0.0f, cfg.extrapolationStrength) * brake * menuState.warpBlend;
                }
            }
        }

        // Pass A: Reproject & Present
        pipeline.RenderReprojected(
            dx.Context(),
            overlay.GetBackBufferRTV(),
            overlay.Width(),
            overlay.Height(),
            rawYawRad,
            rawPitchRad,
            resStrafeUvX,
            resStrafeUvY,
            preWarpQpc,
            cfg,
            uvBounds,
            &profiler,
            predT,
            extrapFactor,
            moveState.wasdActive);

        {
            std::string dumpPath;
            {
                std::lock_guard<std::mutex> lock(m_benchMutex);
                if (!m_pendingDumpPath.empty()) {
                    dumpPath = std::move(m_pendingDumpPath);
                    m_pendingDumpPath.clear();
                }
            }
            if (!dumpPath.empty()) {
                float borderPct = 0.0f;
                if (SaveBackbufferPngAndMeasureBorder(
                        dx.Device(), dx.Context(), overlay.GetBackBufferTexture(), dumpPath, borderPct)) {
                    std::lock_guard<std::mutex> lock(m_benchMutex);
                    m_lastDumpBlackBorderPct = borderPct;
                    m_hasDumpStats = true;
                    AW_LOG_INFO("Saved backbuffer dump: %s (blackBorder=%.2f%%)", dumpPath.c_str(), borderPct);
                }
            }
        }

        profiler.EndFrame(dx.Context());

        const bool useTearing = (cfg.presentMode == PresentMode::AllowTearing) && dx.IsTearingSupported();
        if (!overlay.Present(useTearing)) {
            publishError("SwapChain Present failed (device reset/lost)");
            break;
        }

        // Capture postPresentQpc immediately after Present() so pacing sleep & background passes never inflate scanout age
        const int64_t postPresentQpc = QpcNow();

        // Dispatch game-rate Dense Residual Flow & 336x196 depth downscale AFTER Present() in its own profiler bracket
        if (acquiredNewFrame && cfg.motionMode != MotionReprojectionMode::Pure3DoF) {
            profiler.CollectAvailableResults(dx.Context());
            profiler.BeginFrame(dx.Context());
            pipeline.DispatchDenseResidualFlow(
                dx.Context(),
                newFrameDeltaYaw,
                newFrameDeltaPitch,
                newFramePrevQpc,
                newFrameCurrQpc,
                newFrameDtSec,
                menuState.pausedForMenu,
                cfg,
                uvBounds,
                &profiler);
            if ((cfg.motionMode == MotionReprojectionMode::Async25DDepth ||
                 cfg.motionMode == MotionReprojectionMode::NvidiaLatewarp) && depthEstimator.IsReady()) {
                pipeline.DispatchDepthColorDownscale(dx.Context(), uvBounds);
            }
            profiler.EndFrame(dx.Context());
        }

        if (useTearing) {
            PaceTearingFrame(hiResTimer, loopStartQpc, cfg.tearingTargetFps);
        }

        ++overlayFramesInWindow;
        const int64_t endLoopQpc = QpcNow();
        const double windowSec = QpcToSec(endLoopQpc - fpsWindowStartQpc);
        if (windowSec >= 0.35) {
            measuredOverlayFps = static_cast<float>(static_cast<double>(overlayFramesInWindow) / windowSec);
            measuredCapturedFps = static_cast<float>(static_cast<double>(capturedFramesInWindow) / windowSec);
            overlayFramesInWindow = 0;
            capturedFramesInWindow = 0;
            fpsWindowStartQpc = endLoopQpc;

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
            m_telemetry.wgcJitterMs = measuredJitterMs;
            m_telemetry.signedSnapErrorPx = latencyCalibrator.Report().signedSnapErrorPx;
            m_telemetry.estimatedSnapErrorPx = latencyCalibrator.Report().snapErrorRmsPx;
            m_telemetry.lateLatchDelayMs = measuredLateLatchDelayMs;
            m_telemetry.inputToScanoutAgeMs = (predictedScanoutQpc > preWarpQpc)
                ? static_cast<float>(QpcToMs(predictedScanoutQpc - preWarpQpc))
                : m_telemetry.estimatedInputToWarpLatencyMs;
            m_telemetry.gpuThreadPriority = dx.GpuThreadPriority();
            m_telemetry.usingSystemRelativeTime = lastUsedSysRelTime;

            m_telemetry.currentDeltaX = freshDelta.dx;
            m_telemetry.currentDeltaY = freshDelta.dy;
            m_telemetry.currentWarpYawDeg = rawYawRad * kRadToDeg;
            m_telemetry.currentWarpPitchDeg = rawPitchRad * kRadToDeg;
            m_telemetry.warpBlend = menuState.warpBlend;
            m_telemetry.calibration = calibrator.Report();
            m_telemetry.latency = latencyCalibrator.Report();
            m_telemetry.menuState = menuState;
            m_telemetry.moveState = moveState;
            m_telemetry.predTranslation = predT;
            m_telemetry.depthReady = depthEstimator.IsReady();
            m_telemetry.depthInferenceMs = latestDepthInferMs;
            m_telemetry.depthStatus = depthEstimator.StatusString();
            m_telemetry.latewarpReady = pipeline.IsLatewarpReady();
            m_telemetry.latewarpDllPresent = pipeline.IsLatewarpDllPresent();
            m_telemetry.latewarpStatus = pipeline.LatewarpStatus();
            m_telemetry.latewarpVersion = pipeline.LatewarpDllVersion();
            m_telemetry.captureWidth = capInfo.width > 0 ? capInfo.width : m_telemetry.captureWidth;
            m_telemetry.captureHeight = capInfo.height > 0 ? capInfo.height : m_telemetry.captureHeight;
            m_telemetry.shaderReloadCount = pipeline.ShaderReloadCount();
            m_telemetry.lastShaderError = pipeline.LastShaderError();
            fpsHist.CopyOrdered(m_telemetry.overlayFpsHistory);
            gpuHist.CopyOrdered(m_telemetry.gpuWarpMsHistory);
        }

        if (m_benchActive.load(std::memory_order_relaxed)) {
            const int64_t benchNow = endLoopQpc;
            std::lock_guard<std::mutex> lock(m_benchMutex);
            if (m_benchLastFrameQpc > 0 && benchNow > m_benchLastFrameQpc) {
                const float dtMsFrame = static_cast<float>(QpcToMs(benchNow - m_benchLastFrameQpc));
                m_benchDtMs.push_back(dtMsFrame);
            }
            m_benchLastFrameQpc = benchNow;

            const float cpuDispatchToPresentMs = static_cast<float>(QpcToMs(postPresentQpc - preWarpQpc));
            const float curScanoutAge = (predictedScanoutQpc > preWarpQpc)
                ? static_cast<float>(QpcToMs(predictedScanoutQpc - preWarpQpc))
                : (cpuDispatchToPresentMs + profiler.LatestTimings().totalWarpPassMs);
            m_benchScanoutAgeSum += curScanoutAge;
            m_benchLatchDelaySum += measuredLateLatchDelayMs;
            m_benchGpuWarpSum += profiler.LatestTimings().reprojectMs;
            m_benchGpuInpaintSum += profiler.LatestTimings().inpaintPullPushMs;
            m_benchGpuFlowSum += profiler.LatestTimings().opticalFlowMs;
            m_benchGpuDenseFlowSum += profiler.LatestTimings().denseFlowMs;
            m_benchGpuLatewarpSum += profiler.LatestTimings().latewarpMs;
            m_benchDepthInferSum += latestDepthInferMs;
            ++m_benchCount;
        }
    }

    // Guaranteed cleanup in reverse order; always restore overscan window rect!
    overscan.Restore();
    depthEstimator.Shutdown();
    capture.Stop();
    overlay.Destroy();
    m_overlayHwnd.store(nullptr);
    stagingCaptureTex.Reset();
    profiler.Shutdown();
    pipeline.Shutdown();
    dx.Shutdown();

    if (hiResTimer) CloseHandle(hiResTimer);
    if (mmcssHandle) AvRevertMmThreadCharacteristics(mmcssHandle);
    if (SUCCEEDED(coHr)) CoUninitialize();
    m_running.store(false);
}

} // namespace asyncwarp
