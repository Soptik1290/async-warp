#pragma once

#include "input/RawInputManager.h"
#include <cstdint>
#include <deque>

namespace asyncwarp {

struct LatencyObservation {
    int64_t prevBaseQpc = 0;
    int64_t currBaseQpc = 0;
    float flowYawDeg = 0.0f;
    float flowPitchDeg = 0.0f;
};

struct LatencyReport {
    float autoLatencyMs = 8.0f;
    float signedSnapErrorPx = 0.0f;
    float snapErrorRmsPx = 0.0f;
    uint32_t sampleWindowSize = 0;
    uint32_t solverUpdates = 0;
};

class LatencyCalibrator {
public:
    void Reset(float initialLatencyMs = 8.0f) noexcept;
    void SetManualLatencyMs(float latencyMs) noexcept;

    // Adds a verified low-parallax frame pair observation, updates snap-error telemetry,
    // and runs the coarse-to-fine 1D latency solver when auto-calibration is active.
    void ProcessObservation(
        const RawInputManager& rawInput,
        int64_t prevBaseQpc,
        int64_t currBaseQpc,
        float flowYawDeg,
        float flowPitchDeg,
        float degPerCount,
        float horizontalFovDeg,
        uint32_t overlayWidthPx,
        bool highParallaxStrafe,
        bool autoCalibrate,
        bool freezeCalibration);

    const LatencyReport& Report() const noexcept { return m_report; }

private:
    static float HuberLoss(float err, float delta) noexcept;
    float EvaluateWindowCost(
        const RawInputManager& rawInput,
        float candidateMs,
        float degPerCount) const noexcept;

    LatencyReport m_report{};
    std::deque<LatencyObservation> m_window;
    float m_emaSqErrPx = 0.0f;
    uint32_t m_framesSinceSolve = 0;
    static constexpr size_t kMaxWindow = 24;
};

} // namespace asyncwarp
