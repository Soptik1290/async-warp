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
    m_warmupSamples.clear();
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
    std::vector<float> upperXs;
    std::vector<float> lowerXs;
    xs.reserve(blockCount);
    ys.reserve(blockCount);
    upperXs.reserve(blockCount / 2);
    lowerXs.reserve(blockCount / 2);

    const size_t halfBlocks = blockCount / 2;
    for (size_t i = 0; i < blockCount; ++i) {
        const auto& b = blocks[i];
        if (b.confidence >= 0.40f && b.blockVar >= 0.0008f) {
            xs.push_back(b.dispPxX);
            ys.push_back(b.dispPxY);
            if (i < halfBlocks) upperXs.push_back(b.dispPxX);
            else lowerXs.push_back(b.dispPxX);
        }
    }

    m_report.validBlockCount = static_cast<uint32_t>(xs.size());
    if (xs.size() < 12) {
        m_report.inlierBlockCount = 0;
        m_report.highParallaxStrafe = false;
        return;
    }

    std::vector<float> xsCopy = xs;
    std::vector<float> ysCopy = ys;
    const float rawMedX = ComputeMedian(xsCopy);
    const float rawMedY = ComputeMedian(ysCopy);

    std::vector<float> inlierX;
    std::vector<float> inlierY;
    std::vector<float> absDevX;
    inlierX.reserve(xs.size());
    inlierY.reserve(ys.size());
    absDevX.reserve(xs.size());

    for (size_t i = 0; i < xs.size(); ++i) {
        absDevX.push_back(std::abs(xs[i] - rawMedX));
        if (std::abs(xs[i] - rawMedX) <= 2.0f && std::abs(ys[i] - rawMedY) <= 2.0f) {
            inlierX.push_back(xs[i]);
            inlierY.push_back(ys[i]);
        }
    }

    const float madX = ComputeMedian(absDevX);
    float bandDiff = 0.0f;
    if (upperXs.size() >= 4 && lowerXs.size() >= 4) {
        bandDiff = std::abs(ComputeMedian(upperXs) - ComputeMedian(lowerXs));
    }
    m_report.parallaxDivergencePx = (std::max)(madX, 0.5f * bandDiff);
    m_report.highParallaxStrafe = (m_report.parallaxDivergencePx > 1.35f) || (inlierX.size() < 12);

    m_report.inlierBlockCount = static_cast<uint32_t>(inlierX.size());
    if (inlierX.size() < 12) {
        m_report.lastMeasuredDispPxX = rawMedX;
        m_report.lastMeasuredDispPxY = rawMedY;
        ++m_report.rejectedOutliers;
        return;
    }

    const float medX = ComputeMedian(inlierX);
    const float medY = ComputeMedian(inlierY);
    m_report.lastMeasuredDispPxX = medX;
    m_report.lastMeasuredDispPxY = medY;

    const float tanHalfFovX = std::tan(0.5f * horizontalFovDeg * kDegToRad);
    const float tanHalfFovY = tanHalfFovX / (std::max)(aspectRatio, 0.25f);
    const float radPerPxX = (2.0f * tanHalfFovX) / static_cast<float>(flowW);
    const float radPerPxY = (2.0f * tanHalfFovY) / static_cast<float>(flowH);

    // OpticalFlow dispPx convention: LumaCurr(p + dispPx) ~= LumaPrev(p).
    // Turning right (yaw > 0) shifts background left (medX < 0).
    m_report.measuredYawDeg = std::atan(-medX * radPerPxX) * kRadToDeg;
    m_report.measuredPitchDeg = std::atan(medY * radPerPxY) * kRadToDeg;

    if (freezeCalibration || m_report.highParallaxStrafe) {
        if (m_report.highParallaxStrafe && (std::abs(mouseDx) >= 8 || std::abs(mouseDy) >= 8)) {
            ++m_report.rejectedOutliers;
        }
        return;
    }

    const int absDx = std::abs(mouseDx);
    const int absDy = std::abs(mouseDy);
    if (absDx < 8 && absDy < 8) {
        return;
    }
    if (std::abs(medX) > 20.0f || std::abs(medY) > 13.0f) {
        ++m_report.rejectedOutliers;
        return;
    }

    float sampleDegPerCount = 0.0f;
    bool validAxis = false;

    if (absDx >= absDy && absDx >= 10 && std::abs(medX) >= 0.8f) {
        const float expectedSign = static_cast<float>(mouseDx) * (-medX);
        if (expectedSign > 0.0f) {
            sampleDegPerCount = std::abs(m_report.measuredYawDeg) / static_cast<float>(absDx);
            validAxis = true;
        }
    } else if (absDy >= 10 && std::abs(medY) >= 0.8f) {
        const float signedMouseY = invertY ? static_cast<float>(mouseDy) : static_cast<float>(-mouseDy);
        if (signedMouseY * medY > 0.0f) {
            sampleDegPerCount = std::abs(m_report.measuredPitchDeg) / static_cast<float>(absDy);
            validAxis = true;
        }
    }

    if (!validAxis || sampleDegPerCount < 0.001f || sampleDegPerCount > 0.4f) {
        ++m_report.rejectedOutliers;
        return;
    }

    m_report.lastSampleDegPerCount = sampleDegPerCount;

    if (m_report.acceptedSamples < 5) {
        if (!m_warmupSamples.empty()) {
            std::vector<float> tmp = m_warmupSamples;
            const float warmMed = ComputeMedian(tmp);
            const float ratio = sampleDegPerCount / warmMed;
            if (ratio < 0.45f || ratio > 2.2f) {
                ++m_report.rejectedOutliers;
                return;
            }
        }
        m_warmupSamples.push_back(sampleDegPerCount);
        ++m_report.acceptedSamples;

        std::vector<float> tmp = m_warmupSamples;
        m_report.degreesPerCount = std::clamp(ComputeMedian(tmp), 0.001f, 0.4f);
        return;
    }

    const float prevDeg = m_report.degreesPerCount;
    const float ratio = sampleDegPerCount / prevDeg;
    if (ratio < 0.55f || ratio > 1.80f) {
        ++m_report.rejectedOutliers;
        return;
    }

    constexpr float kAlpha = 0.08f;
    float updated = prevDeg * (1.0f - kAlpha) + sampleDegPerCount * kAlpha;
    updated = std::clamp(updated, prevDeg * 0.95f, prevDeg * 1.05f);
    m_report.degreesPerCount = std::clamp(updated, 0.001f, 0.4f);
    ++m_report.acceptedSamples;
}

} // namespace asyncwarp
