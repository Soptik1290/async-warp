#include "bench/LiveBenchmark.h"
#include "core/Logger.h"
#include "core/Timer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace asyncwarp {

namespace {

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

struct KeyReleaseGuard {
    bool aHeld = false;
    bool dHeld = false;

    static void SendScanKey(WORD scanCode, bool down) {
        INPUT inp{};
        inp.type = INPUT_KEYBOARD;
        inp.ki.wScan = scanCode;
        inp.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0u : KEYEVENTF_KEYUP);
        SendInput(1, &inp, sizeof(INPUT));
    }

    void SetA(bool down) {
        if (aHeld == down) return;
        SendScanKey(0x1E, down);
        aHeld = down;
    }

    void SetD(bool down) {
        if (dHeld == down) return;
        SendScanKey(0x20, down);
        dHeld = down;
    }

    ~KeyReleaseGuard() {
        SetA(false);
        SetD(false);
    }
};

void SendRelativeMouse(int32_t dx, int32_t dy) {
    if (dx == 0 && dy == 0) return;
    INPUT inp{};
    inp.type = INPUT_MOUSE;
    inp.mi.dx = dx;
    inp.mi.dy = dy;
    inp.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &inp, sizeof(INPUT));
}

void WaitHighResMs(HANDLE timer, double ms) {
    if (ms <= 0.0) return;
    const int64_t targetQpc = QpcNow() + MsToQpc(ms);
    if (timer) {
        const double sleepMs = ms - 0.6;
        if (sleepMs > 0.2) {
            LARGE_INTEGER li{};
            li.QuadPart = -static_cast<LONGLONG>(sleepMs * 10000.0);
            if (SetWaitableTimer(timer, &li, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(timer, 20);
            }
        }
    }
    while (QpcNow() < targetQpc) {
        YieldProcessor();
    }
}

bool EnsureTargetFocusedAndLocked(HWND targetHwnd) {
    if (!targetHwnd || !IsWindow(targetHwnd)) return false;

    if (IsIconic(targetHwnd)) {
        ShowWindow(targetHwnd, SW_RESTORE);
    }
    SetForegroundWindow(targetHwnd);
    Sleep(80);

    RECT clip{};
    if (GetClipCursor(&clip)) {
        const int cw = clip.right - clip.left;
        const int ch = clip.bottom - clip.top;
        if (cw > 0 && ch > 0 && cw <= 64 && ch <= 64 && GetForegroundWindow() == targetHwnd) {
            return true;
        }
    }

    RECT cli{};
    if (!GetClientRect(targetHwnd, &cli)) return false;
    POINT clickPt{
        static_cast<LONG>((cli.right - cli.left) * 0.68),
        static_cast<LONG>((cli.bottom - cli.top) * 0.50)
    };
    ClientToScreen(targetHwnd, &clickPt);

    SetCursorPos(clickPt.x, clickPt.y);
    Sleep(30);

    INPUT clicks[2]{};
    clicks[0].type = INPUT_MOUSE;
    clicks[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    clicks[1].type = INPUT_MOUSE;
    clicks[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    SendInput(2, clicks, sizeof(INPUT));
    Sleep(150);
    return true;
}

const char* PresentModeStr(PresentMode m) {
    return (m == PresentMode::AllowTearing) ? "AllowTearing" : "VSync";
}

const char* TimestampStr(TimestampSource ts) {
    return (ts == TimestampSource::WgcSystemRelativeTime) ? "WgcSysRel" : "ArrivalQPC";
}

const char* SamplingStr(SamplingMode sm) {
    return (sm == SamplingMode::CatmullRom5Tap) ? "CatmullRom5Tap" : "Bilinear";
}

const char* EdgeFillStr(EdgeFillMode ef) {
    switch (ef) {
    case EdgeFillMode::Black: return "Black";
    case EdgeFillMode::ClampedEdge: return "ClampedEdge";
    case EdgeFillMode::SoftBlurStretch: return "SoftBlurStretch";
    case EdgeFillMode::DitheredBlend: return "DitheredBlend";
    case EdgeFillMode::PullPushInpaint: return "PullPushInpaint";
    default: return "Unknown";
    }
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '"' || c == '\\') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

} // namespace

std::vector<SweepPreset> LiveBenchmark::BuildDefaultSweepMatrix(const AsyncWarpConfig& baseCfg) {
    auto makeBase = [&]() {
        AsyncWarpConfig c = baseCfg;
        c.warpMode = WarpMode::Perspective3DoF;
        c.horizontalFovDeg = 90.0f;
        c.presentMode = PresentMode::VSyncMonitorRefresh;
        c.lateLatchingEnabled = true;
        c.timestampSource = TimestampSource::WgcSystemRelativeTime;
        c.samplingMode = SamplingMode::CatmullRom5Tap;
        c.hudMaskEnabled = true;
        c.hudMaskThreshold = 0.55f;
        c.historyCacheEnabled = true;
        c.edgeFillMode = EdgeFillMode::PullPushInpaint;
        c.strafeCompEnabled = false;
        c.strafeCompStrength = 0.35f;
        c.autoCalibrateSensitivity = true;
        c.freezeCalibration = false;
        c.autoCalibrateLatency = true;
        c.freezeLatencyCalibration = false;
        c.degreesPerCount = 0.022f;
        c.latencyCompensationMs = 8.0f;
        c.debugView = DebugViewMode::FinalOutput;
        c.menuPauseMode = MenuPauseMode::Auto;
        return c;
    };

    std::vector<SweepPreset> list;

    {
        auto c = makeBase();
        list.push_back({ "01_VSync_LatchON_SysRel_Catmull_HUD_Inpaint_FOV90", c });
    }
    {
        auto c = makeBase();
        c.lateLatchingEnabled = false;
        list.push_back({ "02_VSync_LatchOFF_FOV90", c });
    }
    {
        auto c = makeBase();
        c.presentMode = PresentMode::AllowTearing;
        c.tearingTargetFps = 240;
        c.lateLatchingEnabled = false;
        list.push_back({ "03_Tearing240_LatchOFF_FOV90", c });
    }
    {
        auto c = makeBase();
        c.presentMode = PresentMode::AllowTearing;
        c.tearingTargetFps = 360;
        c.lateLatchingEnabled = false;
        list.push_back({ "04_Tearing360_LatchOFF_FOV90", c });
    }
    {
        auto c = makeBase();
        c.timestampSource = TimestampSource::ArrivalQpc;
        list.push_back({ "05_VSync_ArrivalQPC_FOV90", c });
    }
    {
        auto c = makeBase();
        c.samplingMode = SamplingMode::Bilinear;
        list.push_back({ "06_VSync_Bilinear_FOV90", c });
    }
    {
        auto c = makeBase();
        c.strafeCompEnabled = true;
        c.strafeCompStrength = 0.35f;
        list.push_back({ "07_VSync_StrafeComp035_FOV90", c });
    }
    {
        auto c = makeBase();
        c.hudMaskEnabled = false;
        c.historyCacheEnabled = false;
        list.push_back({ "08_VSync_HudMaskOFF_FOV90", c });
    }
    {
        auto c = makeBase();
        c.edgeFillMode = EdgeFillMode::ClampedEdge;
        list.push_back({ "09_VSync_ClampedEdge_FOV90", c });
    }
    {
        auto c = makeBase();
        c.horizontalFovDeg = 79.6f;
        list.push_back({ "10_VSync_FovMismatch796", c });
    }

    return list;
}

std::vector<SweepRowResult> LiveBenchmark::RunSweep(
    ReprojectionEngine& engine,
    HWND targetHwnd,
    const AsyncWarpConfig& baseCfg,
    const std::string& outDir,
    const std::atomic<bool>& cancelFlag,
    std::string& outStatusMsg,
    std::mutex& statusMutex) {

    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);

    HANDLE hiResTimer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!hiResTimer) {
        hiResTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }

    const auto matrix = BuildDefaultSweepMatrix(baseCfg);
    std::vector<SweepRowResult> results;
    results.reserve(matrix.size());

    auto setStatus = [&](const std::string& msg) {
        std::lock_guard<std::mutex> lock(statusMutex);
        outStatusMsg = msg;
    };

    Sleep(800);

    for (size_t idx = 0; idx < matrix.size(); ++idx) {
        if (cancelFlag.load() || !engine.IsAttached()) break;

        const auto& preset = matrix[idx];
        {
            char buf[160];
            snprintf(buf, sizeof(buf), "Running [%zu/%zu]: %s", idx + 1, matrix.size(), preset.name.c_str());
            setStatus(buf);
            AW_LOG_INFO("[Bench] %s", buf);
        }

        engine.UpdateConfig(preset.cfg);
        engine.ResetCalibration(0.022f);
        engine.ResetLatencyCalibration(8.0f);
        engine.RequestClearHudMask();
        engine.RequestClearHistoryCache();
        Sleep(250);

        EnsureTargetFocusedAndLocked(targetHwnd);

        KeyReleaseGuard keyGuard;
        engine.BeginBenchWindow();

        // Phase A (2.5 s): Smooth variable-speed yaw sweeps at 250 Hz (4 ms/tick)
        {
            const int totalTicks = 625;
            for (int t = 0; t < totalTicks && !cancelFlag.load(); ++t) {
                const double sec = static_cast<double>(t) * 0.004;
                const double vel = 5.0 * std::sin(2.6 * sec) + 2.8 * std::cos(6.3 * sec);
                SendRelativeMouse(static_cast<int32_t>(std::lround(vel)), 0);
                WaitHighResMs(hiResTimer, 4.0);
            }
        }
        const TelemetrySnapshot phaseASnap = engine.GetTelemetry();

        // Phase B (2.0 s): Fast horizontal flicks & sudden direction reversals at 250 Hz
        {
            const int totalTicks = 500;
            bool dumpedFlick = false;
            for (int t = 0; t < totalTicks && !cancelFlag.load(); ++t) {
                const int cycle = t % 80; // 320 ms cycle
                int32_t dx = 0;
                if (cycle < 30) {
                    dx = 18;
                } else if (cycle >= 40 && cycle < 70) {
                    dx = -18;
                }
                SendRelativeMouse(dx, 0);
                if (!dumpedFlick && t == 255) { // mid-flick
                    engine.RequestBackbufferDump(outDir + "/" + preset.name + "_flick.png");
                    dumpedFlick = true;
                }
                WaitHighResMs(hiResTimer, 4.0);
            }
        }

        // Phase C (2.0 s): Counter-strafe ('D' + look left, then 'A' + look right) at 250 Hz
        {
            const int totalTicks = 500;
            bool dumpedStrafe = false;
            for (int t = 0; t < totalTicks && !cancelFlag.load(); ++t) {
                if (t < 250) {
                    keyGuard.SetA(false);
                    keyGuard.SetD(true);
                    SendRelativeMouse(-3, 0);
                } else {
                    keyGuard.SetD(false);
                    keyGuard.SetA(true);
                    SendRelativeMouse(3, 0);
                }
                if (!dumpedStrafe && t == 175) {
                    engine.RequestBackbufferDump(outDir + "/" + preset.name + "_strafe.png");
                    dumpedStrafe = true;
                }
                WaitHighResMs(hiResTimer, 4.0);
            }
            keyGuard.SetA(false);
            keyGuard.SetD(false);
        }

        Sleep(60);
        const BenchFrameStats benchStats = engine.EndBenchWindow();
        const TelemetrySnapshot endSnap = engine.GetTelemetry();

        SweepRowResult row{};
        row.presetName = preset.name;
        row.presentMode = PresentModeStr(preset.cfg.presentMode);
        row.lateLatching = preset.cfg.lateLatchingEnabled;
        row.timestampSource = TimestampStr(preset.cfg.timestampSource);
        row.samplingFilter = SamplingStr(preset.cfg.samplingMode);
        row.hudMask = preset.cfg.hudMaskEnabled;
        row.strafeComp = preset.cfg.strafeCompEnabled ? preset.cfg.strafeCompStrength : 0.0f;
        row.edgeFillMode = EdgeFillStr(preset.cfg.edgeFillMode);
        row.horizontalFov = preset.cfg.horizontalFovDeg;

        row.overlayHzAvg = benchStats.overlayHzAvg;
        row.overlayHzP01 = benchStats.overlayHzP01;
        row.frameTimeP99Ms = benchStats.frameTimeP99Ms;
        row.inputToScanoutAgeMs = benchStats.inputToScanoutAgeAvgMs;
        row.lateLatchDelayMs = benchStats.lateLatchDelayAvgMs;

        row.calibDegPerCount = endSnap.calibration.degreesPerCount;
        row.calibErrPct = 100.0f * (row.calibDegPerCount - kTestSceneGroundTruthDegPerCount) / kTestSceneGroundTruthDegPerCount;
        row.autoLatencyMs = endSnap.latency.autoLatencyMs;
        row.snapErrSignedPx = endSnap.signedSnapErrorPx;
        row.snapErrRmsPx = endSnap.estimatedSnapErrorPx;
        row.snapErrPhaseARmsPx = phaseASnap.estimatedSnapErrorPx;

        const uint32_t acc = endSnap.calibration.acceptedSamples;
        const uint32_t rej = endSnap.calibration.rejectedOutliers;
        row.flowAcceptRatio = (acc + rej > 0)
            ? (100.0f * static_cast<float>(acc) / static_cast<float>(acc + rej))
            : 0.0f;

        row.gpuWarpMs = benchStats.gpuWarpAvgMs;
        row.gpuInpaintMs = benchStats.gpuInpaintAvgMs;
        row.gpuFlowMs = benchStats.gpuFlowAvgMs;
        row.blackBorderPct = benchStats.blackBorderPct;

        AW_LOG_INFO("[Bench] %s -> %.1f Hz (P01=%.1f), Deg=%.5f (%.1f%%), Lat=%.2f ms, SnapRMS=%.2f px (PhA=%.2f px), FlowAcc=%.1f%%, BorderBlack=%.2f%%",
                    row.presetName.c_str(), row.overlayHzAvg, row.overlayHzP01,
                    row.calibDegPerCount, row.calibErrPct, row.autoLatencyMs,
                    row.snapErrRmsPx, row.snapErrPhaseARmsPx, row.flowAcceptRatio, row.blackBorderPct);

        results.push_back(row);
    }

    if (hiResTimer) {
        CloseHandle(hiResTimer);
    }

    // Write CSV
    {
        std::ofstream csv(outDir + "/sweep_results.csv");
        csv << "ConfigPresetName,PresentMode,LateLatching,TimestampSource,SamplingFilter,HudMask,StrafeComp,EdgeFillMode,HorizontalFOV,"
               "OverlayHz_Avg,OverlayHz_P01,FrameTime_P99_ms,InputToScanoutAge_ms,LateLatchDelay_ms,"
               "CalibDegPerCount,CalibErr_Pct,AutoLatency_ms,SnapErr_Signed_px,SnapErr_RMS_px,SnapErr_PhaseA_RMS_px,Flow_AcceptRatio,"
               "GPU_Warp_ms,GPU_Inpaint_ms,GPU_Flow_ms,BlackBorderPixels_Pct\n";
        for (const auto& r : results) {
            char line[1024];
            snprintf(line, sizeof(line),
                     "%s,%s,%d,%s,%s,%d,%.2f,%s,%.1f,%.2f,%.2f,%.3f,%.3f,%.3f,%.5f,%.2f,%.2f,%+.2f,%.2f,%.2f,%.1f,%.4f,%.4f,%.4f,%.2f\n",
                     r.presetName.c_str(), r.presentMode.c_str(), r.lateLatching ? 1 : 0,
                     r.timestampSource.c_str(), r.samplingFilter.c_str(), r.hudMask ? 1 : 0,
                     r.strafeComp, r.edgeFillMode.c_str(), r.horizontalFov,
                     r.overlayHzAvg, r.overlayHzP01, r.frameTimeP99Ms, r.inputToScanoutAgeMs, r.lateLatchDelayMs,
                     r.calibDegPerCount, r.calibErrPct, r.autoLatencyMs,
                     r.snapErrSignedPx, r.snapErrRmsPx, r.snapErrPhaseARmsPx, r.flowAcceptRatio,
                     r.gpuWarpMs, r.gpuInpaintMs, r.gpuFlowMs, r.blackBorderPct);
            csv << line;
        }
    }

    // Write JSON report
    {
        std::ofstream js(outDir + "/sweep_report.json");
        js << "{\n  \"groundTruth\": { \"degPerCount\": " << kTestSceneGroundTruthDegPerCount
           << ", \"horizontalFovDeg\": " << kTestSceneGroundTruthFovDeg << " },\n  \"results\": [\n";
        for (size_t i = 0; i < results.size(); ++i) {
            const auto& r = results[i];
            js << "    {\n"
               << "      \"preset\": \"" << JsonEscape(r.presetName) << "\",\n"
               << "      \"presentMode\": \"" << JsonEscape(r.presentMode) << "\",\n"
               << "      \"lateLatching\": " << (r.lateLatching ? "true" : "false") << ",\n"
               << "      \"timestampSource\": \"" << JsonEscape(r.timestampSource) << "\",\n"
               << "      \"samplingFilter\": \"" << JsonEscape(r.samplingFilter) << "\",\n"
               << "      \"hudMask\": " << (r.hudMask ? "true" : "false") << ",\n"
               << "      \"strafeComp\": " << r.strafeComp << ",\n"
               << "      \"edgeFillMode\": \"" << JsonEscape(r.edgeFillMode) << "\",\n"
               << "      \"horizontalFov\": " << r.horizontalFov << ",\n"
               << "      \"overlayHzAvg\": " << r.overlayHzAvg << ",\n"
               << "      \"overlayHzP01\": " << r.overlayHzP01 << ",\n"
               << "      \"frameTimeP99Ms\": " << r.frameTimeP99Ms << ",\n"
               << "      \"inputToScanoutAgeMs\": " << r.inputToScanoutAgeMs << ",\n"
               << "      \"lateLatchDelayMs\": " << r.lateLatchDelayMs << ",\n"
               << "      \"calibDegPerCount\": " << r.calibDegPerCount << ",\n"
               << "      \"calibErrPct\": " << r.calibErrPct << ",\n"
               << "      \"autoLatencyMs\": " << r.autoLatencyMs << ",\n"
               << "      \"snapErrSignedPx\": " << r.snapErrSignedPx << ",\n"
               << "      \"snapErrRmsPx\": " << r.snapErrRmsPx << ",\n"
               << "      \"snapErrPhaseARmsPx\": " << r.snapErrPhaseARmsPx << ",\n"
               << "      \"flowAcceptRatio\": " << r.flowAcceptRatio << ",\n"
               << "      \"gpuWarpMs\": " << r.gpuWarpMs << ",\n"
               << "      \"gpuInpaintMs\": " << r.gpuInpaintMs << ",\n"
               << "      \"gpuFlowMs\": " << r.gpuFlowMs << ",\n"
               << "      \"blackBorderPct\": " << r.blackBorderPct << "\n"
               << "    }" << ((i + 1 < results.size()) ? "," : "") << "\n";
        }
        js << "  ]\n}\n";
    }

    setStatus("Sweep complete (" + std::to_string(results.size()) + " presets). Saved to " + outDir);
    return results;
}

} // namespace asyncwarp
