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

    const float tanHalfFovX = std::tan(0.5f * horizontalFovDeg * kDegToRad);
    const float tanHalfFovY = tanHalfFovX / (std::max)(aspectRatio, 0.25f);
    const float fW = static_cast<float>(flowW);
    const float fH = static_cast<float>(flowH);

    constexpr size_t kGridCols = 12;
    constexpr size_t kGridRows = 6;

    struct BlockSample {
        float dispX;
        float dispY;
        float yawDeg;
        float pitchDeg;
        bool upperHalf;
    };

    std::vector<BlockSample> valid;
    std::vector<float> yawsAll;
    std::vector<float> pitchesAll;
    std::vector<float> upperYaws;
    std::vector<float> lowerYaws;
    valid.reserve(blockCount);
    yawsAll.reserve(blockCount);
    pitchesAll.reserve(blockCount);
    upperYaws.reserve(blockCount / 2);
    lowerYaws.reserve(blockCount / 2);

    const size_t halfBlocks = blockCount / 2;
    for (size_t i = 0; i < blockCount; ++i) {
        const auto& b = blocks[i];
        if (b.confidence >= 0.35f && b.blockVar >= 0.0005f) {
            const size_t col = i % kGridCols;
            const size_t row = (i / kGridCols) % kGridRows;
            const float u = 0.15f + 0.70f * (static_cast<float>(col) + 0.5f) / static_cast<float>(kGridCols);
            const float v = 0.18f + 0.64f * (static_cast<float>(row) + 0.5f) / static_cast<float>(kGridRows);

            const float xPrev = (u * 2.0f - 1.0f) * tanHalfFovX;
            const float xCurr = ((u + b.dispPxX / fW) * 2.0f - 1.0f) * tanHalfFovX;
            const float yawDeg_i = (std::atan(xPrev) - std::atan(xCurr)) * kRadToDeg;

            const float yPrev = (1.0f - v * 2.0f) * tanHalfFovY;
            const float yCurr = (1.0f - (v + b.dispPxY / fH) * 2.0f) * tanHalfFovY;
            const float pitchDeg_i = (std::atan(yCurr) - std::atan(yPrev)) * kRadToDeg;

            const bool isUpper = (i < halfBlocks);
            valid.push_back(BlockSample{ b.dispPxX, b.dispPxY, yawDeg_i, pitchDeg_i, isUpper });
            yawsAll.push_back(yawDeg_i);
            pitchesAll.push_back(pitchDeg_i);
            if (isUpper) upperYaws.push_back(yawDeg_i);
            else lowerYaws.push_back(yawDeg_i);
        }
    }

    m_report.validBlockCount = static_cast<uint32_t>(valid.size());
    if (valid.size() < 10) {
        m_report.inlierBlockCount = 0;
        m_report.highParallaxStrafe = false;
        return;
    }

    std::vector<float> yawsCopy = yawsAll;
    std::vector<float> pitchesCopy = pitchesAll;
    const float rawMedYaw = ComputeMedian(yawsCopy);
    const float rawMedPitch = ComputeMedian(pitchesCopy);

    const float inlierTolYaw = (std::max)(0.55f, 0.14f * std::abs(rawMedYaw));
    const float inlierTolPitch = (std::max)(0.55f, 0.14f * std::abs(rawMedPitch));

    std::vector<float> inlierYaw;
    std::vector<float> inlierPitch;
    std::vector<float> inlierDispX;
    std::vector<float> inlierDispY;
    std::vector<float> absDevYaw;
    inlierYaw.reserve(valid.size());
    inlierPitch.reserve(valid.size());
    inlierDispX.reserve(valid.size());
    inlierDispY.reserve(valid.size());
    absDevYaw.reserve(valid.size());

    for (const auto& s : valid) {
        const float devY = std::abs(s.yawDeg - rawMedYaw);
        const float devP = std::abs(s.pitchDeg - rawMedPitch);
        absDevYaw.push_back(devY);
        if (devY <= inlierTolYaw && devP <= inlierTolPitch) {
            inlierYaw.push_back(s.yawDeg);
            inlierPitch.push_back(s.pitchDeg);
            inlierDispX.push_back(s.dispX);
            inlierDispY.push_back(s.dispY);
        }
    }

    const float madYawDeg = ComputeMedian(absDevYaw);
    float bandDiffDeg = 0.0f;
    if (upperYaws.size() >= 4 && lowerYaws.size() >= 4) {
        bandDiffDeg = std::abs(ComputeMedian(upperYaws) - ComputeMedian(lowerYaws));
    }
    m_report.parallaxDivergencePx = (std::max)(madYawDeg, 0.5f * bandDiffDeg);
    m_report.highParallaxStrafe = (m_report.parallaxDivergencePx > 0.75f) || (inlierYaw.size() < 10);

    m_report.inlierBlockCount = static_cast<uint32_t>(inlierYaw.size());
    if (inlierYaw.size() < 10) {
        std::vector<float> rawDx, rawDy;
        rawDx.reserve(valid.size());
        rawDy.reserve(valid.size());
        for (const auto& s : valid) {
            rawDx.push_back(s.dispX);
            rawDy.push_back(s.dispY);
        }
        m_report.lastMeasuredDispPxX = ComputeMedian(rawDx);
        m_report.lastMeasuredDispPxY = ComputeMedian(rawDy);
        if (std::abs(mouseDx) >= 8 || std::abs(mouseDy) >= 8) {
            ++m_report.rejectedOutliers;
        }
        return;
    }

    const float medYawDeg = ComputeMedian(inlierYaw);
    const float medPitchDeg = ComputeMedian(inlierPitch);
    const float medX = ComputeMedian(inlierDispX);
    const float medY = ComputeMedian(inlierDispY);
    m_report.lastMeasuredDispPxX = medX;
    m_report.lastMeasuredDispPxY = medY;
    m_report.measuredYawDeg = medYawDeg;
    m_report.measuredPitchDeg = medPitchDeg;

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

    if (absDx >= absDy && absDx >= 10 && std::abs(medYawDeg) >= 0.45f) {
        const float expectedSign = static_cast<float>(mouseDx) * medYawDeg;
        if (expectedSign > 0.0f) {
            sampleDegPerCount = std::abs(medYawDeg) / static_cast<float>(absDx);
            validAxis = true;
        }
    } else if (absDy >= 10 && std::abs(medPitchDeg) >= 0.45f) {
        const float signedMouseY = invertY ? static_cast<float>(mouseDy) : static_cast<float>(-mouseDy);
        if (signedMouseY * medPitchDeg > 0.0f) {
            sampleDegPerCount = std::abs(medPitchDeg) / static_cast<float>(absDy);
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
