#include "pipeline/TranslationEstimator.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace asyncwarp {

namespace {

float SampleDepthBilinear(
    const std::vector<float>& depth,
    uint32_t w,
    uint32_t h,
    float u,
    float v) noexcept {

    if (depth.empty() || w == 0 || h == 0) {
        return 0.5f;
    }

    const float fx = std::clamp(u, 0.0f, 1.0f) * static_cast<float>(w - 1);
    const float fy = std::clamp(v, 0.0f, 1.0f) * static_cast<float>(h - 1);
    const uint32_t x0 = static_cast<uint32_t>(fx);
    const uint32_t y0 = static_cast<uint32_t>(fy);
    const uint32_t x1 = (std::min)(x0 + 1, w - 1);
    const uint32_t y1 = (std::min)(y0 + 1, h - 1);
    const float tx = fx - static_cast<float>(x0);
    const float ty = fy - static_cast<float>(y0);

    const float d00 = depth[y0 * w + x0];
    const float d10 = depth[y0 * w + x1];
    const float d01 = depth[y1 * w + x0];
    const float d11 = depth[y1 * w + x1];
    const float d0 = d00 + (d10 - d00) * tx;
    const float d1 = d01 + (d11 - d01) * tx;
    return std::clamp(d0 + (d1 - d0) * ty, 0.02f, 1.0f);
}

bool Solve3x3Symmetric(double A[3][3], const double b[3], double out[3]) noexcept {
    double M[3][4] = {
        { A[0][0], A[0][1], A[0][2], b[0] },
        { A[1][0], A[1][1], A[1][2], b[1] },
        { A[2][0], A[2][1], A[2][2], b[2] }
    };

    for (int col = 0; col < 3; ++col) {
        int piv = col;
        double maxAbs = std::abs(M[col][col]);
        for (int r = col + 1; r < 3; ++r) {
            if (std::abs(M[r][col]) > maxAbs) {
                maxAbs = std::abs(M[r][col]);
                piv = r;
            }
        }
        if (maxAbs < 1e-10) return false;
        if (piv != col) {
            for (int k = col; k < 4; ++k) std::swap(M[col][k], M[piv][k]);
        }
        const double invP = 1.0 / M[col][col];
        for (int r = col + 1; r < 3; ++r) {
            const double f = M[r][col] * invP;
            for (int k = col; k < 4; ++k) {
                M[r][k] -= f * M[col][k];
            }
        }
    }

    for (int r = 2; r >= 0; --r) {
        double s = M[r][3];
        for (int k = r + 1; k < 3; ++k) {
            s -= M[r][k] * out[k];
        }
        out[r] = s / M[r][r];
    }
    return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
}

} // namespace

void TranslationEstimator::Reset() noexcept {
    m_lastFrameT = Translation3D{};
    m_velT = Translation3D{};
    m_lastInliers = 0;
}

Translation3D TranslationEstimator::SolveFrameTranslation(
    const DenseFlowGridSample* samples,
    size_t sampleCount,
    const std::vector<float>& invDepth,
    uint32_t depthW,
    uint32_t depthH,
    uint32_t& outInlierCount) {

    outInlierCount = 0;
    if (!samples || sampleCount == 0) return Translation3D{};

    struct EqObs {
        double d;
        double nx;
        double ny;
        double bx;
        double by;
        double baseW;
    };
    std::vector<EqObs> obs;
    obs.reserve(sampleCount);

    for (size_t i = 0; i < sampleCount; ++i) {
        const auto& s = samples[i];
        if (s.confidence < 0.20f) continue;
        const double d = static_cast<double>(SampleDepthBilinear(invDepth, depthW, depthH, s.u, s.v));
        const double nx = static_cast<double>(s.u * 2.0f - 1.0f);
        const double ny = static_cast<double>(1.0f - s.v * 2.0f);
        const double bx = static_cast<double>(2.0f * s.flowUvX);
        const double by = static_cast<double>(-2.0f * s.flowUvY);
        obs.push_back(EqObs{ d, nx, ny, bx, by, static_cast<double>(s.confidence) });
    }

    if (obs.size() < 8) {
        return Translation3D{};
    }

    double t[3] = { 0.0, 0.0, 0.0 };
    constexpr double kHuberDelta = 0.018;

    for (int iter = 0; iter < 6; ++iter) {
        double A[3][3] = { { 1e-5, 0.0, 0.0 }, { 0.0, 1e-5, 0.0 }, { 0.0, 0.0, 2e-5 } };
        double B[3] = { 0.0, 0.0, 0.0 };
        uint32_t inliers = 0;

        for (const auto& o : obs) {
            double wx = o.baseW;
            double wy = o.baseW;
            if (iter > 0) {
                const double ex = std::abs((t[0] - o.nx * t[2]) * o.d - o.bx);
                const double ey = std::abs((t[1] - o.ny * t[2]) * o.d - o.by);
                if (iter >= 2 && (ex > kHuberDelta * 3.0 || ey > kHuberDelta * 3.0)) {
                    continue; // Hard-reject gross outliers (moving objects / corrupted blocks)
                }
                if (ex > kHuberDelta) wx *= (kHuberDelta / ex);
                if (ey > kHuberDelta) wy *= (kHuberDelta / ey);
                if (ex <= kHuberDelta * 1.5 && ey <= kHuberDelta * 1.5) ++inliers;
            } else {
                ++inliers;
            }

            // Row X: d * tx - (nx * d) * tz = bx
            const double jx0 = o.d;
            const double jx2 = -o.nx * o.d;
            A[0][0] += wx * jx0 * jx0;
            A[0][2] += wx * jx0 * jx2;
            A[2][0] += wx * jx2 * jx0;
            A[2][2] += wx * jx2 * jx2;
            B[0] += wx * jx0 * o.bx;
            B[2] += wx * jx2 * o.bx;

            // Row Y: d * ty - (ny * d) * tz = by
            const double jy1 = o.d;
            const double jy2 = -o.ny * o.d;
            A[1][1] += wy * jy1 * jy1;
            A[1][2] += wy * jy1 * jy2;
            A[2][1] += wy * jy2 * jy1;
            A[2][2] += wy * jy2 * jy2;
            B[1] += wy * jy1 * o.by;
            B[2] += wy * jy2 * o.by;
        }

        double sol[3]{};
        if (!Solve3x3Symmetric(A, B, sol)) {
            return Translation3D{};
        }
        t[0] = sol[0];
        t[1] = sol[1];
        t[2] = sol[2];
        outInlierCount = inliers;
    }

    Translation3D res{};
    res.tx = std::clamp(static_cast<float>(t[0]), -0.45f, 0.45f);
    res.ty = std::clamp(static_cast<float>(t[1]), -0.45f, 0.45f);
    res.tz = std::clamp(static_cast<float>(t[2]), -0.45f, 0.45f);
    return res;
}

void TranslationEstimator::UpdateFromFrameFlow(
    const DenseFlowGridSample* samples,
    size_t sampleCount,
    const std::vector<float>& invDepth,
    uint32_t depthW,
    uint32_t depthH,
    float frameDtSec,
    bool menuPaused) {

    if (menuPaused || frameDtSec < 0.002f) {
        m_lastFrameT = Translation3D{};
        m_velT = Translation3D{};
        m_lastInliers = 0;
        return;
    }

    uint32_t inliers = 0;
    const Translation3D frameT = SolveFrameTranslation(
        samples, sampleCount, invDepth, depthW, depthH, inliers);
    m_lastInliers = inliers;

    if (inliers < 8) {
        m_velT.tx *= 0.6f;
        m_velT.ty *= 0.6f;
        m_velT.tz *= 0.6f;
        return;
    }

    m_lastFrameT = frameT;
    const float invDt = 1.0f / std::clamp(frameDtSec, 0.004f, 0.12f);
    const float vtx = std::clamp(frameT.tx * invDt, -5.0f, 5.0f);
    const float vty = std::clamp(frameT.ty * invDt, -5.0f, 5.0f);
    const float vtz = std::clamp(frameT.tz * invDt, -5.0f, 5.0f);

    m_velT.tx = m_velT.tx * 0.50f + vtx * 0.50f;
    m_velT.ty = m_velT.ty * 0.50f + vty * 0.50f;
    m_velT.tz = m_velT.tz * 0.50f + vtz * 0.50f;
}

Translation3D TranslationEstimator::PredictExtrapolation(
    float elapsedSinceFrameSec,
    float avgGameDtSec,
    float maxExtrap,
    float wasdBrakeMs,
    const MoveInputState& moveState,
    bool menuPaused) const noexcept {

    if (menuPaused || avgGameDtSec <= 0.001f || maxExtrap <= 0.001f) {
        return Translation3D{};
    }

    const float extrapSec = std::clamp(elapsedSinceFrameSec, 0.0f, maxExtrap * avgGameDtSec);
    float brake = 1.0f;
    if (!moveState.wasdActive && !moveState.jumpHeld && !moveState.crouchHeld) {
        const float tau = (std::max)(1.0f, wasdBrakeMs);
        brake = std::exp(-moveState.msSinceMoveKeyReleased / tau);
        if (brake < 0.02f) brake = 0.0f;
    }

    Translation3D out{};
    out.tx = std::clamp(m_velT.tx * extrapSec * brake, -0.35f, 0.35f);
    out.ty = std::clamp(m_velT.ty * extrapSec * brake, -0.35f, 0.35f);
    out.tz = std::clamp(m_velT.tz * extrapSec * brake, -0.35f, 0.35f);
    return out;
}

} // namespace asyncwarp
