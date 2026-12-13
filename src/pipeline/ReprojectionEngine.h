#pragma once

#include "capture/WgcCapture.h"
#include "core/Config.h"
#include "core/Timer.h"
#include "depth/DepthEstimator.h"
#include "input/MenuDetector.h"
#include "input/RawInputManager.h"
#include "overlay/OverlayWindow.h"
#include "overlay/OverscanManager.h"
#include "pipeline/Dx11Device.h"
#include "pipeline/GpuProfiler.h"
#include "pipeline/LatencyCalibrator.h"
#include "pipeline/ReprojectionPipeline.h"
#include "pipeline/SensitivityCalibrator.h"
#include "pipeline/TranslationEstimator.h"

#include <Windows.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace asyncwarp {

enum class EngineStatus {
    Detached = 0,
    Active = 1,
    MenuPaused = 2,
    Error = 3
};

struct TelemetrySnapshot {
    EngineStatus status = EngineStatus::Detached;
    std::string statusDetail;
    std::string activeAdapterName;
    uint32_t activeAdapterIndex = 0;

    float capturedGameFps = 0.0f;
    float overlayRefreshFps = 0.0f;
    GpuPassTimings gpuTimings{};
    float estimatedInputToWarpLatencyMs = 0.0f;
    float wgcJitterMs = 0.0f;
    float estimatedSnapErrorPx = 0.0f;
    float signedSnapErrorPx = 0.0f;
    float lateLatchDelayMs = 0.0f;
    float inputToScanoutAgeMs = 0.0f;
    int gpuThreadPriority = 0;
    bool usingSystemRelativeTime = false;

    int32_t currentDeltaX = 0;
    int32_t currentDeltaY = 0;
    float currentWarpYawDeg = 0.0f;
    float currentWarpPitchDeg = 0.0f;
    float warpBlend = 1.0f;

    CalibrationReport calibration{};
    LatencyReport latency{};
    MenuState menuState{};
    MoveInputState moveState{};
    Translation3D predTranslation{};
    bool depthReady = false;
    float depthInferenceMs = 0.0f;
    std::string depthStatus;

    bool latewarpReady = false;
    bool latewarpDllPresent = false;
    std::string latewarpStatus;
    std::string latewarpVersion;

    uint32_t captureWidth = 0;
    uint32_t captureHeight = 0;
    uint32_t shaderReloadCount = 0;
    std::string lastShaderError;

    std::array<float, 120> overlayFpsHistory{};
    std::array<float, 120> gpuWarpMsHistory{};
};

struct BenchFrameStats {
    float overlayHzAvg = 0.0f;
    float overlayHzP01 = 0.0f;
    float frameTimeP99Ms = 0.0f;
    float inputToScanoutAgeAvgMs = 0.0f;
    float lateLatchDelayAvgMs = 0.0f;
    float gpuWarpAvgMs = 0.0f;
    float gpuInpaintAvgMs = 0.0f;
    float gpuFlowAvgMs = 0.0f;
    float gpuDenseFlowAvgMs = 0.0f;
    float gpuLatewarpAvgMs = 0.0f;
    float depthInferAvgMs = 0.0f;
    float blackBorderPct = 0.0f;
    uint32_t sampleCount = 0;
};

class ReprojectionEngine {
public:
    explicit ReprojectionEngine(RawInputManager& rawInput);
    ~ReprojectionEngine();

    ReprojectionEngine(const ReprojectionEngine&) = delete;
    ReprojectionEngine& operator=(const ReprojectionEngine&) = delete;

    bool Attach(HWND targetHwnd, const AsyncWarpConfig& cfg);
    void Detach();

    void UpdateConfig(const AsyncWarpConfig& cfg);
    void ResetCalibration(float degPerCount);
    void ResetLatencyCalibration(float latencyMs);
    void RequestForceShaderReload();
    void RequestClearHudMask();
    void RequestClearHistoryCache();

    bool IsAttached() const noexcept { return m_running.load(); }
    HWND TargetHwnd() const noexcept { return m_targetHwnd.load(); }
    HWND OverlayHwnd() const noexcept { return m_overlayHwnd.load(); }

    TelemetrySnapshot GetTelemetry() const;

    void BeginBenchWindow();
    BenchFrameStats EndBenchWindow();
    void RequestBackbufferDump(const std::string& pngPath);
    bool ConsumeBackbufferDumpStats(float& outBlackBorderPct);

private:
    void RenderThreadMain();
    void PaceTearingFrame(HANDLE hiResTimer, int64_t frameStartQpc, int targetFps);

    RawInputManager& m_rawInput;

    mutable std::mutex m_cfgMutex;
    AsyncWarpConfig m_cfg{};

    std::atomic<bool> m_running{ false };
    std::atomic<HWND> m_targetHwnd{ nullptr };
    std::atomic<HWND> m_overlayHwnd{ nullptr };
    std::atomic<bool> m_resetCalibRequested{ false };
    std::atomic<float> m_resetCalibValue{ 0.022f };
    std::atomic<bool> m_resetLatencyRequested{ false };
    std::atomic<float> m_resetLatencyValue{ 8.0f };
    std::atomic<bool> m_forceReloadRequested{ false };
    std::atomic<bool> m_clearHudMaskRequested{ false };
    std::atomic<bool> m_clearHistoryRequested{ false };

    mutable std::mutex m_telemetryMutex;
    TelemetrySnapshot m_telemetry{};

    std::atomic<bool> m_benchActive{ false };
    mutable std::mutex m_benchMutex;
    std::vector<float> m_benchDtMs;
    double m_benchScanoutAgeSum = 0.0;
    double m_benchLatchDelaySum = 0.0;
    double m_benchGpuWarpSum = 0.0;
    double m_benchGpuInpaintSum = 0.0;
    double m_benchGpuFlowSum = 0.0;
    double m_benchGpuDenseFlowSum = 0.0;
    double m_benchGpuLatewarpSum = 0.0;
    double m_benchDepthInferSum = 0.0;
    uint32_t m_benchCount = 0;
    int64_t m_benchLastFrameQpc = 0;

    std::string m_pendingDumpPath;
    bool m_hasDumpStats = false;
    float m_lastDumpBlackBorderPct = 0.0f;

    std::thread m_thread;
};

} // namespace asyncwarp
