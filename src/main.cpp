#include "core/Config.h"
#include "core/Hotkeys.h"
#include "core/Logger.h"
#include "core/Timer.h"
#include "core/WindowEnumerator.h"
#include "input/RawInputManager.h"
#include "pipeline/Dx11Device.h"
#include "pipeline/GpuProfiler.h"
#include "pipeline/ReprojectionEngine.h"
#include "pipeline/ReprojectionPipeline.h"
#include "pipeline/SensitivityCalibrator.h"
#include "ui/ControlPanel.h"

#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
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

    auto createPatternTex = [&](float shiftX, float shiftY, bool includeStaticHud) -> ComPtr<ID3D11Texture2D> {
        std::vector<uint32_t> pixels(W * H, 0);
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                const float sx = static_cast<float>(x) - shiftX;
                const float sy = static_cast<float>(y) - shiftY;

                // Multi-frequency textured world pattern (unambiguous for block matching)
                const float v1 = std::sin(sx * 0.14f) * std::cos(sy * 0.14f);
                const float v2 = std::sin(sx * 0.37f + 1.1f) * std::sin(sy * 0.29f + 0.4f);
                const float checker = ((static_cast<int>(std::floor(sx / 24.0f)) +
                                        static_cast<int>(std::floor(sy / 24.0f))) & 1) ? 0.25f : -0.25f;
                float lum = std::clamp(0.5f + 0.22f * v1 + 0.18f * v2 + checker, 0.05f, 0.95f);

                uint8_t r = static_cast<uint8_t>(lum * 220.0f);
                uint8_t g = static_cast<uint8_t>(std::clamp(lum * 190.0f + 25.0f * std::sin(sx * 0.07f), 0.0f, 255.0f));
                uint8_t b = static_cast<uint8_t>(std::clamp(lum * 230.0f + 20.0f * std::cos(sy * 0.09f), 0.0f, 255.0f));

                // Static HUD box in top-left corner (40..110, 30..70)
                if (includeStaticHud && x >= 40 && x < 110 && y >= 30 && y < 70) {
                    r = 240;
                    g = 210;
                    b = 35;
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
    for (int step = 0; step < 12; ++step) {
        const float shift640 = -24.0f * static_cast<float>(step);
        auto frameTex = createPatternTex(shift640, 0.0f, true);
        profiler.BeginFrame(dx.Context());
        pipeline.ProcessNewGameFrame(
            dx.Context(),
            frameTex.Get(),
            (step == 0) ? 0 : 200,
            0,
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

    // Test 3: Readback HUD Persistence Mask and verify static HUD vs moving background separation
    {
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

        // Inside static HUD (75, 50) vs moving checkerboard center (320, 180)
        float hudCenterVal = sampleMaskAt(75, 50);
        float bgCenterVal = sampleMaskAt(320, 180);
        dx.Context()->Unmap(stgHud.Get(), 0);

        if (hudCenterVal < 0.70f || bgCenterVal > 0.25f) {
            AW_LOG_ERROR("FAIL: HUD Mask separation weak (hud=%.3f, bg=%.3f)", hudCenterVal, bgCenterVal);
            return 1;
        }
        AW_LOG_INFO("[PASS] Test 3: HUD Mask separation (static HUD=%.3f > 0.70, moving BG=%.3f < 0.25).",
                    hudCenterVal, bgCenterVal);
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

        for (int ef = 0; ef < 4; ++ef) {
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
        AW_LOG_INFO("[PASS] Test 4: All 4 Edge Fill Modes & 5 Debug Views rendered; GPU Reproject=%.4f ms.",
                    profiler.LatestTimings().reprojectMs);
    }

    // Test 5: Config JSON serialization round-trip
    {
        AsyncWarpConfig c1{};
        c1.warpMode = WarpMode::Planar2D;
        c1.horizontalFovDeg = 103.5f;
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
    }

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

    const DWORD uiExStyle = cfg.uiAlwaysOnTop ? WS_EX_TOPMOST : 0;
    ui.hwnd = CreateWindowExW(
        uiExStyle,
        wc.lpszClassName,
        L"AsyncWarp Control Panel",
        WS_OVERLAPPEDWINDOW,
        80, 80, 560, 820,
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
        ControlPanelActions actions{};
        panel.Render(
            cfg,
            tel,
            windows,
            adapters,
            engine.TargetHwnd(),
            engine.IsAttached(),
            rawInput.PacketCount(),
            actions);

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
    }

    ConfigStore::SaveToFile(cfg, cfgPath);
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
    return 0;
}
