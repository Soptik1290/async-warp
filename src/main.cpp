#include "core/Config.h"
#include "core/Hotkeys.h"
#include "core/Logger.h"
#include "core/Timer.h"
#include "core/WindowEnumerator.h"
#include "depth/DepthEstimator.h"
#include "input/RawInputManager.h"
#include "pipeline/Dx11Device.h"
#include "pipeline/GpuProfiler.h"
#include "pipeline/LatencyCalibrator.h"
#include "pipeline/ReprojectionEngine.h"
#include "pipeline/ReprojectionPipeline.h"
#include "pipeline/SensitivityCalibrator.h"
#include "pipeline/TranslationEstimator.h"
#include "bench/LiveBenchmark.h"
#include "ui/ControlPanel.h"

#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

using Microsoft::WRL::ComPtr;
using namespace asyncwarp;

void AttachConsoleIfPresent() {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut != nullptr && hOut != INVALID_HANDLE_VALUE) {
        // Stdout is already redirected (e.g. pipe or file); keep it intact
        return;
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* f = nullptr;
        freopen_s(&f, "CONOUT$", "w", stdout);
        freopen_s(&f, "CONOUT$", "w", stderr);
    }
}

// ---------- Automated Self-Test Mode (--self-test) ----------
int RunSelfTest() {
    AttachConsoleIfPresent();
    Logger::Instance().SetMirrorToStdout(true);
    AW_LOG_INFO("=== AsyncWarp Automated GPU & Pipeline Self-Test ===");

    Dx11Device dx;
    if (!dx.Initialize(0)) {
        AW_LOG_ERROR("FAIL: Dx11Device::Initialize");
        return 1;
    }

    ReprojectionPipeline pipeline;
    if (!pipeline.Initialize(dx.Device())) {
        AW_LOG_ERROR("FAIL: ReprojectionPipeline::Initialize (HLSL compilation)");
        return 1;
    }
    AW_LOG_INFO("[PASS] Test 1: All 4 HLSL shaders compiled cleanly (0 errors).");

    GpuProfiler profiler;
    if (!profiler.Initialize(dx.Device())) {
        AW_LOG_ERROR("FAIL: GpuProfiler::Initialize");
        return 1;
    }

    const uint32_t W = 640;
    const uint32_t H = 360;

    auto createPatternTex = [&](float shiftOrYawRad, float shiftY, bool includeStaticHud, bool usePinholeYaw = false) -> ComPtr<ID3D11Texture2D> {
        std::vector<uint32_t> pixels(W * H, 0);
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                float sx = static_cast<float>(x) - shiftOrYawRad;
                if (usePinholeYaw) {
                    const float ndcX = ((static_cast<float>(x) + 0.5f) / static_cast<float>(W)) * 2.0f - 1.0f;
                    const float worldAng = std::clamp(std::atan(ndcX) + shiftOrYawRad, -1.45f, 1.45f);
                    sx = (std::tan(worldAng) * 0.5f + 0.5f) * static_cast<float>(W);
                }
                const float sy = static_cast<float>(y) - shiftY;

                // Multi-frequency textured world pattern (unambiguous for block matching)
                const float v1 = std::sin(sx * 0.14f) * std::cos(sy * 0.14f);
                const float v2 = std::sin(sx * 0.37f + 1.1f) * std::sin(sy * 0.29f + 0.4f);
                const float checker = ((static_cast<int>(std::floor(sx / 24.0f)) +
                                        static_cast<int>(std::floor(sy / 24.0f))) & 1) ? 0.25f : -0.25f;
                float lum = std::clamp(0.5f + 0.22f * v1 + 0.18f * v2 + checker, 0.12f, 0.95f);

                uint8_t r = static_cast<uint8_t>(lum * 220.0f);
                uint8_t g = static_cast<uint8_t>(std::clamp(lum * 190.0f + 25.0f * std::sin(sx * 0.07f), 12.0f, 255.0f));
                uint8_t b = static_cast<uint8_t>(std::clamp(lum * 230.0f + 20.0f * std::cos(sy * 0.09f), 12.0f, 255.0f));

                // Static HUD radar/crosshair element in top-left corner (40..110, 30..70) with high-contrast border & ticks
                if (includeStaticHud && x >= 40 && x < 110 && y >= 30 && y < 70) {
                    const bool onBorder = (x <= 42 || x >= 107 || y <= 32 || y >= 67);
                    const bool onCross = (x == 75 || y == 50);
                    if (onBorder || onCross) {
                        r = 250; g = 220; b = 40;
                    } else {
                        r = 18; g = 24; b = 34;
                    }
                }

                pixels[y * W + x] = (0xFFu << 24) | (static_cast<uint32_t>(r) << 16) |
                                    (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
            }
        }

        D3D11_TEXTURE2D_DESC td{};
        td.Width = W;
        td.Height = H;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = pixels.data();
        init.SysMemPitch = W * sizeof(uint32_t);

        ComPtr<ID3D11Texture2D> tex;
        dx.Device()->CreateTexture2D(&td, &init, &tex);
        return tex;
    };

    AsyncWarpConfig cfg{};
    cfg.horizontalFovDeg = 90.0f;
    cfg.hudMaskEnabled = true;
    cfg.historyCacheEnabled = true;
    OverscanUVBounds uvBounds{};

    // Test 2: OpticalFlow + SensitivityCalibrator
    // Note: 640x360 downscaled to 160x90 is 4x smaller.
    // Shifting pattern right by -24 px in 640x360 (simulating turning right by mouseDx > 0) -> -6.0 px in 160x90!
    // Exact yaw for -6 px in 160 px at 90 deg FOV (tanHalfFovX = 1.0):
    // atan(6 * (2.0 / 160.0)) = atan(0.075) = 4.289 deg. With mouseDx = 200 -> ~0.02145 deg/count.
    SensitivityCalibrator calib;
    calib.Reset(0.015f);

    float lastFlowMedX = 0.0f;
    const int64_t tBase2 = QpcNow();
    for (int step = 0; step < 12; ++step) {
        const float yawRad = static_cast<float>(step) * (200.0f * 0.02145f * 0.017453292519943295f);
        auto frameTex = createPatternTex(yawRad, 0.0f, true, true);
        const int64_t prevQpc = tBase2 + MsToQpc(static_cast<double>(step - 1) * 33.333);
        const int64_t currQpc = tBase2 + MsToQpc(static_cast<double>(step) * 33.333);
        profiler.BeginFrame(dx.Context());
        pipeline.ProcessNewGameFrame(
            dx.Context(),
            frameTex.Get(),
            (step == 0) ? 0 : 200,
            0,
            prevQpc,
            currQpc,
            0.033f,
            cfg,
            uvBounds,
            calib.Report().degreesPerCount,
            &profiler);
        profiler.EndFrame(dx.Context());

        if (step >= 1) {
            std::array<FlowBlockResult, ReprojectionPipeline::kFlowBlockCount> blocks{};
            if (!pipeline.ReadbackFlowBlocksSync(dx.Context(), blocks)) {
                AW_LOG_ERROR("FAIL: ReadbackFlowBlocksSync");
                return 1;
            }
            calib.ProcessFlowSample(
                blocks.data(),
                blocks.size(),
                200,
                0,
                cfg.horizontalFovDeg,
                static_cast<float>(W) / static_cast<float>(H),
                ReprojectionPipeline::kFlowW,
                ReprojectionPipeline::kFlowH,
                false,
                false);
            lastFlowMedX = calib.Report().lastMeasuredDispPxX;
        }
    }

    if (std::abs(lastFlowMedX - (-6.0f)) > 0.6f) {
        AW_LOG_ERROR("FAIL: OpticalFlow measured dispX=%.3f px (expected ~ -6.000 px)", lastFlowMedX);
        return 1;
    }
    if (std::abs(calib.Report().degreesPerCount - 0.02145f) > 0.0025f) {
        AW_LOG_ERROR("FAIL: Calibrator converged to %.5f deg/count (expected ~0.02145)", calib.Report().degreesPerCount);
        return 1;
    }
    AW_LOG_INFO("[PASS] Test 2: OpticalFlow dispX=%.3f px (expected -6.0), calibrated=%.5f deg/count.",
                lastFlowMedX, calib.Report().degreesPerCount);

    // Test 2b: Periodic Grid Optical Flow + Outlier Rejection (no 2x-3x sensitivity jump)
    {
        auto createPeriodicGridTex = [&](float yawRad) -> ComPtr<ID3D11Texture2D> {
            std::vector<uint32_t> pixels(W * H, 0);
            for (uint32_t y = 0; y < H; ++y) {
                for (uint32_t x = 0; x < W; ++x) {
                    const float ndcX = ((static_cast<float>(x) + 0.5f) / static_cast<float>(W)) * 2.0f - 1.0f;
                    const float worldAng = std::clamp(std::atan(ndcX) + yawRad, -1.45f, 1.45f);
                    const float sx = (std::tan(worldAng) * 0.5f + 0.5f) * static_cast<float>(W);
                    const float sy = static_cast<float>(y);
                    // Repeating 32px grid + subtle unique large-scale modulation so non-periodic anchors win ratio test
                    const int gx = static_cast<int>(std::floor(sx)) & 31;
                    const int gy = static_cast<int>(std::floor(sy)) & 31;
                    const bool onLine = (gx < 3 || gy < 3);
                    const float uniqueMod = 0.5f + 0.35f * std::sin(sx * 0.043f + sy * 0.031f)
                                                 + 0.15f * std::cos(sx * 0.087f - sy * 0.053f);
                    float lum = onLine ? 0.85f : (0.18f + 0.42f * uniqueMod);
                    uint8_t r = static_cast<uint8_t>(std::clamp(lum * 220.0f, 0.0f, 255.0f));
                    uint8_t g = static_cast<uint8_t>(std::clamp(lum * 230.0f, 0.0f, 255.0f));
                    uint8_t b = static_cast<uint8_t>(std::clamp(lum * 245.0f, 0.0f, 255.0f));
                    pixels[y * W + x] = (0xFFu << 24) | (static_cast<uint32_t>(r) << 16) |
                                        (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
                }
            }
            D3D11_TEXTURE2D_DESC td{};
            td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{ pixels.data(), W * 4u, 0 };
            ComPtr<ID3D11Texture2D> tex;
            dx.Device()->CreateTexture2D(&td, &init, &tex);
            return tex;
        };

        SensitivityCalibrator calib2b;
        calib2b.Reset(0.022f);
        float maxSeenDeg = 0.0f;
        float minSeenDeg = 10.0f;

        const int64_t tBase2b = QpcNow();
        for (int step = 0; step < 14; ++step) {
            const float yawRad = static_cast<float>(step) * (200.0f * 0.02145f * 0.017453292519943295f);
            auto tex = createPeriodicGridTex(yawRad);
            const int64_t prevQpc = tBase2b + MsToQpc(static_cast<double>(step - 1) * 33.333);
            const int64_t currQpc = tBase2b + MsToQpc(static_cast<double>(step) * 33.333);
            pipeline.ProcessNewGameFrame(
                dx.Context(), tex.Get(), (step == 0) ? 0 : 200, 0,
                prevQpc, currQpc, 0.033f, cfg, uvBounds,
                calib2b.Report().degreesPerCount, &profiler);

            if (step >= 1) {
                std::array<FlowBlockResult, ReprojectionPipeline::kFlowBlockCount> blocks{};
                pipeline.ReadbackFlowBlocksSync(dx.Context(), blocks);
                // Inject 10 wild outlier blocks (simulating periodic aliases / moving foreground objects)
                for (size_t k = 0; k < 10; ++k) {
                    blocks[k * 5].dispPxX = -19.5f;
                    blocks[k * 5].confidence = 0.95f;
                    blocks[k * 5].blockVar = 0.05f;
                }
                // Also inject 2 frames with wild mouse count spike (should be rejected by outlier/±5% clamp)
                const int32_t injectedDx = (step == 7 || step == 10) ? 45 : 200;
                calib2b.ProcessFlowSample(
                    blocks.data(), blocks.size(), injectedDx, 0,
                    cfg.horizontalFovDeg, static_cast<float>(W) / static_cast<float>(H),
                    ReprojectionPipeline::kFlowW, ReprojectionPipeline::kFlowH, false, false);
                maxSeenDeg = (std::max)(maxSeenDeg, calib2b.Report().degreesPerCount);
                minSeenDeg = (std::min)(minSeenDeg, calib2b.Report().degreesPerCount);
            }
        }

        const float gtDeg = 0.02145f;
        const float relErr = std::abs(calib2b.Report().degreesPerCount - gtDeg) / gtDeg;
        if (relErr > 0.03f || maxSeenDeg > gtDeg * 1.10f || minSeenDeg < gtDeg * 0.85f) {
            AW_LOG_ERROR("FAIL: Test 2b periodic/outlier stability failed (final=%.5f, range=[%.5f..%.5f], relErr=%.2f%%)",
                         calib2b.Report().degreesPerCount, minSeenDeg, maxSeenDeg, relErr * 100.0f);
            return 1;
        }
        AW_LOG_INFO("[PASS] Test 2b: Periodic grid + outlier stability (final=%.5f, err=%.2f%%, max=%.5f).",
                    calib2b.Report().degreesPerCount, relErr * 100.0f, maxSeenDeg);
    }

    // Test 3 & 3b: HUD Persistence Mask (Static HUD > 0.70, Moving Textured < 0.15, Moving Flat Wall < 0.05)
    {
        auto createFlatWallAndHudTex = [&](float shiftX) -> ComPtr<ID3D11Texture2D> {
            std::vector<uint32_t> pixels(W * H, 0);
            for (uint32_t y = 0; y < H; ++y) {
                for (uint32_t x = 0; x < W; ++x) {
                    float rF = 0.28f, gF = 0.32f, bF = 0.38f; // Uniform flat wall by default (bottom/right)
                    // Upper half has moving textured pattern
                    if (y < H / 2) {
                        const float sx = static_cast<float>(x) - shiftX;
                        const float sy = static_cast<float>(y);
                        const float v1 = std::sin(sx * 0.16f) * std::cos(sy * 0.16f);
                        const float chk = ((static_cast<int>(std::floor(sx / 20.0f)) +
                                            static_cast<int>(std::floor(sy / 20.0f))) & 1) ? 0.22f : -0.22f;
                        const float lum = std::clamp(0.50f + 0.22f * v1 + chk, 0.08f, 0.92f);
                        rF = lum * 0.9f; gF = lum * 0.85f; bF = lum;
                    }
                    // Static HUD crosshair at center (320, 180) + corner radar frame (40..110, 30..70)
                    const bool inRadar = (x >= 40 && x < 110 && y >= 30 && y < 70);
                    const bool isRadarBorder = inRadar &&
                                               (x <= 42 || x >= 107 || y <= 32 || y >= 67 ||
                                                std::abs(static_cast<int>(x) - 75) <= 1 ||
                                                std::abs(static_cast<int>(y) - 50) <= 1);
                    const bool isCrosshair = ((std::abs(static_cast<int>(x) - 320) <= 10 && std::abs(static_cast<int>(y) - 180) <= 1) ||
                                              (std::abs(static_cast<int>(y) - 180) <= 10 && std::abs(static_cast<int>(x) - 320) <= 1));
                    if (isRadarBorder || isCrosshair) {
                        rF = 0.96f; gF = 0.86f; bF = 0.15f;
                    } else if (inRadar) {
                        rF = 0.07f; gF = 0.09f; bF = 0.13f;
                    }
                    uint8_t r = static_cast<uint8_t>(rF * 255.0f);
                    uint8_t g = static_cast<uint8_t>(gF * 255.0f);
                    uint8_t b = static_cast<uint8_t>(bF * 255.0f);
                    pixels[y * W + x] = (0xFFu << 24) | (static_cast<uint32_t>(r) << 16) |
                                        (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
                }
            }
            D3D11_TEXTURE2D_DESC td{};
            td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{ pixels.data(), W * 4u, 0 };
            ComPtr<ID3D11Texture2D> tex;
            dx.Device()->CreateTexture2D(&td, &init, &tex);
            return tex;
        };

        pipeline.ClearHudMask(dx.Context());
        const int64_t tBase3 = QpcNow();
        for (int step = 0; step < 20; ++step) {
            auto tex = createFlatWallAndHudTex(-20.0f * static_cast<float>(step));
            const int64_t prevQpc = tBase3 + MsToQpc(static_cast<double>(step - 1) * 33.333);
            const int64_t currQpc = tBase3 + MsToQpc(static_cast<double>(step) * 33.333);
            pipeline.ProcessNewGameFrame(
                dx.Context(), tex.Get(), (step == 0) ? 0 : 160, 0,
                prevQpc, currQpc, 0.033f,
                cfg, uvBounds, 0.022f, &profiler);
        }

        ID3D11Texture2D* hudTex = pipeline.HudMaskTexture();
        D3D11_TEXTURE2D_DESC hd{};
        hudTex->GetDesc(&hd);
        hd.Usage = D3D11_USAGE_STAGING;
        hd.BindFlags = 0;
        hd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stgHud;
        dx.Device()->CreateTexture2D(&hd, nullptr, &stgHud);
        dx.Context()->CopyResource(stgHud.Get(), hudTex);
        dx.Context()->Flush();

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(dx.Context()->Map(stgHud.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            AW_LOG_ERROR("FAIL: Map HudMask staging");
            return 1;
        }

        auto halfToFloat = [](uint16_t h) -> float {
            uint32_t sign = (h >> 15) & 1u;
            uint32_t exp = (h >> 10) & 0x1Fu;
            uint32_t mant = h & 0x3FFu;
            if (exp == 0) return 0.0f;
            uint32_t fBits = (sign << 31) | ((exp + 112) << 23) | (mant << 13);
            float out = 0.0f;
            std::memcpy(&out, &fBits, sizeof(out));
            return out;
        };

        auto sampleMaskAt = [&](uint32_t fx, uint32_t fy) -> float {
            uint32_t mx = fx / 2;
            uint32_t my = fy / 2;
            const auto* row = reinterpret_cast<const uint16_t*>(
                static_cast<const uint8_t*>(mapped.pData) + my * mapped.RowPitch);
            return halfToFloat(row[mx]);
        };

        // Static HUD radar border (75, 50) & crosshair (320, 180) vs moving textured (440, 90) vs moving flat wall (440, 270)
        float hudRadarVal = sampleMaskAt(75, 50);
        float hudCrossVal = sampleMaskAt(320, 180);
        float movingTexVal = sampleMaskAt(440, 90);
        float movingFlatVal = sampleMaskAt(440, 270);
        dx.Context()->Unmap(stgHud.Get(), 0);

        if (hudRadarVal < 0.70f || hudCrossVal < 0.70f || movingTexVal >= 0.15f || movingFlatVal >= 0.05f) {
            AW_LOG_ERROR("FAIL: Test 3/3b HUD Mask failed (radar=%.3f, cross=%.3f, movingTex=%.3f, flatWall=%.3f)",
                         hudRadarVal, hudCrossVal, movingTexVal, movingFlatVal);
            return 1;
        }
        AW_LOG_INFO("[PASS] Test 3 & 3b: HUD Mask (radar=%.3f, cross=%.3f > 0.70 | tex=%.3f < 0.15 | flatWall=%.3f < 0.05).",
                    hudRadarVal, hudCrossVal, movingTexVal, movingFlatVal);
    }

    // Test 4: Render Pass A across all 4 Edge Fill Modes + all 5 Debug View Modes + GPU Timestamp Queries
    {
        D3D11_TEXTURE2D_DESC outDesc{};
        outDesc.Width = W;
        outDesc.Height = H;
        outDesc.MipLevels = 1;
        outDesc.ArraySize = 1;
        outDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        outDesc.SampleDesc.Count = 1;
        outDesc.Usage = D3D11_USAGE_DEFAULT;
        outDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        ComPtr<ID3D11Texture2D> outTex;
        ComPtr<ID3D11RenderTargetView> outRtv;
        dx.Device()->CreateTexture2D(&outDesc, nullptr, &outTex);
        dx.Device()->CreateRenderTargetView(outTex.Get(), nullptr, &outRtv);

        const int64_t nowQpc4 = QpcNow();
        for (int ef = 0; ef < 5; ++ef) {
            for (int dv = 0; dv < 7; ++dv) {
                cfg.edgeFillMode = static_cast<EdgeFillMode>(ef);
                cfg.debugView = static_cast<DebugViewMode>(dv);
                cfg.overlayCrosshairEnabled = true;

                profiler.BeginFrame(dx.Context());
                pipeline.RenderReprojected(
                    dx.Context(),
                    outRtv.Get(),
                    W, H,
                    0.08f, -0.04f,
                    0.0f, 0.0f, nowQpc4,
                    cfg,
                    uvBounds,
                    &profiler);
                profiler.EndFrame(dx.Context());
                dx.Context()->Flush();
                Sleep(2);
                profiler.CollectAvailableResults(dx.Context());
            }
        }

        if (profiler.LatestTimings().reprojectMs <= 0.0f) {
            AW_LOG_ERROR("FAIL: GPU Timestamp Query returned %.4f ms", profiler.LatestTimings().reprojectMs);
            return 1;
        }
        AW_LOG_INFO("[PASS] Test 4: All 5 Edge Fill Modes & 7 Debug Views rendered; GPU Reproject=%.4f ms.",
                    profiler.LatestTimings().reprojectMs);
    }

    // Test 5: Config JSON serialization round-trip
    {
        AsyncWarpConfig c1{};
        c1.warpMode = WarpMode::Planar2D;
        c1.horizontalFovDeg = 103.5f;
        c1.samplingMode = SamplingMode::Bilinear;
        c1.timestampSource = TimestampSource::ArrivalQpc;
        c1.latencyCompensationMs = -2.5f;
        c1.historyTtlMs = 310.0f;
        c1.edgeFillMode = EdgeFillMode::DitheredBlend;
        c1.hudMaskThreshold = 0.62f;
        c1.overscanEnabled = true;
        c1.overscanMarginPct = 7.5f;
        c1.debugView = DebugViewMode::ABSplitScreen;
        c1.motionMode = MotionReprojectionMode::Async25DDepth;
        c1.extrapolationStrength = 0.72f;
        c1.wasdBrakeMs = 14.5f;
        c1.disocclusionThreshold = 0.24f;

        const std::string json = ConfigStore::SerializeJson(c1);
        AsyncWarpConfig c2{};
        if (!ConfigStore::DeserializeJson(json, c2) || !(c1 == c2)) {
            AW_LOG_ERROR("FAIL: Config JSON round-trip mismatch");
            return 1;
        }
        AW_LOG_INFO("[PASS] Test 5: Config JSON serialization round-trip verified.");
    }

    // Test 6: RawInput QPC-windowed delta accumulation
    {
        RawInputManager ri;
        const int64_t t0 = QpcNow();
        const int64_t t1 = t0 + MsToQpc(5.0);
        const int64_t t2 = t0 + MsToQpc(12.0);
        const int64_t t3 = t0 + MsToQpc(18.0);
        ri.InjectSyntheticPacket(t0 + MsToQpc(2.0), 10, -4);
        ri.InjectSyntheticPacket(t1 + MsToQpc(3.0), 15, 2);
        ri.InjectSyntheticPacket(t2 + MsToQpc(2.0), 7, -1);

        MouseDelta between = ri.QueryDeltaBetween(t1, t2);
        MouseDelta sinceT1 = ri.QueryDeltaSince(t1);
        MouseDelta sinceT3 = ri.QueryDeltaSince(t3);
        if (between.dx != 15 || between.dy != 2 || sinceT1.dx != 22 || sinceT1.dy != 1 || sinceT3.dx != 0) {
            AW_LOG_ERROR("FAIL: RawInput QPC windowing mismatch (between=%d,%d sinceT1=%d,%d)",
                         between.dx, between.dy, sinceT1.dx, sinceT1.dy);
            return 1;
        }
        AW_LOG_INFO("[PASS] Test 6: RawInput QPC-windowed delta queries verified.");
    }

    // Test 7: Catmull-Rom 5-Tap & Bilinear 1:1 Identity Sharpness Check at delta=(0,0)
    {
        std::vector<uint32_t> srcPixels(W * H, 0);
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                uint8_t v = ((x + y) & 1) ? 235 : 25;
                if (x % 16 == 0 || y % 16 == 0) v = 250;
                srcPixels[y * W + x] = (0xFFu << 24) | (static_cast<uint32_t>(v) << 16) |
                                       (static_cast<uint32_t>(v) << 8) | static_cast<uint32_t>(v);
            }
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{ srcPixels.data(), W * 4u, 0 };
        ComPtr<ID3D11Texture2D> srcTex;
        dx.Device()->CreateTexture2D(&td, &init, &srcTex);

        AsyncWarpConfig idCfg{};
        idCfg.debugView = DebugViewMode::FinalOutput;
        idCfg.hudMaskEnabled = false;
        idCfg.overlayCrosshairEnabled = false;
        const int64_t tNow7 = QpcNow();
        pipeline.ProcessNewGameFrame(dx.Context(), srcTex.Get(), 0, 0, tNow7 - MsToQpc(33.333), tNow7, 0.033f, idCfg, uvBounds, 0.022f, &profiler);

        D3D11_TEXTURE2D_DESC outDesc{};
        outDesc.Width = W; outDesc.Height = H; outDesc.MipLevels = 1; outDesc.ArraySize = 1;
        outDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; outDesc.SampleDesc.Count = 1;
        outDesc.Usage = D3D11_USAGE_DEFAULT; outDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> outTex;
        ComPtr<ID3D11RenderTargetView> outRtv;
        dx.Device()->CreateTexture2D(&outDesc, nullptr, &outTex);
        dx.Device()->CreateRenderTargetView(outTex.Get(), nullptr, &outRtv);

        D3D11_TEXTURE2D_DESC stgDesc = outDesc;
        stgDesc.Usage = D3D11_USAGE_STAGING;
        stgDesc.BindFlags = 0;
        stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stgTex;
        dx.Device()->CreateTexture2D(&stgDesc, nullptr, &stgTex);

        int maxErrBoth = 0;
        for (int sm = 0; sm < 2; ++sm) {
            idCfg.samplingMode = static_cast<SamplingMode>(sm);
            pipeline.RenderReprojected(dx.Context(), outRtv.Get(), W, H, 0.0f, 0.0f, 0.0f, 0.0f, tNow7, idCfg, uvBounds, &profiler);
            dx.Context()->CopyResource(stgTex.Get(), outTex.Get());
            dx.Context()->Flush();

            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(dx.Context()->Map(stgTex.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                AW_LOG_ERROR("FAIL: Test 7 map staging");
                return 1;
            }
            for (uint32_t y = 2; y < H - 2; ++y) {
                const auto* row = reinterpret_cast<const uint32_t*>(
                    static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch);
                for (uint32_t x = 2; x < W - 2; ++x) {
                    const uint32_t pOut = row[x];
                    const uint32_t pSrc = srcPixels[y * W + x];
                    for (int ch = 0; ch < 3; ++ch) {
                        const int d = std::abs(static_cast<int>((pOut >> (ch * 8)) & 0xFF) -
                                               static_cast<int>((pSrc >> (ch * 8)) & 0xFF));
                        maxErrBoth = (std::max)(maxErrBoth, d);
                    }
                }
            }
            dx.Context()->Unmap(stgTex.Get(), 0);
        }

        if (maxErrBoth > 1) {
            AW_LOG_ERROR("FAIL: Test 7 1:1 identity sharpness failed (maxChannelErr=%d > 1)", maxErrBoth);
            return 1;
        }
        AW_LOG_INFO("[PASS] Test 7: Catmull-Rom 5-Tap & Bilinear 1:1 identity verified (maxErr=%d/255).", maxErrBoth);
    }

    // Test 8: HUD Ghost Eradication & Solid HUD Interior Fill
    {
        auto createSolidRadarScene = [&](float shiftX) -> ComPtr<ID3D11Texture2D> {
            std::vector<uint32_t> pixels(W * H, 0);
            for (uint32_t y = 0; y < H; ++y) {
                for (uint32_t x = 0; x < W; ++x) {
                    float rF = 0.278f, gF = 0.322f, bF = 0.380f; // Flat bottom wall [71, 82, 97]
                    if (y < 230) {
                        const float sx = static_cast<float>(x) - shiftX;
                        const float sy = static_cast<float>(y);
                        const float v1 = 0.5f + 0.5f * std::sin(sx * 0.14f) * std::cos(sy * 0.14f);
                        const float chk = ((static_cast<int>(std::floor(sx / 22.0f)) +
                                            static_cast<int>(std::floor(sy / 22.0f))) & 1) ? 0.20f : 0.0f;
                        const float lum = std::clamp(0.25f + 0.50f * v1 + chk, 0.10f, 0.95f);
                        rF = lum * 0.35f;
                        gF = lum * 0.52f;
                        bF = std::clamp(0.55f + lum * 0.43f, 0.0f, 1.0f); // Strongly blue world (B > R + 40)
                    }
                    // Large solid-filled radar box (220..290, 150..194) + yellow border
                    const bool inRadar = (x >= 220 && x < 290 && y >= 150 && y < 194);
                    const bool isRadarBorder = inRadar && (x <= 222 || x >= 287 || y <= 152 || y >= 191);
                    const bool isCrosshair = ((std::abs(static_cast<int>(x) - 320) <= 10 && std::abs(static_cast<int>(y) - 180) <= 1) ||
                                              (std::abs(static_cast<int>(y) - 180) <= 10 && std::abs(static_cast<int>(x) - 320) <= 1));
                    if (isRadarBorder || isCrosshair) {
                        rF = 250.0f / 255.0f; gF = 220.0f / 255.0f; bF = 40.0f / 255.0f;
                    } else if (inRadar) {
                        rF = 18.0f / 255.0f; gF = 24.0f / 255.0f; bF = 34.0f / 255.0f;
                    }
                    uint8_t r = static_cast<uint8_t>(std::clamp(rF * 255.0f, 0.0f, 255.0f));
                    uint8_t g = static_cast<uint8_t>(std::clamp(gF * 255.0f, 0.0f, 255.0f));
                    uint8_t b = static_cast<uint8_t>(std::clamp(bF * 255.0f, 0.0f, 255.0f));
                    pixels[y * W + x] = (0xFFu << 24) | (static_cast<uint32_t>(r) << 16) |
                                        (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
                }
            }
            D3D11_TEXTURE2D_DESC td{};
            td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{ pixels.data(), W * 4u, 0 };
            ComPtr<ID3D11Texture2D> tex;
            dx.Device()->CreateTexture2D(&td, &init, &tex);
            return tex;
        };

        AsyncWarpConfig cfg8{};
        cfg8.horizontalFovDeg = 90.0f;
        cfg8.hudMaskEnabled = true;
        cfg8.hudMaskThreshold = 0.45f;
        cfg8.historyCacheEnabled = true;
        cfg8.historyCacheHalfRes = false;
        cfg8.historyTtlMs = 250.0f;
        cfg8.edgeFillMode = EdgeFillMode::PullPushInpaint;
        cfg8.debugView = DebugViewMode::FinalOutput;
        cfg8.overlayCrosshairEnabled = false;

        pipeline.ClearHudMask(dx.Context());
        const int64_t tBase8 = QpcNow();
        int64_t lastQpc8 = tBase8;
        for (int step = 0; step < 15; ++step) {
            auto tex = createSolidRadarScene(-20.0f * static_cast<float>(step));
            const int64_t prevQpc = tBase8 + MsToQpc(static_cast<double>(step - 1) * 33.333);
            const int64_t currQpc = tBase8 + MsToQpc(static_cast<double>(step) * 33.333);
            lastQpc8 = currQpc;
            pipeline.ProcessNewGameFrame(
                dx.Context(), tex.Get(), (step == 0) ? 0 : 160, 0,
                prevQpc, currQpc, 0.033f, cfg8, uvBounds, 0.022f, &profiler);
        }

        // Check filled solid radar interior (255, 172) and moving flat wall (440, 270)
        ID3D11Texture2D* hudTex8 = pipeline.HudMaskTexture();
        D3D11_TEXTURE2D_DESC hd8{};
        hudTex8->GetDesc(&hd8);
        hd8.Usage = D3D11_USAGE_STAGING; hd8.BindFlags = 0; hd8.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stgHud8;
        dx.Device()->CreateTexture2D(&hd8, nullptr, &stgHud8);
        dx.Context()->CopyResource(stgHud8.Get(), hudTex8);
        dx.Context()->Flush();

        auto halfToFloat8 = [](uint16_t h) -> float {
            uint32_t sign = (h >> 15) & 1u;
            uint32_t exp = (h >> 10) & 0x1Fu;
            uint32_t mant = h & 0x3FFu;
            if (exp == 0) return 0.0f;
            uint32_t fBits = (sign << 31) | ((exp + 112) << 23) | (mant << 13);
            float out = 0.0f;
            std::memcpy(&out, &fBits, sizeof(out));
            return out;
        };
        D3D11_MAPPED_SUBRESOURCE mapHud8{};
        dx.Context()->Map(stgHud8.Get(), 0, D3D11_MAP_READ, 0, &mapHud8);
        auto sampleMask8 = [&](uint32_t fx, uint32_t fy) -> float {
            const auto* row = reinterpret_cast<const uint16_t*>(
                static_cast<const uint8_t*>(mapHud8.pData) + (fy / 2) * mapHud8.RowPitch);
            return halfToFloat8(row[fx / 2]);
        };
        const float solidRadarCenter = sampleMask8(255, 172);
        const float flatWall8 = sampleMask8(440, 270);
        dx.Context()->Unmap(stgHud8.Get(), 0);

        if (solidRadarCenter < 0.70f || flatWall8 >= 0.05f) {
            AW_LOG_ERROR("FAIL: Test 8 HUD solid interior failed (center=%.3f, flatWall=%.3f)",
                         solidRadarCenter, flatWall8);
            return 1;
        }

        // Warp +15 px right (+0.046875 rad yaw) and verify ghost pixel (212, 172) shows blue world, NOT radar
        D3D11_TEXTURE2D_DESC outDesc8{};
        outDesc8.Width = W; outDesc8.Height = H; outDesc8.MipLevels = 1; outDesc8.ArraySize = 1;
        outDesc8.Format = DXGI_FORMAT_B8G8R8A8_UNORM; outDesc8.SampleDesc.Count = 1;
        outDesc8.Usage = D3D11_USAGE_DEFAULT; outDesc8.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> outTex8;
        ComPtr<ID3D11RenderTargetView> outRtv8;
        dx.Device()->CreateTexture2D(&outDesc8, nullptr, &outTex8);
        dx.Device()->CreateRenderTargetView(outTex8.Get(), nullptr, &outRtv8);

        D3D11_TEXTURE2D_DESC stgDesc8 = outDesc8;
        stgDesc8.Usage = D3D11_USAGE_STAGING; stgDesc8.BindFlags = 0; stgDesc8.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stgOut8;
        dx.Device()->CreateTexture2D(&stgDesc8, nullptr, &stgOut8);

        pipeline.RenderReprojected(
            dx.Context(), outRtv8.Get(), W, H,
            0.046875f, 0.0f, 0.0f, 0.0f, lastQpc8 + MsToQpc(16.0),
            cfg8, uvBounds, &profiler);
        dx.Context()->CopyResource(stgOut8.Get(), outTex8.Get());
        dx.Context()->Flush();

        D3D11_MAPPED_SUBRESOURCE mapOut8{};
        dx.Context()->Map(stgOut8.Get(), 0, D3D11_MAP_READ, 0, &mapOut8);
        const auto* ghostRow = reinterpret_cast<const uint32_t*>(
            static_cast<const uint8_t*>(mapOut8.pData) + 172u * mapOut8.RowPitch);
        const uint32_t ghostPx = ghostRow[212];
        dx.Context()->Unmap(stgOut8.Get(), 0);

        const int gB = static_cast<int>(ghostPx & 0xFFu);
        const int gG = static_cast<int>((ghostPx >> 8) & 0xFFu);
        const int gR = static_cast<int>((ghostPx >> 16) & 0xFFu);
        if (gB <= gR + 30) {
            AW_LOG_ERROR("FAIL: Test 8 HUD ghost detected at (212,172): RGB=(%d,%d,%d)", gR, gG, gB);
            return 1;
        }
        AW_LOG_INFO("[PASS] Test 8: HUD solid interior=%.3f (>0.70), flatWall=%.3f (<0.05), ghost@(212,172) RGB=(%d,%d,%d) is true blue world.",
                    solidRadarCenter, flatWall8, gR, gG, gB);
    }

    // Test 9: Automatic Latency Calibrator (48.5 ms & 72.0 ms injected ground truth)
    {
        auto runLatencyCase = [&](float trueLatMs) -> bool {
            RawInputManager ri9;
            const int64_t tStart = QpcNow();
            for (int ms = -150; ms <= 950; ++ms) {
                const double tMs = static_cast<double>(ms);
                double vel = 6.0 * std::sin(tMs * 0.025) + 4.0 * std::cos(tMs * 0.061);
                if (ms > 280 && ms < 420) {
                    vel += 8.0;
                }
                const int32_t dx = static_cast<int32_t>(std::lround(vel));
                ri9.InjectSyntheticPacket(tStart + MsToQpc(tMs), dx, 0);
            }

            LatencyCalibrator latCalib;
            latCalib.Reset(8.0f);
            constexpr float kDegPerCount = 0.022f;
            for (int f = 1; f <= 24; ++f) {
                const int64_t prevQpc = tStart + MsToQpc(static_cast<double>(f - 1) * 33.333);
                const int64_t currQpc = tStart + MsToQpc(static_cast<double>(f) * 33.333);
                const int64_t shiftQpc = MsToQpc(static_cast<double>(trueLatMs));
                const MouseDelta gtMouse = ri9.QueryDeltaBetween(prevQpc - shiftQpc, currQpc - shiftQpc);
                const float flowYawDeg = static_cast<float>(gtMouse.dx) * kDegPerCount;
                latCalib.ProcessObservation(
                    ri9, prevQpc, currQpc, flowYawDeg, 0.0f,
                    kDegPerCount, 90.0f, W, false, true, false);
            }

            const LatencyReport& rep = latCalib.Report();
            const float errMs = std::abs(rep.autoLatencyMs - trueLatMs);
            if (errMs > 2.0f || rep.snapErrorRmsPx >= 1.0f) {
                AW_LOG_ERROR("FAIL: Test 9 LatencyCalibrator true=%.1fms -> got=%.2fms (err=%.2fms, rms=%.3fpx)",
                             trueLatMs, rep.autoLatencyMs, errMs, rep.snapErrorRmsPx);
                return false;
            }
            AW_LOG_INFO("[PASS] Test 9 (%.1f ms): AutoLatency=%.2f ms (err=%.2f ms), RMS=%.3f px.",
                        trueLatMs, rep.autoLatencyMs, errMs, rep.snapErrorRmsPx);
            return true;
        };

        if (!runLatencyCase(48.5f) || !runLatencyCase(72.0f)) {
            return 1;
        }
    }

    // Test 10: 6-Frame History Ring + 5-Level Pull-Push Inpainting (Zero Black Holes & GPU < 0.25 ms)
    {
        AsyncWarpConfig cfg10{};
        cfg10.horizontalFovDeg = 90.0f;
        cfg10.hudMaskEnabled = true;
        cfg10.hudMaskThreshold = 0.45f;
        cfg10.historyCacheEnabled = true;
        cfg10.historyCacheHalfRes = false;
        cfg10.historyTtlMs = 250.0f;
        cfg10.edgeFillMode = EdgeFillMode::PullPushInpaint;
        cfg10.debugView = DebugViewMode::FinalOutput;
        cfg10.overlayCrosshairEnabled = false;

        D3D11_TEXTURE2D_DESC outDesc10{};
        outDesc10.Width = W; outDesc10.Height = H; outDesc10.MipLevels = 1; outDesc10.ArraySize = 1;
        outDesc10.Format = DXGI_FORMAT_B8G8R8A8_UNORM; outDesc10.SampleDesc.Count = 1;
        outDesc10.Usage = D3D11_USAGE_DEFAULT; outDesc10.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> outTex10;
        ComPtr<ID3D11RenderTargetView> outRtv10;
        dx.Device()->CreateTexture2D(&outDesc10, nullptr, &outTex10);
        dx.Device()->CreateRenderTargetView(outTex10.Get(), nullptr, &outRtv10);

        D3D11_TEXTURE2D_DESC stgDesc10 = outDesc10;
        stgDesc10.Usage = D3D11_USAGE_STAGING; stgDesc10.BindFlags = 0; stgDesc10.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stgTex10;
        dx.Device()->CreateTexture2D(&stgDesc10, nullptr, &stgTex10);

        pipeline.ClearHudMask(dx.Context());
        const int64_t tBase10 = QpcNow();
        float bestPullPushMs10 = 999.0f;
        GpuPassTimings bestTimings10{};
        for (int step = 0; step < 12; ++step) {
            // Pan left (shiftX > 0, dx < 0) so earlier ring slots cover future +deltaYaw look-right edges
            auto tex = createPatternTex(20.0f * static_cast<float>(step), 0.0f, true);
            const int64_t prevQpc = tBase10 + MsToQpc(static_cast<double>(step - 1) * 33.333);
            const int64_t currQpc = tBase10 + MsToQpc(static_cast<double>(step) * 33.333);
            const bool profileThisFrame = (step >= 6);
            if (profileThisFrame) {
                profiler.BeginFrame(dx.Context());
            }
            pipeline.ProcessNewGameFrame(
                dx.Context(), tex.Get(), (step == 0) ? 0 : -160, 0,
                prevQpc, currQpc, 0.033f, cfg10, uvBounds, 0.022f, &profiler);
            if (profileThisFrame) {
                pipeline.RenderReprojected(
                    dx.Context(), outRtv10.Get(), W, H,
                    0.20f, 0.0f, 0.0f, 0.0f, currQpc + MsToQpc(16.0),
                    cfg10, uvBounds, &profiler);
                profiler.EndFrame(dx.Context());
                dx.Context()->Flush();
                Sleep(2);
                profiler.CollectAvailableResults(dx.Context());
                const GpuPassTimings& curT = profiler.LatestTimings();
                if (curT.inpaintPullPushMs > 0.0f && curT.inpaintPullPushMs < bestPullPushMs10) {
                    bestPullPushMs10 = curT.inpaintPullPushMs;
                    bestTimings10 = curT;
                }
            }
        }

        dx.Context()->CopyResource(stgTex10.Get(), outTex10.Get());
        dx.Context()->Flush();
        D3D11_MAPPED_SUBRESOURCE map10{};
        dx.Context()->Map(stgTex10.Get(), 0, D3D11_MAP_READ, 0, &map10);
        uint32_t blackPixels = 0;
        for (uint32_t y = 0; y < H; ++y) {
            const auto* row = reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(map10.pData) + y * map10.RowPitch);
            for (uint32_t x = 0; x < W; ++x) {
                const uint32_t px = row[x];
                if ((px & 0x00FFFFFFu) == 0u) {
                    ++blackPixels;
                }
            }
        }
        dx.Context()->Unmap(stgTex10.Get(), 0);

        if (blackPixels > 0 || bestTimings10.inpaintPullPushMs <= 0.0f || bestTimings10.inpaintPullPushMs >= 0.25f) {
            AW_LOG_ERROR("FAIL: Test 10 HistoryRing + PullPush failed (blackPx=%u, pullPushMs=%.4f)",
                         blackPixels, bestTimings10.inpaintPullPushMs);
            return 1;
        }
        AW_LOG_INFO("[PASS] Test 10: HistoryRing + PullPushInpaint zero black holes | OpticalFlow=%.4f ms, HudMask=%.4f ms, HistoryRing=%.4f ms, PullPush=%.4f ms, Reproject=%.4f ms.",
                    bestTimings10.opticalFlowMs, bestTimings10.hudMaskMs, bestTimings10.historyCacheMs, bestTimings10.inpaintPullPushMs, bestTimings10.reprojectMs);
    }

    // Test 11: Universal Translucent HUD Interior Fill & Ghost Eradication (No Manual HUD Boxes)
    {
        auto createTranslucentRadarScene = [&](float shiftX) -> ComPtr<ID3D11Texture2D> {
            std::vector<uint32_t> pixels(W * H, 0);
            for (uint32_t y = 0; y < H; ++y) {
                for (uint32_t x = 0; x < W; ++x) {
                    float rF = 0.278f, gF = 0.322f, bF = 0.380f; // Flat bottom wall [71, 82, 97]
                    if (y < 230) {
                        const float sx = static_cast<float>(x) - shiftX;
                        const float sy = static_cast<float>(y);
                        const float v1 = 0.5f + 0.5f * std::sin(sx * 0.14f) * std::cos(sy * 0.14f);
                        const float chk = ((static_cast<int>(std::floor(sx / 22.0f)) +
                                            static_cast<int>(std::floor(sy / 22.0f))) & 1) ? 0.20f : 0.0f;
                        const float lum = std::clamp(0.25f + 0.50f * v1 + chk, 0.10f, 0.95f);
                        rF = lum * 0.35f;
                        gF = lum * 0.52f;
                        bF = std::clamp(0.55f + lum * 0.43f, 0.0f, 1.0f);
                    }
                    const bool inRadar = (x >= 220 && x < 290 && y >= 150 && y < 194);
                    const bool isRadarBorder = inRadar && (x <= 222 || x >= 287 || y <= 152 || y >= 191);
                    const bool isCrosshair = ((std::abs(static_cast<int>(x) - 320) <= 10 && std::abs(static_cast<int>(y) - 180) <= 1) ||
                                              (std::abs(static_cast<int>(y) - 180) <= 10 && std::abs(static_cast<int>(x) - 320) <= 1));
                    if (isRadarBorder || isCrosshair) {
                        rF = 250.0f / 255.0f; gF = 220.0f / 255.0f; bF = 40.0f / 255.0f;
                    } else if (inRadar) {
                        // 50%-alpha translucent HUD tint blended over live moving background
                        const float tintR = 0.04f, tintG = 0.06f, tintB = 0.09f;
                        rF = 0.5f * tintR + 0.5f * rF;
                        gF = 0.5f * tintG + 0.5f * gF;
                        bF = 0.5f * tintB + 0.5f * bF;
                    }
                    uint8_t r = static_cast<uint8_t>(std::clamp(rF * 255.0f, 0.0f, 255.0f));
                    uint8_t g = static_cast<uint8_t>(std::clamp(gF * 255.0f, 0.0f, 255.0f));
                    uint8_t b = static_cast<uint8_t>(std::clamp(bF * 255.0f, 0.0f, 255.0f));
                    pixels[y * W + x] = (0xFFu << 24) | (static_cast<uint32_t>(r) << 16) |
                                        (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
                }
            }
            D3D11_TEXTURE2D_DESC td{};
            td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{ pixels.data(), W * 4u, 0 };
            ComPtr<ID3D11Texture2D> tex;
            dx.Device()->CreateTexture2D(&td, &init, &tex);
            return tex;
        };

        AsyncWarpConfig cfg11{};
        cfg11.horizontalFovDeg = 90.0f;
        cfg11.hudMaskEnabled = true;
        cfg11.hudMaskThreshold = 0.45f;
        cfg11.historyCacheEnabled = true;
        cfg11.historyCacheHalfRes = false;
        cfg11.historyTtlMs = 250.0f;
        cfg11.edgeFillMode = EdgeFillMode::PullPushInpaint;
        cfg11.debugView = DebugViewMode::FinalOutput;
        cfg11.overlayCrosshairEnabled = false;

        pipeline.ClearHudMask(dx.Context());
        pipeline.ClearHistoryCache(dx.Context());
        const int64_t tBase11 = QpcNow();
        int64_t lastQpc11 = tBase11;
        for (int step = 0; step < 15; ++step) {
            auto tex = createTranslucentRadarScene(-20.0f * static_cast<float>(step));
            const int64_t prevQpc = tBase11 + MsToQpc(static_cast<double>(step - 1) * 33.333);
            const int64_t currQpc = tBase11 + MsToQpc(static_cast<double>(step) * 33.333);
            lastQpc11 = currQpc;
            pipeline.ProcessNewGameFrame(
                dx.Context(), tex.Get(), (step == 0) ? 0 : 160, 0,
                prevQpc, currQpc, 0.033f, cfg11, uvBounds, 0.022f, &profiler);
        }

        ID3D11Texture2D* hudTex11 = pipeline.HudMaskTexture();
        D3D11_TEXTURE2D_DESC hd11{};
        hudTex11->GetDesc(&hd11);
        hd11.Usage = D3D11_USAGE_STAGING; hd11.BindFlags = 0; hd11.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stgHud11;
        dx.Device()->CreateTexture2D(&hd11, nullptr, &stgHud11);
        dx.Context()->CopyResource(stgHud11.Get(), hudTex11);
        dx.Context()->Flush();

        auto halfToFloat11 = [](uint16_t h) -> float {
            uint32_t sign = (h >> 15) & 1u;
            uint32_t exp = (h >> 10) & 0x1Fu;
            uint32_t mant = h & 0x3FFu;
            if (exp == 0) return 0.0f;
            uint32_t fBits = (sign << 31) | ((exp + 112) << 23) | (mant << 13);
            float out = 0.0f;
            std::memcpy(&out, &fBits, sizeof(out));
            return out;
        };
        D3D11_MAPPED_SUBRESOURCE mapHud11{};
        dx.Context()->Map(stgHud11.Get(), 0, D3D11_MAP_READ, 0, &mapHud11);
        auto sampleMask11 = [&](uint32_t fx, uint32_t fy) -> float {
            const auto* row = reinterpret_cast<const uint16_t*>(
                static_cast<const uint8_t*>(mapHud11.pData) + (fy / 2) * mapHud11.RowPitch);
            return halfToFloat11(row[fx / 2]);
        };
        const float translucentCenter = sampleMask11(255, 172);
        const float borderL11 = sampleMask11(221, 172);
        const float borderR11 = sampleMask11(288, 172);
        const float borderU11 = sampleMask11(255, 151);
        const float borderD11 = sampleMask11(255, 192);
        const float flatWall11 = sampleMask11(440, 270);
        dx.Context()->Unmap(stgHud11.Get(), 0);

        if (translucentCenter <= 0.65f || flatWall11 >= 0.05f) {
            AW_LOG_ERROR("FAIL: Test 11 Translucent HUD interior failed (center=%.3f <= 0.65 | borders L=%.3f R=%.3f U=%.3f D=%.3f | flatWall=%.3f >= 0.05)",
                         translucentCenter, borderL11, borderR11, borderU11, borderD11, flatWall11);
            return 1;
        }

        D3D11_TEXTURE2D_DESC outDesc11{};
        outDesc11.Width = W; outDesc11.Height = H; outDesc11.MipLevels = 1; outDesc11.ArraySize = 1;
        outDesc11.Format = DXGI_FORMAT_B8G8R8A8_UNORM; outDesc11.SampleDesc.Count = 1;
        outDesc11.Usage = D3D11_USAGE_DEFAULT; outDesc11.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> outTex11;
        ComPtr<ID3D11RenderTargetView> outRtv11;
        dx.Device()->CreateTexture2D(&outDesc11, nullptr, &outTex11);
        dx.Device()->CreateRenderTargetView(outTex11.Get(), nullptr, &outRtv11);
        D3D11_TEXTURE2D_DESC stgDesc11 = outDesc11;
        stgDesc11.Usage = D3D11_USAGE_STAGING; stgDesc11.BindFlags = 0; stgDesc11.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stgOut11;
        dx.Device()->CreateTexture2D(&stgDesc11, nullptr, &stgOut11);

        pipeline.RenderReprojected(
            dx.Context(), outRtv11.Get(), W, H,
            0.046875f, 0.0f, 0.0f, 0.0f, lastQpc11 + MsToQpc(16.0),
            cfg11, uvBounds, &profiler);
        dx.Context()->CopyResource(stgOut11.Get(), outTex11.Get());
        dx.Context()->Flush();

        D3D11_MAPPED_SUBRESOURCE mapOut11{};
        dx.Context()->Map(stgOut11.Get(), 0, D3D11_MAP_READ, 0, &mapOut11);
        const auto* ghostRow11 = reinterpret_cast<const uint32_t*>(
            static_cast<const uint8_t*>(mapOut11.pData) + 172u * mapOut11.RowPitch);
        const uint32_t ghostPx11 = ghostRow11[212];
        dx.Context()->Unmap(stgOut11.Get(), 0);
        const int gB11 = static_cast<int>(ghostPx11 & 0xFFu);
        const int gG11 = static_cast<int>((ghostPx11 >> 8) & 0xFFu);
        const int gR11 = static_cast<int>((ghostPx11 >> 16) & 0xFFu);
        if (gB11 <= gR11 + 30) {
            AW_LOG_ERROR("FAIL: Test 11 translucent HUD ghost detected at (212,172): RGB=(%d,%d,%d)", gR11, gG11, gB11);
            return 1;
        }
        AW_LOG_INFO("[PASS] Test 11: Translucent 50%% HUD interior=%.3f (>0.65), flatWall=%.3f (<0.05), ghost@(212,172) RGB=(%d,%d,%d).",
                    translucentCenter, flatWall11, gR11, gG11, gB11);
    }

    // Test 12: Dense Residual Flow + HUD Zeroing + GPU Budget + WASD Braking
    {
        auto evalWorldPattern = [](float wx, float wy) -> uint32_t {
            const float v1 = 0.5f + 0.5f * std::sin(wx * 0.13f) * std::cos(wy * 0.11f);
            const float v2 = 0.5f + 0.5f * std::sin(wx * 0.047f + wy * 0.061f);
            const float chk = ((static_cast<int>(std::floor(wx / 18.0f)) +
                                static_cast<int>(std::floor(wy / 18.0f))) & 1) ? 0.22f : 0.0f;
            const float lum = std::clamp(0.18f + 0.45f * v1 + 0.22f * v2 + chk, 0.05f, 0.96f);
            const uint8_t r = static_cast<uint8_t>(std::clamp(lum * 210.0f, 0.0f, 255.0f));
            const uint8_t g = static_cast<uint8_t>(std::clamp(lum * 225.0f, 0.0f, 255.0f));
            const uint8_t b = static_cast<uint8_t>(std::clamp(lum * 240.0f, 0.0f, 255.0f));
            return (0xFFu << 24) | (static_cast<uint32_t>(r) << 16) |
                   (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
        };

        const float dYawRad = 160.0f * 0.022f * 3.14159265f / 180.0f;
        const float cy = std::cos(dYawRad);
        const float sy = std::sin(dYawRad);
        const float tanH = 1.0f; // fov 90
        const float tanV = static_cast<float>(H) / static_cast<float>(W);

        auto buildWarpTestFrame = [&](bool applyYawAndStrafe, float worldPanPx) -> ComPtr<ID3D11Texture2D> {
            std::vector<uint32_t> pixels(W * H, 0);
            for (uint32_t y = 0; y < H; ++y) {
                for (uint32_t x = 0; x < W; ++x) {
                    // Static high-contrast corner HUD patch (40..110, 30..70)
                    if (x >= 40 && x < 110 && y >= 30 && y < 70) {
                        const uint8_t stripe = ((x + y) % 8 < 4) ? 245 : 40;
                        pixels[y * W + x] = (0xFFu << 24) | (static_cast<uint32_t>(stripe) << 16) |
                                            (200u << 8) | 30u;
                        continue;
                    }
                    const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(W);
                    const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(H);
                    const float ndcX = u * 2.0f - 1.0f;
                    const float ndcY = 1.0f - v * 2.0f;
                    float dxR = ndcX * tanH;
                    float dyR = ndcY * tanV;
                    float dzR = 1.0f;
                    if (applyYawAndStrafe) {
                        const float rx = dxR * cy + dzR * sy;
                        const float rz = -dxR * sy + dzR * cy;
                        dxR = rx;
                        dzR = rz;
                    }
                    const float uRot = ((dxR / dzR) / tanH) * 0.5f + 0.5f;
                    const float vRot = 0.5f - ((dyR / dzR) / tanV) * 0.5f;
                    // In Curr, near central pillar (x in [240..400], y in [80..280]) strafed -12 px horizontally,
                    // far side regions strafed -2 px relative to pure rotation (+12 px / +2 px in Prev lookup).
                    const bool nearPillar = (x >= 240 && x < 400 && y >= 80 && y < 280);
                    const float extraShift = applyYawAndStrafe ? (nearPillar ? 12.0f : 2.0f) : 0.0f;
                    const float sx = uRot * static_cast<float>(W) + extraShift - worldPanPx;
                    const float syCoord = vRot * static_cast<float>(H);
                    pixels[y * W + x] = evalWorldPattern(sx, syCoord);
                }
            }
            D3D11_TEXTURE2D_DESC td{};
            td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{ pixels.data(), W * 4u, 0 };
            ComPtr<ID3D11Texture2D> tex;
            dx.Device()->CreateTexture2D(&td, &init, &tex);
            return tex;
        };

        AsyncWarpConfig cfg12{};
        cfg12.horizontalFovDeg = 90.0f;
        cfg12.hudMaskEnabled = true;
        cfg12.hudMaskThreshold = 0.45f;
        cfg12.motionMode = MotionReprojectionMode::DenseResidualFlow;
        cfg12.debugView = DebugViewMode::FinalOutput;
        cfg12.historyCacheEnabled = false;

        // Warm up HUD mask over 8 rotated frames so corner HUD is locked before measuring flow
        pipeline.ClearHudMask(dx.Context());
        const int64_t tBase12 = QpcNow();
        for (int s = 0; s < 8; ++s) {
            auto texWarm = buildWarpTestFrame(false, 20.0f * static_cast<float>(s));
            pipeline.ProcessNewGameFrame(
                dx.Context(), texWarm.Get(), (s == 0) ? 0 : 160, 0,
                tBase12 + MsToQpc(static_cast<double>(s - 1) * 33.333),
                tBase12 + MsToQpc(static_cast<double>(s) * 33.333),
                0.033f, cfg12, uvBounds, 0.022f, &profiler);
        }

        // Now submit the exact Prev -> Curr pair (yaw + 12 px near pillar vs 2 px far wall)
        auto texPrev12 = buildWarpTestFrame(false, 0.0f);
        auto texCurr12 = buildWarpTestFrame(true, 0.0f);
        pipeline.ProcessNewGameFrame(
            dx.Context(), texPrev12.Get(), 0, 0,
            tBase12 + MsToQpc(300.0), tBase12 + MsToQpc(333.3),
            0.033f, cfg12, uvBounds, 0.022f, &profiler);
        pipeline.ProcessNewGameFrame(
            dx.Context(), texCurr12.Get(), 160, 0,
            tBase12 + MsToQpc(333.3), tBase12 + MsToQpc(366.6),
            0.033f, cfg12, uvBounds, 0.022f, &profiler);

        float bestDenseFlowMs12 = 999.0f;
        for (int r = 0; r < 3; ++r) {
            profiler.BeginFrame(dx.Context());
            pipeline.DispatchDenseResidualFlow(
                dx.Context(), dYawRad, 0.0f,
                tBase12 + MsToQpc(333.3), tBase12 + MsToQpc(366.6),
                0.033f, false, cfg12, uvBounds, &profiler);
            profiler.EndFrame(dx.Context());
            dx.Context()->Flush();
            Sleep(2);
            profiler.CollectAvailableResults(dx.Context());
            const float ms = profiler.LatestTimings().denseFlowMs;
            if (ms > 0.0f && ms < bestDenseFlowMs12) {
                bestDenseFlowMs12 = ms;
            }
        }

        std::array<DenseFlowGridSample, ReprojectionPipeline::kDenseGridCount> gridSamples12{};
        if (!pipeline.ReadbackDenseFlowGridSync(dx.Context(), gridSamples12)) {
            AW_LOG_ERROR("FAIL: Test 12 ReadbackDenseFlowGridSync failed");
            return 1;
        }

        // Check central near-pillar sample (col ~8, row ~4 => u~0.53, v~0.50, inside x=[240..400], y=[80..280])
        float pillarErrPx = 999.0f;
        for (const auto& gs : gridSamples12) {
            if (gs.u >= 0.44f && gs.u <= 0.56f && gs.v >= 0.40f && gs.v <= 0.60f) {
                const float flowPxX = gs.flowUvX * static_cast<float>(W);
                const float err = std::abs(flowPxX - 12.0f);
                pillarErrPx = (std::min)(pillarErrPx, err);
            }
        }

        // Also check HUD corner zeroing inside DenseFlowTexture (40..110, 30..70)
        ID3D11Texture2D* flowTex12 = pipeline.DenseFlowTexture();
        D3D11_TEXTURE2D_DESC fd12{};
        flowTex12->GetDesc(&fd12);
        fd12.Usage = D3D11_USAGE_STAGING; fd12.BindFlags = 0; fd12.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stgFlow12;
        dx.Device()->CreateTexture2D(&fd12, nullptr, &stgFlow12);
        dx.Context()->CopyResource(stgFlow12.Get(), flowTex12);
        dx.Context()->Flush();
        auto halfToFloat12 = [](uint16_t h) -> float {
            uint32_t sign = (h >> 15) & 1u;
            uint32_t exp = (h >> 10) & 0x1Fu;
            uint32_t mant = h & 0x3FFu;
            if (exp == 0) return 0.0f;
            uint32_t fBits = (sign << 31) | ((exp + 112) << 23) | (mant << 13);
            float out = 0.0f;
            std::memcpy(&out, &fBits, sizeof(out));
            return out;
        };
        D3D11_MAPPED_SUBRESOURCE mapFlow12{};
        dx.Context()->Map(stgFlow12.Get(), 0, D3D11_MAP_READ, 0, &mapFlow12);
        const uint32_t hx = (75u * fd12.Width) / W;
        const uint32_t hy = (50u * fd12.Height) / H;
        const auto* fRow12 = reinterpret_cast<const uint16_t*>(
            static_cast<const uint8_t*>(mapFlow12.pData) + hy * mapFlow12.RowPitch);
        const float hudFx = halfToFloat12(fRow12[hx * 4 + 0]) * static_cast<float>(W);
        const float hudFy = halfToFloat12(fRow12[hx * 4 + 1]) * static_cast<float>(H);
        const float hudFlowPx = std::sqrt(hudFx * hudFx + hudFy * hudFy);
        dx.Context()->Unmap(stgFlow12.Get(), 0);

        // Verify WASD release braking decay via RawInputManager + TranslationEstimator
        RawInputManager rawMove12;
        TranslationEstimator transEst12;
        std::vector<float> flatDepth12(80 * 45, 0.5f);
        std::array<DenseFlowGridSample, ReprojectionPipeline::kDenseGridCount> unitSamples12{};
        for (uint32_t r = 0; r < 9; ++r) {
            for (uint32_t c = 0; c < 16; ++c) {
                auto& s = unitSamples12[r * 16 + c];
                s.u = (c + 0.5f) / 16.0f;
                s.v = (r + 0.5f) / 9.0f;
                s.flowUvX = 0.02f;
                s.flowUvY = 0.0f;
                s.confidence = 0.9f;
            }
        }
        transEst12.UpdateFromFrameFlow(unitSamples12.data(), unitSamples12.size(), flatDepth12, 80, 45, 0.033f, false);
        const int64_t qHold = QpcNow();
        rawMove12.InjectSyntheticMoveKeys(RawInputManager::kMoveKeyD, qHold);
        const MoveInputState stHold = rawMove12.QueryMoveState(qHold + MsToQpc(4.0));
        const Translation3D predHold = transEst12.PredictExtrapolation(0.016f, 0.033f, 0.85f, 10.0f, stHold, false);
        rawMove12.InjectSyntheticMoveKeys(0, qHold + MsToQpc(5.0));
        const MoveInputState stRelEarly = rawMove12.QueryMoveState(qHold + MsToQpc(9.0));
        const MoveInputState stRelLate = rawMove12.QueryMoveState(qHold + MsToQpc(35.0));
        const Translation3D predRelEarly = transEst12.PredictExtrapolation(0.016f, 0.033f, 0.85f, 10.0f, stRelEarly, false);
        const Translation3D predRelLate = transEst12.PredictExtrapolation(0.016f, 0.033f, 0.85f, 10.0f, stRelLate, false);

        const bool brakeOk = stHold.wasdActive && !stRelEarly.wasdActive &&
                               (std::abs(predRelEarly.tx) < std::abs(predHold.tx)) &&
                               (std::abs(predRelLate.tx) < std::abs(predRelEarly.tx) * 0.25f);

        if (pillarErrPx >= 1.0f || hudFlowPx >= 0.10f || bestDenseFlowMs12 <= 0.0f || bestDenseFlowMs12 >= 0.80f || !brakeOk) {
            AW_LOG_ERROR("FAIL: Test 12 DenseResidualFlow failed (pillarErr=%.3fpx, hudFlow=%.3fpx, gpuMs=%.4f, brakeOk=%d)",
                         pillarErrPx, hudFlowPx, bestDenseFlowMs12, brakeOk ? 1 : 0);
            return 1;
        }
        AW_LOG_INFO("[PASS] Test 12: DenseResidualFlow pillarErr=%.3fpx (<1.0), HUDflow=%.3fpx (<0.1), GPU=%.4fms (<0.8), WASD brake decayed %.4f->%.4f->%.5f.",
                    pillarErrPx, hudFlowPx, bestDenseFlowMs12, predHold.tx, predRelEarly.tx, predRelLate.tx);
    }

    // Test 13: TranslationEstimator IRLS + 2.5D Depth Warp & Disocclusion + ONNX DirectML Inference
    bool test13Ok = true;
    {
        // 13A: TranslationEstimator recovers (tx=0.06, ty=-0.02, tz=0.08) with 15% outliers
        const uint32_t dW = 336, dH = 196;
        std::vector<float> synthDepth(dW * dH, 0.4f);
        for (uint32_t y = 0; y < dH; ++y) {
            for (uint32_t x = 0; x < dW; ++x) {
                const float fx = static_cast<float>(x) / static_cast<float>(dW);
                const float fy = static_cast<float>(y) / static_cast<float>(dH);
                synthDepth[y * dW + x] = std::clamp(0.18f + 0.72f * (0.5f + 0.5f * std::sin(fx * 5.0f) * std::cos(fy * 4.0f)), 0.05f, 0.95f);
            }
        }
        const float trueTx = 0.06f, trueTy = -0.02f, trueTz = 0.08f;
        std::array<DenseFlowGridSample, ReprojectionPipeline::kDenseGridCount> flowSamples13{};
        for (size_t i = 0; i < flowSamples13.size(); ++i) {
            const uint32_t c = static_cast<uint32_t>(i % 16);
            const uint32_t r = static_cast<uint32_t>(i / 16);
            const float u = (static_cast<float>(c) + 0.5f) / 16.0f;
            const float v = (static_cast<float>(r) + 0.5f) / 9.0f;
            const uint32_t px = std::min(dW - 1, static_cast<uint32_t>(u * dW));
            const uint32_t py = std::min(dH - 1, static_cast<uint32_t>(v * dH));
            const float invD = synthDepth[py * dW + px];
            const float xn = u * 2.0f - 1.0f;
            const float yn = 1.0f - v * 2.0f;
            flowSamples13[i].u = u;
            flowSamples13[i].v = v;
            flowSamples13[i].flowUvX = 0.5f * (trueTx - xn * trueTz) * invD;
            flowSamples13[i].flowUvY = -0.5f * (trueTy - yn * trueTz) * invD; // Screen v points down (dNdcY = -2*dV)
            flowSamples13[i].confidence = 0.9f;
            if ((i % 7) == 0) { // ~15% gross outliers
                flowSamples13[i].flowUvX += 0.14f;
                flowSamples13[i].flowUvY -= 0.09f;
            }
        }
        uint32_t inliers13 = 0;
        const Translation3D estT = TranslationEstimator::SolveFrameTranslation(
            flowSamples13.data(), flowSamples13.size(), synthDepth, dW, dH, inliers13);
        const float errTx = std::abs(estT.tx - trueTx);
        const float errTy = std::abs(estT.ty - trueTy);
        const float errTz = std::abs(estT.tz - trueTz);
        if (errTx > 0.004f || errTy > 0.004f || errTz > 0.004f || inliers13 < 90) {
            AW_LOG_ERROR("FAIL: Test 13A TranslationEstimator failed: est=(%.4f,%.4f,%.4f) true=(%.4f,%.4f,%.4f) inliers=%u",
                         estT.tx, estT.ty, estT.tz, trueTx, trueTy, trueTz, inliers13);
            return 1;
        }

        // 13B: Upload near pillar (0.90) vs far wall (0.15) depth map and verify 2.5D parallax + Pull-Push 0 black pixels
        std::vector<uint32_t> scene13B(W * H, 0);
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                const bool pillar = (x >= 260 && x < 340 && y >= 70 && y < 300);
                if (pillar) {
                    const uint8_t stripe = ((y / 12) & 1) ? 230 : 170;
                    scene13B[y * W + x] = (0xFFu << 24) | (static_cast<uint32_t>(stripe) << 16) | (90u << 8) | 40u;
                } else {
                    const uint8_t chk = (((x / 20) + (y / 20)) & 1) ? 140 : 85;
                    scene13B[y * W + x] = (0xFFu << 24) | (40u << 16) | (static_cast<uint32_t>(chk) << 8) | 185u;
                }
            }
        }
        D3D11_TEXTURE2D_DESC td13{};
        td13.Width = W; td13.Height = H; td13.MipLevels = 1; td13.ArraySize = 1;
        td13.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td13.SampleDesc.Count = 1;
        td13.Usage = D3D11_USAGE_DEFAULT; td13.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init13{ scene13B.data(), W * 4u, 0 };
        ComPtr<ID3D11Texture2D> tex13B;
        dx.Device()->CreateTexture2D(&td13, &init13, &tex13B);

        std::vector<float> pillarDepth(dW * dH, 0.15f);
        for (uint32_t y = 0; y < dH; ++y) {
            for (uint32_t x = 0; x < dW; ++x) {
                const uint32_t fx = (x * W) / dW;
                const uint32_t fy = (y * H) / dH;
                if (fx >= 260 && fx < 340 && fy >= 70 && fy < 300) {
                    pillarDepth[y * dW + x] = 0.90f;
                }
            }
        }

        AsyncWarpConfig cfg13{};
        cfg13.motionMode = MotionReprojectionMode::Async25DDepth;
        cfg13.edgeFillMode = EdgeFillMode::PullPushInpaint;
        cfg13.debugView = DebugViewMode::FinalOutput;
        cfg13.hudMaskEnabled = false;
        cfg13.historyCacheEnabled = false;
        cfg13.disocclusionThreshold = 0.18f;
        cfg13.extrapolationStrength = 1.0f;

        pipeline.ClearHistoryCache(dx.Context());
        pipeline.ProcessNewGameFrame(dx.Context(), tex13B.Get(), 0, 0, QpcNow() - MsToQpc(33.3), QpcNow(), 0.033f, cfg13, uvBounds, 0.022f, &profiler);
        if (!pipeline.UploadDepthMapFloatForTest(dx.Context(), pillarDepth.data(), dW, dH)) {
            AW_LOG_ERROR("FAIL: Test 13B UploadDepthMapFloatForTest failed");
            return 1;
        }

        D3D11_TEXTURE2D_DESC outDesc13{};
        outDesc13.Width = W; outDesc13.Height = H; outDesc13.MipLevels = 1; outDesc13.ArraySize = 1;
        outDesc13.Format = DXGI_FORMAT_B8G8R8A8_UNORM; outDesc13.SampleDesc.Count = 1;
        outDesc13.Usage = D3D11_USAGE_DEFAULT; outDesc13.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> outTex13;
        ComPtr<ID3D11RenderTargetView> outRtv13;
        dx.Device()->CreateTexture2D(&outDesc13, nullptr, &outTex13);
        dx.Device()->CreateRenderTargetView(outTex13.Get(), nullptr, &outRtv13);
        D3D11_TEXTURE2D_DESC stgDesc13 = outDesc13;
        stgDesc13.Usage = D3D11_USAGE_STAGING; stgDesc13.BindFlags = 0; stgDesc13.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stgOut13;
        dx.Device()->CreateTexture2D(&stgDesc13, nullptr, &stgOut13);

        pipeline.RenderReprojected(
            dx.Context(), outRtv13.Get(), W, H,
            0.0f, 0.0f, 0.0f, 0.0f, QpcNow(),
            cfg13, uvBounds, &profiler,
            Translation3D{ 0.04f, 0.0f, 0.0f }, 1.0f, true);
        dx.Context()->CopyResource(stgOut13.Get(), outTex13.Get());
        dx.Context()->Flush();

        D3D11_MAPPED_SUBRESOURCE map13{};
        dx.Context()->Map(stgOut13.Get(), 0, D3D11_MAP_READ, 0, &map13);
        uint32_t blackPx13 = 0;
        for (uint32_t y = 0; y < H; ++y) {
            const auto* row = reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(map13.pData) + y * map13.RowPitch);
            for (uint32_t x = 0; x < W; ++x) {
                if ((row[x] & 0x00FFFFFFu) == 0u) ++blackPx13;
            }
        }
        // Sample just left of the original pillar edge (x=250, y=180): high invDepth=0.90 shifted left ~22 px -> red/orange pillar!
        const auto* midRow13 = reinterpret_cast<const uint32_t*>(
            static_cast<const uint8_t*>(map13.pData) + 180u * map13.RowPitch);
        const uint32_t shiftedPillarPx = midRow13[250];
        dx.Context()->Unmap(stgOut13.Get(), 0);
        const int pR = static_cast<int>((shiftedPillarPx >> 16) & 0xFFu);
        const int pB = static_cast<int>(shiftedPillarPx & 0xFFu);
        if (blackPx13 > 0 || pR <= pB) {
            AW_LOG_ERROR("FAIL: Test 13B 2.5D depth warp failed (blackPx=%u, px@(250,180) R=%d B=%d)", blackPx13, pR, pB);
            return 1;
        }

        // 13C: Real ONNX Runtime + DirectML Depth Anything V2 Small inference test
        DepthEstimator depthEst13;
        if (!depthEst13.Initialize(0) || !depthEst13.IsReady()) {
            AW_LOG_ERROR("FAIL: Test 13C DepthEstimator::Initialize failed: %s", depthEst13.StatusString().c_str());
            return 1;
        }

        const uint32_t inW13 = 336, inH13 = 196;
        std::vector<uint8_t> roomBgra(inW13 * inH13 * 4u, 0);
        for (uint32_t y = 0; y < inH13; ++y) {
            const float ny = (static_cast<float>(y) / static_cast<float>(inH13)) * 2.0f - 1.0f;
            for (uint32_t x = 0; x < inW13; ++x) {
                const float nx = (static_cast<float>(x) / static_cast<float>(inW13)) * 2.0f - 1.0f;
                const bool inClosePillar = (x >= 128 && x < 208 && y >= 24 && y < 180);
                uint8_t r = 0, g = 0, b = 0;
                if (inClosePillar) {
                    // Close textured foreground column with strong shading & clear vertical edges
                    const float shade = 0.65f + 0.35f * std::cos((static_cast<float>(x) - 168.0f) * 0.045f);
                    const bool band = ((y / 14) & 1) != 0;
                    r = static_cast<uint8_t>(std::clamp((band ? 210.0f : 165.0f) * shade, 0.0f, 255.0f));
                    g = static_cast<uint8_t>(std::clamp((band ? 130.0f : 95.0f) * shade, 0.0f, 255.0f));
                    b = static_cast<uint8_t>(std::clamp((band ? 60.0f : 45.0f) * shade, 0.0f, 255.0f));
                } else {
                    // Perspective corridor converging to dark far center
                    const float dist = std::clamp(std::sqrt(nx * nx + ny * ny), 0.05f, 1.3f);
                    const float grid = ((((x * 16 / std::max(8, static_cast<int>(dist * 100.0f))) + (y / 12)) & 1) ? 1.15f : 0.85f);
                    const float lum = std::clamp(0.18f + 0.55f * dist * grid, 0.08f, 0.92f);
                    r = static_cast<uint8_t>(lum * 130.0f);
                    g = static_cast<uint8_t>(lum * 160.0f);
                    b = static_cast<uint8_t>(lum * 210.0f);
                }
                const size_t idx = (y * inW13 + x) * 4u;
                roomBgra[idx + 0] = b;
                roomBgra[idx + 1] = g;
                roomBgra[idx + 2] = r;
                roomBgra[idx + 3] = 255;
            }
        }

        std::vector<float> outDepth13;
        uint32_t outDW13 = 0, outDH13 = 0;
        float coldInferMs13 = 0.0f;
        if (!depthEst13.InferSyncForTest(roomBgra.data(), inW13, inH13, inW13 * 4u, outDepth13, outDW13, outDH13, coldInferMs13)) {
            AW_LOG_ERROR("FAIL: Test 13C InferSyncForTest failed: %s", depthEst13.StatusString().c_str());
            return 1;
        }
        // Warm GPU P-state + DML caches out of idle P8 before timed 10-run measurement
        for (int w = 0; w < 10; ++w) {
            float dummyMs = 0.0f;
            depthEst13.InferSyncForTest(roomBgra.data(), inW13, inH13, inW13 * 4u, outDepth13, outDW13, outDH13, dummyMs);
        }

        double warmSumMs13 = 0.0;
        constexpr int kWarmRuns13 = 10;
        std::string runTimesStr;
        for (int r = 0; r < kWarmRuns13; ++r) {
            float wMs = 0.0f;
            if (!depthEst13.InferSyncForTest(roomBgra.data(), inW13, inH13, inW13 * 4u, outDepth13, outDW13, outDH13, wMs)) {
                AW_LOG_ERROR("FAIL: Test 13C warm InferSyncForTest #%d failed", r);
                return 1;
            }
            warmSumMs13 += wMs;
            char rb[24];
            snprintf(rb, sizeof(rb), "%s%.2f", (r > 0) ? "," : "", wMs);
            runTimesStr += rb;
        }
        const float warmAvgMs13 = static_cast<float>(warmSumMs13 / kWarmRuns13);

        bool anyNan13 = false;
        double sumNear = 0.0, sumFar = 0.0;
        uint32_t cntNear = 0, cntFar = 0;
        for (uint32_t y = 0; y < outDH13; ++y) {
            for (uint32_t x = 0; x < outDW13; ++x) {
                const float d = outDepth13[y * outDW13 + x];
                if (!std::isfinite(d)) anyNan13 = true;
                if (x >= (outDW13 * 140) / 336 && x < (outDW13 * 196) / 336 &&
                    y >= (outDH13 * 60) / 196 && y < (outDH13 * 160) / 196) {
                    sumNear += d;
                    ++cntNear;
                } else if ((x < (outDW13 * 70) / 336 || x >= (outDW13 * 266) / 336) &&
                           y >= (outDH13 * 60) / 196 && y < (outDH13 * 130) / 196) {
                    sumFar += d;
                    ++cntFar;
                }
            }
        }
        const double meanNear = sumNear / std::max(1u, cntNear);
        const double meanFar = sumFar / std::max(1u, cntFar);
        depthEst13.Shutdown();

        test13Ok = !(anyNan13 || coldInferMs13 <= 0.0f || warmAvgMs13 >= 10.0f || meanNear <= meanFar);
        if (!test13Ok) {
            AW_LOG_ERROR("FAIL: Test 13C ONNX DirectML depth check failed (nan=%d, coldMs=%.2f, warmAvgMs=%.2f [%s], near=%.3f, far=%.3f)",
                         anyNan13 ? 1 : 0, coldInferMs13, warmAvgMs13, runTimesStr.c_str(), meanNear, meanFar);
        } else {
            AW_LOG_INFO("[PASS] Test 13: TransEst err=(%.4f,%.4f,%.4f) | 2.5D warp 0 blackPx | DirectML Depth Anything V2 cold=%.2f ms, warmAvg(10)=%.2f ms (<10 ms) (near=%.3f > far=%.3f).",
                        errTx, errTy, errTz, coldInferMs13, warmAvgMs13, meanNear, meanFar);
        }
    }

    // Test 14: NVIDIA Latewarp BYO Bridge & 6-Step Multi-Eval Sanity
    {
        if (!pipeline.IsLatewarpDllPresent()) {
            AW_LOG_INFO("[SKIP] Test 14: nvngx_latewarp.dll not present next to executable (Mode 4 BYO DLL fallback path verified).");
        } else {
            if (!pipeline.Latewarp().IsReady() && !pipeline.Latewarp().Initialize(dx.Device())) {
                AW_LOG_ERROR("FAIL: Test 14 Latewarp DLL present but failed init: %s", pipeline.LatewarpStatus().c_str());
                return 1;
            }

            // Build deterministic 640x360 scene with white center crossbars, green near pillar (x in [240,280)), and non-black checkerboard bg
            std::vector<uint32_t> scene14(W * H, 0);
            std::vector<float> depth14(W * H, 0.15f);
            for (uint32_t y = 0; y < H; ++y) {
                for (uint32_t x = 0; x < W; ++x) {
                    const bool isVertBar = (x >= W / 2 - 5 && x < W / 2 + 5);
                    const bool isHorizBar = (y >= H / 2 - 5 && y < H / 2 + 5);
                    const bool isNearPillar = (x >= 230 && x < 270 && y >= 40 && y < 140);
                    uint8_t r = 24, g = 34, b = 52;
                    if (((x / 24) + (y / 24)) & 1) {
                        r = 42; g = 58; b = 82;
                    }
                    if (isNearPillar) {
                        r = 35; g = 225; b = 55;
                        depth14[y * W + x] = 0.90f;
                    }
                    if (isHorizBar) {
                        r = 245; g = 35; b = 35;
                    }
                    if (isVertBar) {
                        r = 248; g = 248; b = 248;
                    }
                    scene14[y * W + x] = (0xFFu << 24) | (static_cast<uint32_t>(r) << 16) |
                                         (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
                }
            }

            D3D11_TEXTURE2D_DESC td14{};
            td14.Width = W; td14.Height = H; td14.MipLevels = 1; td14.ArraySize = 1;
            td14.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td14.SampleDesc.Count = 1;
            td14.Usage = D3D11_USAGE_DEFAULT; td14.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init14{ scene14.data(), W * 4u, 0 };
            ComPtr<ID3D11Texture2D> tex14;
            dx.Device()->CreateTexture2D(&td14, &init14, &tex14);

            D3D11_TEXTURE2D_DESC outDesc14 = td14;
            outDesc14.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            ComPtr<ID3D11Texture2D> outTex14;
            ComPtr<ID3D11RenderTargetView> outRtv14;
            dx.Device()->CreateTexture2D(&outDesc14, nullptr, &outTex14);
            dx.Device()->CreateRenderTargetView(outTex14.Get(), nullptr, &outRtv14);

            D3D11_TEXTURE2D_DESC stgDesc14 = td14;
            stgDesc14.Usage = D3D11_USAGE_STAGING; stgDesc14.BindFlags = 0; stgDesc14.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> stgOut14;
            dx.Device()->CreateTexture2D(&stgDesc14, nullptr, &stgOut14);

            AsyncWarpConfig cfg14{};
            cfg14.motionMode = MotionReprojectionMode::NvidiaLatewarp;
            cfg14.warpMode = WarpMode::Perspective3DoF;
            cfg14.horizontalFovDeg = 90.0f;
            cfg14.hudMaskEnabled = false;
            cfg14.historyCacheEnabled = false;
            cfg14.edgeFillMode = EdgeFillMode::PullPushInpaint;
            cfg14.debugView = DebugViewMode::FinalOutput;
            cfg14.extrapolationStrength = 1.0f;

            pipeline.ClearHistoryCache(dx.Context());
            pipeline.ClearHudMask(dx.Context());
            pipeline.ProcessNewGameFrame(dx.Context(), tex14.Get(), 0, 0, QpcNow() - MsToQpc(33.3), QpcNow(), 0.033f, cfg14, uvBounds, 0.022f, &profiler);
            if (!pipeline.UploadDepthMapFloatForTest(dx.Context(), depth14.data(), W, H)) {
                AW_LOG_ERROR("FAIL: Test 14 UploadDepthMapFloatForTest failed");
                return 1;
            }

            auto renderAndRead14 = [&](MotionReprojectionMode m, float yaw, float pitch, Translation3D t,
                                       std::vector<uint32_t>& outPixels, uint32_t& outBlackPx) {
                AsyncWarpConfig runCfg = cfg14;
                runCfg.motionMode = m;
                profiler.CollectAvailableResults(dx.Context());
                profiler.BeginFrame(dx.Context());
                pipeline.RenderReprojected(
                    dx.Context(), outRtv14.Get(), W, H,
                    yaw, pitch, 0.0f, 0.0f, QpcNow(),
                    runCfg, uvBounds, &profiler,
                    t, 1.0f, false);
                profiler.EndFrame(dx.Context());
                dx.Context()->CopyResource(stgOut14.Get(), outTex14.Get());
                dx.Context()->Flush();
                profiler.CollectAvailableResults(dx.Context());

                D3D11_MAPPED_SUBRESOURCE map14{};
                dx.Context()->Map(stgOut14.Get(), 0, D3D11_MAP_READ, 0, &map14);
                outPixels.resize(static_cast<size_t>(W) * H);
                outBlackPx = 0;
                for (uint32_t y = 0; y < H; ++y) {
                    const auto* row = reinterpret_cast<const uint32_t*>(
                        static_cast<const uint8_t*>(map14.pData) + y * map14.RowPitch);
                    std::memcpy(&outPixels[y * W], row, W * sizeof(uint32_t));
                    for (uint32_t x = 0; x < W; ++x) {
                        if ((row[x] & 0x00FFFFFFu) == 0u) ++outBlackPx;
                    }
                }
                dx.Context()->Unmap(stgOut14.Get(), 0);
            };

            auto findWhiteBarX = [&](const std::vector<uint32_t>& px) -> double {
                double sumX = 0.0, sumW = 0.0;
                for (uint32_t y = 20; y < 120; ++y) {
                    for (uint32_t x = 0; x < W; ++x) {
                        const uint32_t c = px[y * W + x];
                        const int r = (c >> 16) & 0xFF;
                        const int g = (c >> 8) & 0xFF;
                        const int b = c & 0xFF;
                        if (r > 180 && g > 180 && b > 180) {
                            sumX += x; sumW += 1.0;
                        }
                    }
                }
                return (sumW > 10.0) ? (sumX / sumW) : -1.0;
            };

            auto findRedBarY = [&](const std::vector<uint32_t>& px) -> double {
                double sumY = 0.0, sumW = 0.0;
                for (uint32_t y = 0; y < H; ++y) {
                    for (uint32_t x = 40; x < 180; ++x) {
                        const uint32_t c = px[y * W + x];
                        const int r = (c >> 16) & 0xFF;
                        const int g = (c >> 8) & 0xFF;
                        const int b = c & 0xFF;
                        if (r > 180 && g < 80 && b < 80) {
                            sumY += y; sumW += 1.0;
                        }
                    }
                }
                return (sumW > 10.0) ? (sumY / sumW) : -1.0;
            };

            auto findGreenPillarX = [&](const std::vector<uint32_t>& px) -> double {
                double sumX = 0.0, sumW = 0.0;
                for (uint32_t y = 50; y < 130; ++y) {
                    for (uint32_t x = 140; x < 300; ++x) {
                        const uint32_t c = px[y * W + x];
                        const int r = (c >> 16) & 0xFF;
                        const int g = (c >> 8) & 0xFF;
                        const int b = c & 0xFF;
                        if (g > 160 && r < 90 && b < 110) {
                            sumX += x; sumW += 1.0;
                        }
                    }
                }
                return (sumW > 10.0) ? (sumX / sumW) : -1.0;
            };

            // 14A: Zero-delta identity check
            std::vector<uint32_t> pxId;
            uint32_t blackId = 0;
            renderAndRead14(MotionReprojectionMode::NvidiaLatewarp, 0.0f, 0.0f, Translation3D{}, pxId, blackId);
            const double x0 = findWhiteBarX(pxId);
            const double y0 = findRedBarY(pxId);
            const double p0 = findGreenPillarX(pxId);
            if (blackId > 0 || std::abs(x0 - (W * 0.5)) > 3.0 || std::abs(y0 - (H * 0.5)) > 3.0) {
                AW_LOG_ERROR("FAIL: Test 14A Latewarp identity failed (black=%u, x0=%.1f, y0=%.1f)", blackId, x0, y0);
                return 1;
            }

            // 14B: Axis orientation checks (+yaw shifts LEFT, +pitch shifts DOWN, +predT.tx shifts near pillar LEFT) + compare to Mode 3
            std::vector<uint32_t> pxYaw, pxYawM3, pxPitch, pxStrafe;
            uint32_t bYaw = 0, bYawM3 = 0, bPitch = 0, bStrafe = 0;
            renderAndRead14(MotionReprojectionMode::NvidiaLatewarp, 0.08f, 0.0f, Translation3D{}, pxYaw, bYaw);
            renderAndRead14(MotionReprojectionMode::Async25DDepth, 0.08f, 0.0f, Translation3D{}, pxYawM3, bYawM3);
            renderAndRead14(MotionReprojectionMode::NvidiaLatewarp, 0.0f, 0.06f, Translation3D{}, pxPitch, bPitch);
            renderAndRead14(MotionReprojectionMode::NvidiaLatewarp, 0.0f, 0.0f, Translation3D{ 0.05f, 0.0f, 0.0f }, pxStrafe, bStrafe);

            const double xYaw = findWhiteBarX(pxYaw);
            const double xYawM3 = findWhiteBarX(pxYawM3);
            const double yPitch = findRedBarY(pxPitch);
            const double pStrafe = findGreenPillarX(pxStrafe);
            const double xBgStrafe = findWhiteBarX(pxStrafe);

            if (bYaw > 0 || bPitch > 0 || bStrafe > 0 ||
                xYaw >= x0 - 15.0 || std::abs(xYaw - xYawM3) > 8.0 ||
                yPitch <= y0 + 10.0 ||
                pStrafe >= p0 - 4.0 || std::abs(xBgStrafe - x0) >= std::abs(pStrafe - p0)) {
                AW_LOG_ERROR("FAIL: Test 14B Latewarp orientation mismatch (x0=%.1f xYaw=%.1f xM3=%.1f | y0=%.1f yPitch=%.1f | p0=%.1f pStrafe=%.1f bgStrafe=%.1f | black=%u,%u,%u)",
                             x0, xYaw, xYawM3, y0, yPitch, p0, pStrafe, xBgStrafe, bYaw, bPitch, bStrafe);
                return 1;
            }

            // 14C: Register ONE new captured frame, run 6 sequential multi-eval warps on the same frame
            pipeline.ProcessNewGameFrame(dx.Context(), tex14.Get(), 0, 0, QpcNow() - MsToQpc(33.3), QpcNow(), 0.033f, cfg14, uvBounds, 0.022f, &profiler);
            double prevBarX = x0;
            uint32_t multiBlackMax = 0;
            for (int step = 1; step <= 6; ++step) {
                std::vector<uint32_t> pxStep;
                uint32_t bStep = 0;
                const float yStep = 0.015f * static_cast<float>(step);
                renderAndRead14(MotionReprojectionMode::NvidiaLatewarp, yStep, 0.0f, Translation3D{}, pxStep, bStep);
                const double xStep = findWhiteBarX(pxStep);
                multiBlackMax = (std::max)(multiBlackMax, bStep);
                if (bStep > 0 || xStep < 0.0 || xStep >= prevBarX - 1.5) {
                    AW_LOG_ERROR("FAIL: Test 14C Latewarp multi-eval step %d failed (prevX=%.1f, x=%.1f, black=%u)",
                                 step, prevBarX, xStep, bStep);
                    return 1;
                }
                prevBarX = xStep;
            }
            const float lwGpuMs = pipeline.LastLatewarpGpuMs();
            if (pipeline.LatewarpStatus().find("Ready") == std::string::npos || lwGpuMs <= 0.0f) {
                AW_LOG_ERROR("FAIL: Test 14 Latewarp did not actually execute on D3D12 (status='%s', GPU=%.4f ms)",
                             pipeline.LatewarpStatus().c_str(), lwGpuMs);
                return 1;
            }
            AW_LOG_INFO("[PASS] Test 14: NVIDIA Latewarp (%s) | Id=(%.1f,%.1f) | +Yaw=%.1f (Mode3=%.1f) | +Pitch=%.1f | +StrafePillar=%.1f (bg=%.1f) | 6-step endX=%.1f | GPU=%.3f ms.",
                        pipeline.LatewarpStatus().c_str(), x0, y0, xYaw, xYawM3, yPitch, pStrafe, xBgStrafe, prevBarX, lwGpuMs);
        }
    }

    profiler.Shutdown();
    pipeline.Shutdown();
    dx.Shutdown();
    if (!test13Ok) {
        return 1;
    }
    AW_LOG_INFO("=== ALL SELF-TESTS PASSED ===");
    return 0;
}

// ---------- Live Smoke Attach Mode (--smoke-attach <TitleSubstr> <Seconds>) ----------
int RunSmokeAttach(const std::string& titleSubstr, double durationSec) {
    AttachConsoleIfPresent();
    Logger::Instance().SetMirrorToStdout(true);
    AW_LOG_INFO("=== AsyncWarp Live Smoke Attach ('%s', %.1fs) ===", titleSubstr.c_str(), durationSec);

    HWND target = WindowEnumerator::FindByTitleSubstring(titleSubstr);
    if (!target) {
        AW_LOG_ERROR("Smoke attach failed: no window matching '%s'", titleSubstr.c_str());
        return 1;
    }

    RawInputManager rawInput;
    if (!rawInput.Start()) {
        AW_LOG_ERROR("Smoke attach failed: RawInputManager::Start");
        return 1;
    }

    AsyncWarpConfig cfg{};
    cfg.keepActiveWhenUnfocused = true;
    cfg.menuPauseMode = MenuPauseMode::ForceActive;

    ReprojectionEngine engine(rawInput);
    if (!engine.Attach(target, cfg)) {
        AW_LOG_ERROR("Smoke attach failed: ReprojectionEngine::Attach");
        rawInput.Stop();
        return 1;
    }

    const int64_t startQpc = QpcNow();
    while (QpcToSec(QpcNow() - startQpc) < durationSec) {
        if (!engine.IsAttached()) {
            AW_LOG_ERROR("Engine stopped unexpectedly during smoke attach");
            break;
        }
        Sleep(100);
    }

    TelemetrySnapshot snap = engine.GetTelemetry();
    engine.Detach();
    rawInput.Stop();

    AW_LOG_INFO("Smoke Result: status=%s | Capture=%ux%u @ %.1f FPS | Overlay=%.1f Hz | GPU Warp=%.3f ms",
                snap.statusDetail.c_str(),
                snap.captureWidth,
                snap.captureHeight,
                snap.capturedGameFps,
                snap.overlayRefreshFps,
                snap.gpuTimings.reprojectMs);

    if (snap.status == EngineStatus::Error || snap.captureWidth == 0 || snap.overlayRefreshFps < 10.0f) {
        AW_LOG_ERROR("FAIL: Live smoke attach did not achieve valid capture + overlay rendering.");
        return 1;
    }

    AW_LOG_INFO("=== LIVE SMOKE ATTACH PASSED ===");
    return 0;
}

// ---------- DirectML Depth Profiling Mode (--profile-depth [--model path] [--dims WxH] [--lock-dims] [--graph-capture]) ----------
int RunDepthProfile(
    const std::string& modelPathUtf8,
    uint32_t targetW,
    uint32_t targetH,
    bool lockDims,
    bool graphCapture) {

    AttachConsoleIfPresent();
    Logger::Instance().SetMirrorToStdout(true);
    AW_LOG_INFO("=== AsyncWarp DirectML Depth Profiler (%ux%u, lockDims=%d, graphCapture=%d) ===",
                targetW, targetH, lockDims ? 1 : 0, graphCapture ? 1 : 0);

    std::wstring modelW;
    if (!modelPathUtf8.empty()) {
        int len = MultiByteToWideChar(CP_UTF8, 0, modelPathUtf8.c_str(), -1, nullptr, 0);
        if (len > 1) {
            modelW.resize(static_cast<size_t>(len - 1));
            MultiByteToWideChar(CP_UTF8, 0, modelPathUtf8.c_str(), -1, modelW.data(), len);
        }
    }

    DepthInitOptions opts{};
    opts.enableOrtProfiling = true;
    opts.lockFreeDims = lockDims;
    opts.enableGraphCapture = graphCapture;
    opts.targetW = targetW;
    opts.targetH = targetH;
    opts.profilePrefix = L"ort_depth_profile";

    DepthEstimator depth;
    if (!depth.InitializeWithOptions(0, modelW, opts) || !depth.IsReady()) {
        AW_LOG_ERROR("DepthEstimator init failed: %s", depth.StatusString().c_str());
        return 1;
    }

    const uint32_t inW = 336, inH = 196;
    std::vector<uint8_t> roomBgra(inW * inH * 4u, 0);
    for (uint32_t y = 0; y < inH; ++y) {
        const float ny = (static_cast<float>(y) / static_cast<float>(inH)) * 2.0f - 1.0f;
        for (uint32_t x = 0; x < inW; ++x) {
            const float nx = (static_cast<float>(x) / static_cast<float>(inW)) * 2.0f - 1.0f;
            const bool pillar = (x >= 128 && x < 208 && y >= 24 && y < 180);
            const size_t idx = (y * inW + x) * 4u;
            if (pillar) {
                roomBgra[idx + 0] = 50; roomBgra[idx + 1] = 110; roomBgra[idx + 2] = 195; roomBgra[idx + 3] = 255;
            } else {
                const float dist = std::clamp(std::sqrt(nx * nx + ny * ny), 0.1f, 1.3f);
                const uint8_t v = static_cast<uint8_t>(std::clamp(40.0f + dist * 130.0f, 0.0f, 255.0f));
                roomBgra[idx + 0] = v; roomBgra[idx + 1] = v; roomBgra[idx + 2] = v; roomBgra[idx + 3] = 255;
            }
        }
    }

    std::vector<float> outD;
    uint32_t outW = 0, outH = 0;
    float coldMs = 0.0f;
    depth.InferSyncForTest(roomBgra.data(), inW, inH, inW * 4u, outD, outW, outH, coldMs);
    const DepthPhaseTimings coldP = depth.LastPhaseTimings();
    AW_LOG_INFO("Cold run #0: total=%.2f ms (pre=%.2f, ort=%.2f, post=%.2f)",
                coldMs, coldP.preprocessMs, coldP.ortRunMs, coldP.postprocessMs);

    double sumTot = 0.0, sumPre = 0.0, sumOrt = 0.0, sumPost = 0.0;
    constexpr int kWarmRuns = 10;
    for (int r = 0; r < kWarmRuns; ++r) {
        float ms = 0.0f;
        depth.InferSyncForTest(roomBgra.data(), inW, inH, inW * 4u, outD, outW, outH, ms);
        const DepthPhaseTimings p = depth.LastPhaseTimings();
        sumTot += ms; sumPre += p.preprocessMs; sumOrt += p.ortRunMs; sumPost += p.postprocessMs;
        AW_LOG_INFO("Warm run #%d: total=%.2f ms (pre=%.2f, ort=%.2f, post=%.2f)",
                    r + 1, ms, p.preprocessMs, p.ortRunMs, p.postprocessMs);
    }

    double sumNear = 0.0, sumFar = 0.0;
    uint32_t cntNear = 0, cntFar = 0;
    for (uint32_t y = 0; y < outH; ++y) {
        for (uint32_t x = 0; x < outW; ++x) {
            const float d = outD[y * outW + x];
            if (x >= (outW * 140) / 336 && x < (outW * 196) / 336 && y >= (outH * 60) / 196 && y < (outH * 160) / 196) {
                sumNear += d; ++cntNear;
            } else if ((x < (outW * 70) / 336 || x >= (outW * 266) / 336) && y >= (outH * 60) / 196 && y < (outH * 130) / 196) {
                sumFar += d; ++cntFar;
            }
        }
    }
    const std::string profFile = depth.EndProfiling();
    depth.Shutdown();

    AW_LOG_INFO("Warm Avg (%d runs): total=%.2f ms (pre=%.2f, ort=%.2f, post=%.2f) | near=%.3f far=%.3f | profile=%s",
                kWarmRuns,
                sumTot / kWarmRuns, sumPre / kWarmRuns, sumOrt / kWarmRuns, sumPost / kWarmRuns,
                sumNear / (std::max)(1u, cntNear), sumFar / (std::max)(1u, cntFar),
                profFile.c_str());
    return 0;
}

// ---------- Interactive Win32 + DX11 + ImGui Control App ----------
struct UiAppState {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain> swapChain;
    ComPtr<ID3D11RenderTargetView> rtv;
    HWND hwnd = nullptr;

    RawInputManager* rawInput = nullptr;
    ReprojectionEngine* engine = nullptr;
    AsyncWarpConfig* cfg = nullptr;
    std::vector<WindowInfo>* windows = nullptr;
    std::vector<GpuAdapterInfo>* adapters = nullptr;
    HWND selectedTargetHwnd = nullptr;
    bool exitRequested = false;
};

void CleanupUiRenderTarget(UiAppState& ui) {
    ui.rtv.Reset();
}

void CreateUiRenderTarget(UiAppState& ui) {
    ComPtr<ID3D11Texture2D> backBuffer;
    if (SUCCEEDED(ui.swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) {
        ui.device->CreateRenderTargetView(backBuffer.Get(), nullptr, &ui.rtv);
    }
}

bool CreateUiDeviceAndSwapChain(UiAppState& ui, HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 0;
    sd.BufferDesc.Height = 0;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL fl;
    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        fls, 2, D3D11_SDK_VERSION, &sd, &ui.swapChain, &ui.device, &fl, &ui.context);
    if (FAILED(hr)) return false;

    CreateUiRenderTarget(ui);
    return ui.rtv != nullptr;
}

void RefreshWindowList(UiAppState& ui) {
    if (!ui.windows) return;
    HWND overlayHwnd = ui.engine ? ui.engine->OverlayHwnd() : nullptr;
    *ui.windows = WindowEnumerator::Enumerate(ui.hwnd, overlayHwnd);
}

void HandleToggleOverlayHotkey(UiAppState& ui) {
    if (!ui.engine || !ui.cfg) return;
    if (ui.engine->IsAttached()) {
        ui.engine->Detach();
        AW_LOG_INFO("Hotkey Alt+Shift+R -> Detached overlay");
        return;
    }

    HWND fg = GetForegroundWindow();
    HWND overlayHwnd = ui.engine->OverlayHwnd();
    HWND target = nullptr;
    if (fg && fg != ui.hwnd && fg != overlayHwnd && IsWindowVisible(fg)) {
        RECT r{};
        if (WindowEnumerator::GetWindowClientRectOnScreen(fg, r) &&
            (r.right - r.left) >= 64 && (r.bottom - r.top) >= 64) {
            target = fg;
        }
    }
    if (!target) {
        target = ui.selectedTargetHwnd;
    }
    if (target) {
        ui.selectedTargetHwnd = target;
        ui.engine->Attach(target, *ui.cfg);
        AW_LOG_INFO("Hotkey Alt+Shift+R -> Attached overlay");
    } else {
        AW_LOG_WARN("Hotkey Alt+Shift+R -> No valid target window");
    }
}

void HandleToggleABSplitHotkey(UiAppState& ui) {
    if (!ui.cfg || !ui.engine) return;
    if (ui.cfg->debugView == DebugViewMode::ABSplitScreen) {
        ui.cfg->debugView = DebugViewMode::FinalOutput;
    } else {
        ui.cfg->debugView = DebugViewMode::ABSplitScreen;
    }
    ui.engine->UpdateConfig(*ui.cfg);
    AW_LOG_INFO("Hotkey Alt+Shift+B -> DebugView=%d", static_cast<int>(ui.cfg->debugView));
}

void HandleTogglePanelHotkey(UiAppState& ui) {
    if (!ui.hwnd || !ui.cfg) return;
    const bool visible = IsWindowVisible(ui.hwnd) != FALSE && !IsIconic(ui.hwnd);
    if (visible && GetForegroundWindow() == ui.hwnd) {
        ShowWindow(ui.hwnd, SW_HIDE);
        AW_LOG_INFO("Hotkey Alt+Shift+U -> Control Panel hidden");
    } else {
        ShowWindow(ui.hwnd, SW_RESTORE);
        SetWindowPos(
            ui.hwnd,
            ui.cfg->uiAlwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST,
            0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetForegroundWindow(ui.hwnd);
        AW_LOG_INFO("Hotkey Alt+Shift+U -> Control Panel shown");
    }
}

LRESULT CALLBACK UiWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return TRUE;

    auto* ui = reinterpret_cast<UiAppState*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));

    switch (msg) {
    case WM_SIZE:
        if (ui && ui->device && wParam != SIZE_MINIMIZED) {
            CleanupUiRenderTarget(*ui);
            ui->swapChain->ResizeBuffers(0, LOWORD(lParam), HIWORD(lParam), DXGI_FORMAT_UNKNOWN, 0);
            CreateUiRenderTarget(*ui);
        }
        return 0;
    case WM_HOTKEY:
        if (ui) {
            if (wParam == static_cast<WPARAM>(HotkeyId::ToggleOverlay)) {
                HandleToggleOverlayHotkey(*ui);
            } else if (wParam == static_cast<WPARAM>(HotkeyId::ToggleABSplit)) {
                HandleToggleABSplitHotkey(*ui);
            } else if (wParam == static_cast<WPARAM>(HotkeyId::TogglePanel)) {
                HandleTogglePanelHotkey(*ui);
            }
        }
        return 0;
    case WM_DESTROY:
        if (ui) ui->exitRequested = true;
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> argsUtf8;
    for (int i = 0; i < argc; ++i) {
        argsUtf8.push_back(asyncwarp::WindowEnumerator::WideToUtf8(argv[i]));
    }
    if (argv) LocalFree(argv);

    bool sweepMode = false;
    bool sweep60FpsMode = false;
    bool profileDepthMode = false;
    std::string profileModel;
    uint32_t profileW = 336, profileH = 196;
    bool profileLockDims = false;
    bool profileGraphCap = false;
    std::string sweepOutDir = "bench_results/phase8";

    for (size_t i = 1; i < argsUtf8.size(); ++i) {
        if (argsUtf8[i] == "--self-test") {
            return RunSelfTest();
        }
        if (argsUtf8[i] == "--profile-depth") {
            profileDepthMode = true;
            continue;
        }
        if (argsUtf8[i] == "--lock-dims") {
            profileLockDims = true;
            continue;
        }
        if (argsUtf8[i] == "--graph-capture") {
            profileGraphCap = true;
            continue;
        }
        if (argsUtf8[i] == "--dims" && i + 1 < argsUtf8.size()) {
            unsigned int tw = 0, th = 0;
            if (sscanf_s(argsUtf8[++i].c_str(), "%ux%u", &tw, &th) == 2 && tw >= 56 && th >= 56) {
                profileW = tw; profileH = th;
            }
            continue;
        }
        if (argsUtf8[i] == "--model" && i + 1 < argsUtf8.size()) {
            profileModel = argsUtf8[++i];
            continue;
        }
        if (argsUtf8[i] == "--smoke-attach" && i + 1 < argsUtf8.size()) {
            double sec = 3.0;
            if (i + 2 < argsUtf8.size()) {
                sec = std::clamp(std::atof(argsUtf8[i + 2].c_str()), 0.5, 30.0);
            }
            return RunSmokeAttach(argsUtf8[i + 1], sec);
        }
        if (argsUtf8[i] == "--sweep") {
            sweepMode = true;
        }
        if (argsUtf8[i] == "--sweep-60fps") {
            sweep60FpsMode = true;
        }
        if (argsUtf8[i] == "--sweep-dir" && i + 1 < argsUtf8.size()) {
            sweepOutDir = argsUtf8[++i];
        }
    }

    if (profileDepthMode) {
        return RunDepthProfile(profileModel, profileW, profileH, profileLockDims, profileGraphCap);
    }

    if (sweepMode) {
        AttachConsoleIfPresent();
        Logger::Instance().SetMirrorToStdout(true);
    }

    timeBeginPeriod(1);

    AsyncWarpConfig cfg{};
    const std::wstring cfgPath = ConfigStore::DefaultConfigPath();
    ConfigStore::LoadFromFile(cfgPath, cfg);

    RawInputManager rawInput;
    rawInput.Start();

    ReprojectionEngine engine(rawInput);
    auto adapters = Dx11Device::EnumerateAdapters();
    std::vector<WindowInfo> windows;

    UiAppState ui{};
    ui.rawInput = &rawInput;
    ui.engine = &engine;
    ui.cfg = &cfg;
    ui.windows = &windows;
    ui.adapters = &adapters;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = UiWndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"AsyncWarp_ControlUI";
    RegisterClassExW(&wc);

    const int uiX = sweepMode ? 10 : 80;
    const int uiY = sweepMode ? 10 : 80;
    const int uiW = sweepMode ? 520 : 560;
    const DWORD uiExStyle = cfg.uiAlwaysOnTop ? WS_EX_TOPMOST : 0;
    ui.hwnd = CreateWindowExW(
        uiExStyle,
        wc.lpszClassName,
        L"AsyncWarp Control Panel",
        WS_OVERLAPPEDWINDOW,
        uiX, uiY, uiW, 820,
        nullptr,
        nullptr,
        hInstance,
        nullptr);

    if (!ui.hwnd) {
        rawInput.Stop();
        return 1;
    }

    SetWindowLongPtrW(ui.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&ui));

    if (!CreateUiDeviceAndSwapChain(ui, ui.hwnd)) {
        DestroyWindow(ui.hwnd);
        rawInput.Stop();
        return 1;
    }

    Hotkeys hotkeys;
    hotkeys.Register(ui.hwnd);

    ShowWindow(ui.hwnd, SW_SHOWDEFAULT);
    UpdateWindow(ui.hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;

    ControlPanel panel;
    panel.ApplyDarkTheme();
    ImGui_ImplWin32_Init(ui.hwnd);
    ImGui_ImplDX11_Init(ui.device.Get(), ui.context.Get());

    RefreshWindowList(ui);
    int64_t lastRefreshQpc = QpcNow();
    AsyncWarpConfig lastPushedCfg = cfg;
    HWND lastObservedOverlayHwnd = nullptr;

    std::atomic<bool> benchRunning{ false };
    std::atomic<bool> benchCancel{ false };
    std::atomic<bool> benchFinished{ false };
    std::mutex benchStatusMutex;
    std::string benchStatus;
    std::thread benchThread;

    auto startBenchmark = [&](HWND target, const std::string& outDir, bool only60Fps = false) {
        if (benchRunning.load() || !target || !IsWindow(target)) return;
        if (benchThread.joinable()) benchThread.join();
        SetWindowPos(ui.hwnd, nullptr, 10, 10, 530, 820, SWP_NOZORDER | SWP_NOACTIVATE);
        SetWindowPos(target, nullptr, 560, 40, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        benchCancel.store(false);
        benchFinished.store(false);
        benchRunning.store(true);
        const AsyncWarpConfig snapshotCfg = cfg;
        benchThread = std::thread([&, target, snapshotCfg, outDir, only60Fps]() {
            LiveBenchmark::RunSweep(
                engine, target, snapshotCfg, outDir,
                benchCancel, benchStatus, benchStatusMutex, only60Fps);
            benchRunning.store(false);
            benchFinished.store(true);
        });
    };

    if (sweepMode) {
        HWND target = nullptr;
        for (int attempt = 0; attempt < 50 && !target; ++attempt) {
            target = WindowEnumerator::FindByTitleSubstring("AsyncWarp Test Scene");
            if (!target) Sleep(100);
        }
        if (!target) {
            AW_LOG_ERROR("--sweep could not find 'AsyncWarp Test Scene' window");
            engine.Detach();
            rawInput.Stop();
            return 1;
        }
        SetWindowPos(target, nullptr, 550, 40, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        ui.selectedTargetHwnd = target;
        engine.Attach(target, cfg);
        lastPushedCfg = cfg;
        startBenchmark(target, sweepOutDir, sweep60FpsMode);
    }

    MSG msg{};
    while (!ui.exitRequested) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) {
                ui.exitRequested = true;
            }
        }
        if (ui.exitRequested) break;

        if (QpcToSec(QpcNow() - lastRefreshQpc) > 2.5) {
            RefreshWindowList(ui);
            lastRefreshQpc = QpcNow();
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        const TelemetrySnapshot tel = engine.GetTelemetry();
        std::string curBenchStatus;
        {
            std::lock_guard<std::mutex> lock(benchStatusMutex);
            curBenchStatus = benchStatus;
        }
        ControlPanelActions actions{};
        panel.Render(
            cfg,
            tel,
            windows,
            adapters,
            engine.TargetHwnd(),
            engine.IsAttached(),
            rawInput.PacketCount(),
            benchRunning.load(),
            curBenchStatus,
            actions);

        if (actions.requestRunBenchmark && ui.selectedTargetHwnd && engine.IsAttached()) {
            std::string defaultBenchDir = "bench_results/phase8";
#ifdef ASYNCWARP_SOURCE_SHADERS_DIR
            defaultBenchDir = WindowEnumerator::WideToUtf8(ASYNCWARP_SOURCE_SHADERS_DIR) + "/../bench_results/phase8";
#endif
            startBenchmark(ui.selectedTargetHwnd, defaultBenchDir, false);
        }
        if (actions.requestCancelBenchmark) {
            benchCancel.store(true);
        }

        if (actions.selectedTargetHwnd) {
            ui.selectedTargetHwnd = actions.selectedTargetHwnd;
        }
        if (actions.requestRefreshWindows) {
            RefreshWindowList(ui);
        }
        if (actions.requestAttach && ui.selectedTargetHwnd) {
            engine.Attach(ui.selectedTargetHwnd, cfg);
            lastPushedCfg = cfg;
        }
        if (actions.requestDetach) {
            engine.Detach();
        }
        if (actions.configChanged || !(cfg == lastPushedCfg)) {
            engine.UpdateConfig(cfg);
            lastPushedCfg = cfg;
        }
        const HWND curOverlayHwnd = engine.OverlayHwnd();
        if (curOverlayHwnd != lastObservedOverlayHwnd) {
            lastObservedOverlayHwnd = curOverlayHwnd;
            if (curOverlayHwnd && cfg.uiAlwaysOnTop) {
                SetWindowPos(
                    ui.hwnd,
                    HWND_TOPMOST,
                    0, 0, 0, 0,
                    SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
        }
        if (actions.alwaysOnTopChanged) {
            SetWindowPos(
                ui.hwnd,
                cfg.uiAlwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST,
                0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        if (actions.requestResetCalibration) {
            engine.ResetCalibration(cfg.degreesPerCount);
        }
        if (actions.requestResetLatency) {
            engine.ResetLatencyCalibration(cfg.latencyCompensationMs);
        }
        if (actions.requestClearHudMask) {
            engine.RequestClearHudMask();
        }
        if (actions.requestReloadShaders) {
            engine.RequestForceShaderReload();
        }
        if (actions.requestSaveConfig) {
            ConfigStore::SaveToFile(cfg, cfgPath);
            AW_LOG_INFO("Config saved to disk.");
        }

        ImGui::Render();
        const float clearCol[4] = { 0.08f, 0.09f, 0.11f, 1.0f };
        ID3D11RenderTargetView* rtv = ui.rtv.Get();
        ui.context->OMSetRenderTargets(1, &rtv, nullptr);
        ui.context->ClearRenderTargetView(rtv, clearCol);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        ui.swapChain->Present(1, 0);

        if (sweepMode && benchFinished.load()) {
            ui.exitRequested = true;
        }
    }

    benchCancel.store(true);
    if (benchThread.joinable()) {
        benchThread.join();
    }

    if (!sweepMode) {
        ConfigStore::SaveToFile(cfg, cfgPath);
    }
    hotkeys.Unregister();
    engine.Detach();
    rawInput.Stop();

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    CleanupUiRenderTarget(ui);
    ui.swapChain.Reset();
    ui.context.Reset();
    ui.device.Reset();
    DestroyWindow(ui.hwnd);
    UnregisterClassW(wc.lpszClassName, hInstance);
    timeEndPeriod(1);
    return 0;
}
