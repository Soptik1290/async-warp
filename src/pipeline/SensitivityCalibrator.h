#pragma once

#include <cstdint>
#include <vector>

namespace asyncwarp {

struct FlowBlockResult {
    float dispPxX;
    float dispPxY;
    float confidence;
    float blockVar;
};

struct CalibrationReport {
    float degreesPerCount = 0.022f;
    float lastMeasuredDispPxX = 0.0f;
    float lastMeasuredDispPxY = 0.0f;
    float measuredYawDeg = 0.0f;
    float measuredPitchDeg = 0.0f;
    float parallaxDivergencePx = 0.0f;
    bool highParallaxStrafe = false;
    float lastSampleDegPerCount = 0.0f;
    uint32_t validBlockCount = 0;
    uint32_t inlierBlockCount = 0;
    uint32_t acceptedSamples = 0;
    uint32_t rejectedOutliers = 0;
};

class SensitivityCalibrator {
public:
    void Reset(float initialDegPerCount = 0.022f) noexcept;
    void SetManualDegPerCount(float degPerCount) noexcept;

    // Feed 72 flow blocks + Raw Input counts (mouseDx, mouseDy) recorded between Frame[t-1] and Frame[t]
    void ProcessFlowSample(
        const FlowBlockResult* blocks,
        size_t blockCount,
        int32_t mouseDx,
        int32_t mouseDy,
        float horizontalFovDeg,
        float aspectRatio,
        uint32_t flowW,
        uint32_t flowH,
        bool freezeCalibration,
        bool invertY);

    const CalibrationReport& Report() const noexcept { return m_report; }

private:
    CalibrationReport m_report{};
    std::vector<float> m_warmupSamples;
};

} // namespace asyncwarp
