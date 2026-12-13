#pragma once

#include "core/Config.h"
#include "pipeline/ReprojectionEngine.h"

#include <Windows.h>
#include <atomic>
#include <string>
#include <vector>

namespace asyncwarp {

struct SweepPreset {
    std::string name;
    AsyncWarpConfig cfg;
};

struct SweepRowResult {
    std::string presetName;
    std::string motionMode;
    std::string presentMode;
    bool lateLatching = false;
    std::string timestampSource;
    std::string samplingFilter;
    bool hudMask = false;
    float strafeComp = 0.0f;
    std::string edgeFillMode;
    float horizontalFov = 90.0f;

    float overlayHzAvg = 0.0f;
    float overlayHzP01 = 0.0f;
    float frameTimeP99Ms = 0.0f;
    float inputToScanoutAgeMs = 0.0f;
    float lateLatchDelayMs = 0.0f;

    float calibDegPerCount = 0.0f;
    float calibErrPct = 0.0f;
    float autoLatencyMs = 0.0f;
    float snapErrSignedPx = 0.0f;
    float snapErrRmsPx = 0.0f;
    float snapErrPhaseARmsPx = 0.0f;
    float snapErrPhaseCRmsPx = 0.0f;
    float snapErrPhaseDRmsPx = 0.0f;
    float flowAcceptRatio = 0.0f;

    float gpuWarpMs = 0.0f;
    float gpuInpaintMs = 0.0f;
    float gpuFlowMs = 0.0f;
    float gpuDenseFlowMs = 0.0f;
    float gpuLatewarpMs = 0.0f;
    float depthInferMs = 0.0f;
    float blackBorderPct = 0.0f;
};

class LiveBenchmark {
public:
    static constexpr float kTestSceneGroundTruthDegPerCount = 0.050f;
    static constexpr float kTestSceneGroundTruthFovDeg = 90.0f;

    static std::vector<SweepPreset> BuildDefaultSweepMatrix(const AsyncWarpConfig& baseCfg);
    static std::vector<SweepPreset> Build60FpsSweepMatrix(const AsyncWarpConfig& baseCfg);

    static std::vector<SweepRowResult> RunSweep(
        ReprojectionEngine& engine,
        HWND targetHwnd,
        const AsyncWarpConfig& baseCfg,
        const std::string& outDir,
        const std::atomic<bool>& cancelFlag,
        std::string& outStatusMsg,
        std::mutex& statusMutex,
        bool only60FpsCompare = false);
};

} // namespace asyncwarp
