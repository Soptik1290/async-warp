#include "pipeline/SensitivityCalibrator.h"

#include <algorithm>
#include <cmath>

namespace asyncwarp {

namespace {
constexpr float kRadToDeg = 57.29577951308232f;
constexpr float kDegToRad = 0.017453292519943295f;

float ComputeMedian(std::vector<float>& vals) {
    if (vals.empty()) return 0.0f;
    const size_t mid = vals.size() / 2;
    std::nth_element(vals.begin(), vals.begin() + mid, vals.end());
    float med = vals[mid];
    if (vals.size() % 2 == 0) {
        auto maxLower = *std::max_element(vals.begin(), vals.begin() + mid);
        med = 0.5f * (med + maxLower);
    }
    return med;
}
} // namespace

void SensitivityCalibrator::Reset(float initialDegPerCount) noexcept {
    m_report = CalibrationReport{};
    m_report.degreesPerCount = std::clamp(initialDegPerCount, 0.001f, 0.5f);
}

void SensitivityCalibrator::SetManualDegPerCount(float degPerCount) noexcept {
    m_report.degreesPerCount = std::clamp(degPerCount, 0.001f, 0.5f);
}

void SensitivityCalibrator::ProcessFlowSample(
    const FlowBlockResult* blocks,
    size_t blockCount,
    int32_t mouseDx,
    int32_t mouseDy,
    float horizontalFovDeg,
    float aspectRatio,
    uint32_t flowW,
    uint32_t flowH,
    bool freezeCalibration,
    bool invertY) {

    if (!blocks || blockCount == 0 || flowW == 0 || flowH == 0) return;

    std::vector<float> xs;
    std::vector<float> ys;
    xs.reserve(blockCount);
    ys.reserve(blockCount);

    for (size_t i = 0; i < blockCount; ++i) {
        const auto& b = blocks[i];
        if (b.confidence >= 0.35f && b.blockVar >= 0.0005f) {
            xs.push_back(b.dispPxX);
            ys.push_back(b.dispPxY);
        }
    }

    m_report.validBlockCount = static_cast<uint32_t>(xs.size());
    if (xs.size() < 8) {
        return;
    }

    std::vector<float> xsCopy = xs;
    std::vector<float> ysCopy = ys;
    const float medX = ComputeMedian(xsCopy);
    const float medY = ComputeMedian(ysCopy);

    // Check MAD consistency so moving objects/cutscenes don't corrupt calibration
    std::vector<float> absDevX;
    absDevX.reserve(xs.size());
    for (float v : xs) absDevX.push_back(std::abs(v - medX));
    const float madX = ComputeMedian(absDevX);

    m_report.lastMeasuredDispPxX = medX;
    m_report.lastMeasuredDispPxY = medY;

    if (freezeCalibration) {
        return;
    }

    // Require meaningful mouse motion and coherent background rigid shift
    const int absDx = std::abs(mouseDx);
    const int absDy = std::abs(mouseDy);
    if (absDx < 8 && absDy < 8) {
        return;
    }

    if (madX > 2.5f) {
        ++m_report.rejectedOutliers;
        return;
    }

    const float tanHalfFovX = std::tan(0.5f * horizontalFovDeg * kDegToRad);
    const float tanHalfFovY = tanHalfFovX / (std::max)(aspectRatio, 0.25f);

    // OpticalFlow dispPx convention: LumaCurr(p + dispPx) ~= LumaPrev(p).
    // Turning right (mouseDx > 0) shifts background left (medX < 0).
    const float radPerPxX = (2.0f * tanHalfFovX) / static_cast<float>(flowW);
    const float radPerPxY = (2.0f * tanHalfFovY) / static_cast<float>(flowH);

    // Prefer horizontal axis when dominant (avoids pitch clamp distortion)
    float sampleDegPerCount = 0.0f;
    bool validAxis = false;

    if (absDx >= 10 && std::abs(medX) >= 0.6f) {
        // Sign check: mouseDx and -medX must have the same sign
        const float expectedSign = static_cast<float>(mouseDx) * (-medX);
        if (expectedSign > 0.0f) {
            const float yawDeg = std::atan(std::abs(medX) * radPerPxX) * kRadToDeg;
            sampleDegPerCount = yawDeg / static_cast<float>(absDx);
            validAxis = true;
        }
    } else if (absDy >= 10 && std::abs(medY) >= 0.6f) {
        // Non-inverted: mouseDy < 0 (up) pitches camera up -> background moves down (medY > 0)
        const float signedMouseY = invertY ? static_cast<float>(mouseDy) : static_cast<float>(-mouseDy);
        if (signedMouseY * medY > 0.0f) {
            const float pitchDeg = std::atan(std::abs(medY) * radPerPxY) * kRadToDeg;
            sampleDegPerCount = pitchDeg / static_cast<float>(absDy);
            validAxis = true;
        }
    }

    if (!validAxis || sampleDegPerCount < 0.001f || sampleDegPerCount > 0.4f) {
        ++m_report.rejectedOutliers;
        return;
    }

    m_report.lastSampleDegPerCount = sampleDegPerCount;

    // Outlier rejection once we have a few accepted samples (e.g., ADS zoom, teleports, menus)
    if (m_report.acceptedSamples >= 4) {
        const float ratio = sampleDegPerCount / m_report.degreesPerCount;
        if (ratio < 0.45f || ratio > 2.2f) {
            ++m_report.rejectedOutliers;
            return;
        }
    }

    // Fast initial convergence, then smooth EMA
    const float alpha = (m_report.acceptedSamples < 5) ? 0.35f : 0.12f;
    m_report.degreesPerCount = m_report.degreesPerCount * (1.0f - alpha) + sampleDegPerCount * alpha;
    m_report.degreesPerCount = std::clamp(m_report.degreesPerCount, 0.001f, 0.4f);
    ++m_report.acceptedSamples;
}

} // namespace asyncwarp
