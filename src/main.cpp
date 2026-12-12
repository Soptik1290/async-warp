#include "core/Config.h"
#include "core/Hotkeys.h"
#include "core/Logger.h"
#include "core/Timer.h"
#include "core/WindowEnumerator.h"
#include "input/RawInputManager.h"
#include "pipeline/Dx11Device.h"
#include "pipeline/GpuProfiler.h"
#include "pipeline/LatencyCalibrator.h"
#include "pipeline/ReprojectionEngine.h"
#include "pipeline/ReprojectionPipeline.h"
#include "pipeline/SensitivityCalibrator.h"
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
            for (int dv = 0; dv < 5; ++dv) {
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
        AW_LOG_INFO("[PASS] Test 4: All 5 Edge Fill Modes & 5 Debug Views rendered; GPU Reproject=%.4f ms.",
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

    profiler.Shutdown();
    pipeline.Shutdown();
    dx.Shutdown();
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
    std::string sweepOutDir = "bench_results";

    for (size_t i = 1; i < argsUtf8.size(); ++i) {
        if (argsUtf8[i] == "--self-test") {
            return RunSelfTest();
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
        if (argsUtf8[i] == "--sweep-dir" && i + 1 < argsUtf8.size()) {
            sweepOutDir = argsUtf8[++i];
        }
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

    auto startBenchmark = [&](HWND target, const std::string& outDir) {
        if (benchRunning.load() || !target || !IsWindow(target)) return;
        if (benchThread.joinable()) benchThread.join();
        SetWindowPos(ui.hwnd, nullptr, 10, 10, 530, 820, SWP_NOZORDER | SWP_NOACTIVATE);
        SetWindowPos(target, nullptr, 560, 40, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        benchCancel.store(false);
        benchFinished.store(false);
        benchRunning.store(true);
        const AsyncWarpConfig snapshotCfg = cfg;
        benchThread = std::thread([&, target, snapshotCfg, outDir]() {
            LiveBenchmark::RunSweep(
                engine, target, snapshotCfg, outDir,
                benchCancel, benchStatus, benchStatusMutex);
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
        startBenchmark(target, sweepOutDir);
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
            std::string defaultBenchDir = "bench_results";
#ifdef ASYNCWARP_SOURCE_SHADERS_DIR
            defaultBenchDir = WindowEnumerator::WideToUtf8(ASYNCWARP_SOURCE_SHADERS_DIR) + "/../bench_results";
#endif
            startBenchmark(ui.selectedTargetHwnd, defaultBenchDir);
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
