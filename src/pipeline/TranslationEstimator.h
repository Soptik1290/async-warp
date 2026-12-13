#pragma once

#include "input/RawInputManager.h"

#include <cstdint>
#include <vector>

namespace asyncwarp {

struct DenseFlowGridSample {
    float u = 0.5f;
    float v = 0.5f;
    float flowUvX = 0.0f;
    float flowUvY = 0.0f;
    float confidence = 0.0f;
    float pad = 0.0f;
};

struct Translation3D {
    float tx = 0.0f;
    float ty = 0.0f;
    float tz = 0.0f;
};

class TranslationEstimator {
public:
    void Reset() noexcept;

    // Pure Huber-IRLS 3D translation solver from residual dense flow + inverse depth map (exposed for --self-test)
    static Translation3D SolveFrameTranslation(
        const DenseFlowGridSample* samples,
        size_t sampleCount,
        const std::vector<float>& invDepth,
        uint32_t depthW,
        uint32_t depthH,
        uint32_t& outInlierCount);

    void UpdateFromFrameFlow(
        const DenseFlowGridSample* samples,
        size_t sampleCount,
        const std::vector<float>& invDepth,
        uint32_t depthW,
        uint32_t depthH,
        float frameDtSec,
        bool menuPaused);

    // Query damped + WASD-braked extrapolated translation for current 360 Hz frame
    Translation3D PredictExtrapolation(
        float elapsedSinceFrameSec,
        float avgGameDtSec,
        float maxExtrap,
        float wasdBrakeMs,
        const MoveInputState& moveState,
        bool menuPaused) const noexcept;

    Translation3D LastFrameTranslation() const noexcept { return m_lastFrameT; }
    Translation3D VelocityPerSec() const noexcept { return m_velT; }
    uint32_t LastInlierCount() const noexcept { return m_lastInliers; }

private:
    Translation3D m_lastFrameT{};
    Translation3D m_velT{};
    uint32_t m_lastInliers = 0;
};

} // namespace asyncwarp
