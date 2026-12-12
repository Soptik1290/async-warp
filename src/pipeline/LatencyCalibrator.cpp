#include "pipeline/LatencyCalibrator.h"
#include "core/Timer.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace asyncwarp {

namespace {
constexpr float kDegToRad = 0.017453292519943295f;
} // namespace

void LatencyCalibrator::Reset(float initialLatencyMs) noexcept {
    m_report = LatencyReport{};
    m_report.autoLatencyMs = std::clamp(initialLatencyMs, -20.0f, 120.0f);
    m_window.clear();
    m_emaSqErrPx = 0.0f;
    m_framesSinceSolve = 0;
}

void LatencyCalibrator::SetManualLatencyMs(float latencyMs) noexcept {
    const float clamped = std::clamp(latencyMs, -20.0f, 120.0f);
    if (std::abs(clamped - m_report.autoLatencyMs) > 0.25f) {
        m_emaSqErrPx = 0.0f;
    }
    m_report.autoLatencyMs = clamped;
}

float LatencyCalibrator::HuberLoss(float err, float delta) noexcept {
    const float a = std::abs(err);
    if (a <= delta) {
        return 0.5f * a * a;
    }
    return delta * (a - 0.5f * delta);
}

float LatencyCalibrator::EvaluateWindowCost(
    const RawInputManager& rawInput,
    float candidateMs,
    float degPerCount) const noexcept {

    if (m_window.empty()) return 0.0f;
    const int64_t offsetTicks = MsToQpc(static_cast<double>(candidateMs));

    double sumMf = 0.0;
    double sumMM = 0.0;
    std::vector<double> mCounts;
    mCounts.reserve(m_window.size());

    for (const auto& obs : m_window) {
        const MouseDelta d = rawInput.QueryDeltaBetween(
            obs.prevBaseQpc - offsetTicks,
            obs.currBaseQpc - offsetTicks);
        const double m = static_cast<double>(d.dx);
        mCounts.push_back(m);
        sumMf += m * static_cast<double>(obs.flowYawDeg);
        sumMM += m * m;
    }

    if (sumMM > 4.0 && sumMf <= 0.0) {
        return 1e6f;
    }

    float fitScale = degPerCount;
    if (sumMM > 4.0) {
        fitScale = std::clamp(
            static_cast<float>(sumMf / sumMM),
            0.20f * degPerCount,
            5.0f * degPerCount);
    }

    float totalLoss = 0.0f;
    for (size_t i = 0; i < m_window.size(); ++i) {
        const float predYawDeg = static_cast<float>(mCounts[i]) * fitScale;
        totalLoss += HuberLoss(predYawDeg - m_window[i].flowYawDeg, 0.5f);
    }
    return totalLoss / static_cast<float>(m_window.size());
}

void LatencyCalibrator::ProcessObservation(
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
    bool freezeCalibration) {

    if (prevBaseQpc <= 0 || currBaseQpc <= prevBaseQpc || degPerCount <= 0.0f) {
        return;
    }

    const int64_t intervalMs = static_cast<int64_t>(QpcToMs(currBaseQpc - prevBaseQpc));
    if (intervalMs <= 1 || intervalMs > 250) {
        return;
    }

    // Update signed & RMS snap error for this freshly verified pair using current latency
    const int64_t activeTicks = MsToQpc(static_cast<double>(m_report.autoLatencyMs));
    const MouseDelta activeDelta = rawInput.QueryDeltaBetween(
        prevBaseQpc - activeTicks,
        currBaseQpc - activeTicks);

    const float tanHalfFovX = (std::max)(std::tan(0.5f * horizontalFovDeg * kDegToRad), 0.1f);
    const float halfW = 0.5f * static_cast<float>((std::max)(1u, overlayWidthPx));
    const float predYawRad = static_cast<float>(activeDelta.dx) * degPerCount * kDegToRad;
    const float flowYawRad = flowYawDeg * kDegToRad;

    const float predPx = std::tan(predYawRad) / tanHalfFovX * halfW;
    const float flowPx = std::tan(flowYawRad) / tanHalfFovX * halfW;
    const float signedErr = predPx - flowPx;

    if (!highParallaxStrafe && std::abs(signedErr) < 200.0f) {
        m_report.signedSnapErrorPx = signedErr;
        m_emaSqErrPx = m_emaSqErrPx * 0.85f + (signedErr * signedErr) * 0.15f;
        m_report.snapErrorRmsPx = std::sqrt(m_emaSqErrPx);
    }

    if (highParallaxStrafe) {
        return;
    }

    if (m_window.size() >= kMaxWindow) {
        m_window.pop_front();
    }
    m_window.push_back(LatencyObservation{ prevBaseQpc, currBaseQpc, flowYawDeg, flowPitchDeg });
    m_report.sampleWindowSize = static_cast<uint32_t>(m_window.size());

    if (!autoCalibrate || freezeCalibration || m_window.size() < 6) {
        return;
    }

    // Require clear velocity variation (acceleration/deceleration/reversal) so latency is identifiable
    float minFlow = m_window.front().flowYawDeg;
    float maxFlow = m_window.front().flowYawDeg;
    for (const auto& obs : m_window) {
        minFlow = (std::min)(minFlow, obs.flowYawDeg);
        maxFlow = (std::max)(maxFlow, obs.flowYawDeg);
    }
    if ((maxFlow - minFlow) < 0.8f) {
        return;
    }

    ++m_framesSinceSolve;
    if (m_report.solverUpdates >= 4 && m_framesSinceSolve < 2) {
        return;
    }
    m_framesSinceSolve = 0;

    // Coarse search: [-20.0 .. +120.0] ms step 2.0 ms
    float bestCoarseMs = m_report.autoLatencyMs;
    float bestCoarseCost = 1e9f;
    float worstOrFarCost = 0.0f;
    int farCount = 0;

    for (float c = -20.0f; c <= 120.001f; c += 2.0f) {
        const float cost = EvaluateWindowCost(rawInput, c, degPerCount);
        if (cost < bestCoarseCost) {
            bestCoarseCost = cost;
            bestCoarseMs = c;
        }
    }

    // Check far baseline cost (>= 16 ms away from bestCoarseMs) to ensure identifiable minimum
    for (float c = -20.0f; c <= 120.001f; c += 8.0f) {
        if (std::abs(c - bestCoarseMs) >= 16.0f) {
            worstOrFarCost += EvaluateWindowCost(rawInput, c, degPerCount);
            ++farCount;
        }
    }
    const float meanFarCost = (farCount > 0) ? (worstOrFarCost / static_cast<float>(farCount)) : bestCoarseCost;
    if (meanFarCost < 1e-4f || bestCoarseCost > 0.80f * meanFarCost) {
        return;
    }

    // Fine search: [bestCoarseMs - 2.0 .. bestCoarseMs + 2.0] step 0.25 ms
    float bestFineMs = bestCoarseMs;
    float bestFineCost = bestCoarseCost;
    const float lo = (std::max)(-20.0f, bestCoarseMs - 2.0f);
    const float hi = (std::min)(120.0f, bestCoarseMs + 2.0f);
    for (float c = lo; c <= hi + 0.001f; c += 0.25f) {
        const float cost = EvaluateWindowCost(rawInput, c, degPerCount);
        if (cost < bestFineCost) {
            bestFineCost = cost;
            bestFineMs = c;
        }
    }

    // Damped EMA update: fast warmup for first 4 solves, then smooth clamped updates
    if (m_report.solverUpdates == 0) {
        m_report.autoLatencyMs = bestFineMs;
    } else if (m_report.solverUpdates < 4) {
        m_report.autoLatencyMs = m_report.autoLatencyMs * 0.55f + bestFineMs * 0.45f;
    } else {
        float updated = m_report.autoLatencyMs * 0.85f + bestFineMs * 0.15f;
        updated = std::clamp(updated, m_report.autoLatencyMs - 4.0f, m_report.autoLatencyMs + 4.0f);
        m_report.autoLatencyMs = std::clamp(updated, -20.0f, 120.0f);
    }
    ++m_report.solverUpdates;

    // Immediately recompute signed & RMS snap error across the window with updated latency
    const int64_t newTicks = MsToQpc(static_cast<double>(m_report.autoLatencyMs));
    const MouseDelta newDelta = rawInput.QueryDeltaBetween(prevBaseQpc - newTicks, currBaseQpc - newTicks);
    const float newPredPx = std::tan(static_cast<float>(newDelta.dx) * degPerCount * kDegToRad) / tanHalfFovX * halfW;
    m_report.signedSnapErrorPx = newPredPx - flowPx;

    float sumSqPx = 0.0f;
    uint32_t validCount = 0;
    for (const auto& obs : m_window) {
        const MouseDelta d = rawInput.QueryDeltaBetween(
            obs.prevBaseQpc - newTicks,
            obs.currBaseQpc - newTicks);
        const float pPx = std::tan(static_cast<float>(d.dx) * degPerCount * kDegToRad) / tanHalfFovX * halfW;
        const float fPx = std::tan(obs.flowYawDeg * kDegToRad) / tanHalfFovX * halfW;
        const float e = pPx - fPx;
        if (std::abs(e) < 200.0f) {
            sumSqPx += e * e;
            ++validCount;
        }
    }
    if (validCount > 0) {
        m_emaSqErrPx = sumSqPx / static_cast<float>(validCount);
        m_report.snapErrorRmsPx = std::sqrt(m_emaSqErrPx);
    }
}

} // namespace asyncwarp
