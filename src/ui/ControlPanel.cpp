#include "ui/ControlPanel.h"
#include "core/Logger.h"

#include <imgui.h>
#include <algorithm>
#include <cstdio>

namespace asyncwarp {

namespace {

void ApplyQuickPreset(int presetIdx, AsyncWarpConfig& cfg) {
    if (presetIdx == 0) {
        // Recommended (Balanced): 357+ Hz VSync, lowest snap error, clean HUD + Pull-Push Inpaint
        cfg.presentMode = PresentMode::VSyncMonitorRefresh;
        cfg.lateLatchingEnabled = false;
        cfg.timestampSource = TimestampSource::WgcSystemRelativeTime;
        cfg.samplingMode = SamplingMode::CatmullRom5Tap;
        cfg.warpMode = WarpMode::Perspective3DoF;
        cfg.hudMaskEnabled = true;
        cfg.historyCacheEnabled = true;
        cfg.edgeFillMode = EdgeFillMode::PullPushInpaint;
        cfg.strafeCompEnabled = false;
        cfg.motionMode = MotionReprojectionMode::Pure3DoF;
        cfg.autoCalibrateSensitivity = true;
        cfg.autoCalibrateLatency = true;
    } else if (presetIdx == 1) {
        // Ultra-Low Latency (Pure Warp): minimal overhead, unmasked fast warp
        cfg.presentMode = PresentMode::AllowTearing;
        cfg.tearingTargetFps = 360;
        cfg.lateLatchingEnabled = false;
        cfg.timestampSource = TimestampSource::WgcSystemRelativeTime;
        cfg.samplingMode = SamplingMode::Bilinear;
        cfg.warpMode = WarpMode::Perspective3DoF;
        cfg.hudMaskEnabled = false;
        cfg.historyCacheEnabled = false;
        cfg.edgeFillMode = EdgeFillMode::ClampedEdge;
        cfg.strafeCompEnabled = false;
        cfg.motionMode = MotionReprojectionMode::Pure3DoF;
        cfg.autoCalibrateSensitivity = true;
        cfg.autoCalibrateLatency = true;
    } else if (presetIdx == 2) {
        // Singleplayer Smooth (HUD + Inpaint + Dense Flow)
        cfg.presentMode = PresentMode::VSyncMonitorRefresh;
        cfg.lateLatchingEnabled = false;
        cfg.timestampSource = TimestampSource::WgcSystemRelativeTime;
        cfg.samplingMode = SamplingMode::CatmullRom5Tap;
        cfg.warpMode = WarpMode::Perspective3DoF;
        cfg.hudMaskEnabled = true;
        cfg.historyCacheEnabled = true;
        cfg.edgeFillMode = EdgeFillMode::PullPushInpaint;
        cfg.strafeCompEnabled = true;
        cfg.strafeCompStrength = 0.35f;
        cfg.motionMode = MotionReprojectionMode::DenseResidualFlow;
        cfg.autoCalibrateSensitivity = true;
        cfg.autoCalibrateLatency = true;
    }
}

} // namespace

void ControlPanel::ApplyDarkTheme() {
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 0.0f;
    s.FrameRounding = 4.0f;
    s.GrabRounding = 4.0f;
    s.ScrollbarRounding = 4.0f;
    s.FramePadding = ImVec2(7.0f, 4.0f);
    s.ItemSpacing = ImVec2(8.0f, 5.0f);

    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg] = ImVec4(0.08f, 0.09f, 0.11f, 1.00f);
    c[ImGuiCol_ChildBg] = ImVec4(0.11f, 0.12f, 0.15f, 1.00f);
    c[ImGuiCol_FrameBg] = ImVec4(0.16f, 0.18f, 0.22f, 1.00f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.22f, 0.25f, 0.31f, 1.00f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.26f, 0.31f, 0.38f, 1.00f);
    c[ImGuiCol_Header] = ImVec4(0.18f, 0.27f, 0.40f, 0.85f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.24f, 0.38f, 0.56f, 0.95f);
    c[ImGuiCol_Button] = ImVec4(0.20f, 0.33f, 0.50f, 1.00f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.27f, 0.44f, 0.66f, 1.00f);
    c[ImGuiCol_ButtonActive] = ImVec4(0.16f, 0.27f, 0.42f, 1.00f);
    c[ImGuiCol_CheckMark] = ImVec4(0.32f, 0.80f, 0.55f, 1.00f);
    c[ImGuiCol_SliderGrab] = ImVec4(0.32f, 0.68f, 0.92f, 1.00f);
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.45f, 0.80f, 1.00f, 1.00f);
}

void ControlPanel::Render(
    AsyncWarpConfig& cfg,
    const TelemetrySnapshot& telemetry,
    const std::vector<WindowInfo>& windows,
    const std::vector<GpuAdapterInfo>& adapters,
    HWND currentTargetHwnd,
    bool isAttached,
    uint64_t rawPacketCount,
    bool isBenchmarkRunning,
    const std::string& benchmarkStatus,
    ControlPanelActions& outActions) {

    outActions = ControlPanelActions{};
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);

    const ImGuiWindowFlags winFlags =
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse;

    ImGui::Begin("AsyncWarpRoot", nullptr, winFlags);

    // Header + Status Badge
    ImGui::Text("AsyncWarp");
    ImGui::SameLine();
    ImGui::TextDisabled("Zero-Injection 3DoF Reprojection Overlay");
    ImGui::SameLine(ImGui::GetContentRegionAvail().x - 135.0f);

    ImVec4 badgeCol(0.45f, 0.48f, 0.54f, 1.0f);
    const char* badgeText = "DETACHED";
    if (isAttached) {
        if (telemetry.status == EngineStatus::Active) {
            badgeCol = ImVec4(0.18f, 0.85f, 0.45f, 1.0f);
            badgeText = "ACTIVE";
        } else if (telemetry.status == EngineStatus::MenuPaused) {
            badgeCol = ImVec4(0.95f, 0.72f, 0.18f, 1.0f);
            badgeText = "MENU PAUSED";
        } else if (telemetry.status == EngineStatus::Error) {
            badgeCol = ImVec4(0.95f, 0.25f, 0.25f, 1.0f);
            badgeText = "ERROR";
        }
    }
    ImGui::TextColored(badgeCol, "[%s]", badgeText);
    ImGui::TextDisabled("Hotkeys: Alt+Shift+R (Attach/Detach) | Alt+Shift+B (A/B Split) | Alt+Shift+U (Panel)");
    ImGui::Separator();

    // 1. Target Window & Attach/Detach
    if (ImGui::CollapsingHeader("Target Window", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (!windows.empty()) {
            if (currentTargetHwnd) {
                for (int i = 0; i < static_cast<int>(windows.size()); ++i) {
                    if (windows[i].hwnd == currentTargetHwnd) {
                        m_selectedWindowIdx = i;
                        break;
                    }
                }
            }
            m_selectedWindowIdx = std::clamp(m_selectedWindowIdx, 0, static_cast<int>(windows.size()) - 1);

            auto windowLabel = [&](int idx) -> std::string {
                const auto& w = windows[idx];
                char buf[320];
                snprintf(buf, sizeof(buf), "%s (%dx%d) [%s]",
                         w.titleUtf8.c_str(), w.width, w.height,
                         w.processNameUtf8.empty() ? "app" : w.processNameUtf8.c_str());
                return std::string(buf);
            };

            ImGui::SetNextItemWidth(-90.0f);
            const std::string preview = windowLabel(m_selectedWindowIdx);
            if (ImGui::BeginCombo("##TargetWin", preview.c_str())) {
                for (int i = 0; i < static_cast<int>(windows.size()); ++i) {
                    const bool selected = (i == m_selectedWindowIdx);
                    const std::string lbl = windowLabel(i);
                    if (ImGui::Selectable(lbl.c_str(), selected)) {
                        m_selectedWindowIdx = i;
                    }
                    if (selected) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            ImGui::SetItemTooltip("Select borderless or windowed game to capture via WGC without injection.");

            ImGui::SameLine();
            if (ImGui::Button("Refresh", ImVec2(80.0f, 0.0f))) {
                outActions.requestRefreshWindows = true;
            }
            ImGui::SetItemTooltip("Rescan visible desktop windows.");
            outActions.selectedTargetHwnd = windows[m_selectedWindowIdx].hwnd;
        } else {
            ImGui::TextDisabled("No eligible windows found.");
            ImGui::SameLine();
            if (ImGui::Button("Refresh")) {
                outActions.requestRefreshWindows = true;
            }
        }

        if (!isAttached) {
            ImGui::BeginDisabled(outActions.selectedTargetHwnd == nullptr);
            if (ImGui::Button("Attach Overlay (Alt+Shift+R)", ImVec2(-1.0f, 28.0f))) {
                outActions.requestAttach = true;
            }
            ImGui::EndDisabled();
            ImGui::SetItemTooltip("Start click-through reprojection overlay over the selected window.");
        } else {
            if (ImGui::Button("Detach Overlay (Alt+Shift+R)", ImVec2(-1.0f, 28.0f))) {
                outActions.requestDetach = true;
            }
            ImGui::SetItemTooltip("Stop capture and close the overlay window.");
        }

        if (!isBenchmarkRunning) {
            ImGui::BeginDisabled(!isAttached || outActions.selectedTargetHwnd == nullptr);
            if (ImGui::Button("Run Auto-Benchmark (Phase 8 4-Mode Sweep)", ImVec2(-1.0f, 24.0f))) {
                outActions.requestRunBenchmark = true;
            }
            ImGui::EndDisabled();
            ImGui::SetItemTooltip("Run automated SendInput yaw/flick/strafe sweep and export CSV + PNGs.");
        } else {
            if (ImGui::Button("Cancel Auto-Benchmark", ImVec2(-1.0f, 24.0f))) {
                outActions.requestCancelBenchmark = true;
            }
        }
        if (!benchmarkStatus.empty()) {
            ImGui::TextColored(ImVec4(0.45f, 0.85f, 1.0f, 1.0f), "%s", benchmarkStatus.c_str());
        }
    }

    // 2. Quick Preset
    const char* presetNames[] = {
        "Recommended (Balanced)",
        "Ultra-Low Latency (Pure Warp)",
        "Singleplayer Smooth (HUD + Inpaint)"
    };
    if (ImGui::Combo("Quick Preset", &m_selectedPresetIdx, presetNames, IM_ARRAYSIZE(presetNames))) {
        ApplyQuickPreset(m_selectedPresetIdx, cfg);
        outActions.configChanged = true;
    }
    ImGui::SetItemTooltip("One-click tuning profile; Recommended (Balanced) is calibrated from the live 360 Hz sweep.");

    // 3. Core Settings
    if (ImGui::CollapsingHeader("Core Settings", ImGuiTreeNodeFlags_DefaultOpen)) {
        int motionInt = static_cast<int>(cfg.motionMode);
        const char* motionModes[] = {
            "3DoF Pure Rotation (Fastest + WASD History Guard)",
            "3DoF + Dense Residual Flow (WASD Parallax)",
            "6DoF Async 2.5D AI Depth (Depth Anything V2)",
            "NVIDIA Latewarp (Official BYO DLL)"
        };
        if (ImGui::Combo("Motion Reprojection", &motionInt, motionModes, IM_ARRAYSIZE(motionModes))) {
            cfg.motionMode = static_cast<MotionReprojectionMode>(motionInt);
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Choose 3DoF rotation, Dense Flow parallax, Async 2.5D AI Depth, or NVIDIA Latewarp (BYO nvngx_latewarp.dll).");
        if (cfg.motionMode == MotionReprojectionMode::NvidiaLatewarp) {
            if (telemetry.latewarpReady) {
                ImGui::TextColored(ImVec4(0.35f, 0.95f, 0.55f, 1.0f), "Latewarp DLL: %s", telemetry.latewarpStatus.c_str());
            } else {
                ImGui::TextColored(ImVec4(1.0f, 0.70f, 0.25f, 1.0f), "Latewarp Fallback -> Mode 3: %s",
                                   telemetry.latewarpStatus.empty() ? "Place nvngx_latewarp.dll next to AsyncWarp.exe" : telemetry.latewarpStatus.c_str());
            }
        }

        if (ImGui::SliderFloat("Horizontal FOV (deg)", &cfg.horizontalFovDeg, 50.0f, 125.0f, "%.1f")) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Match your in-game horizontal FOV so 3DoF ray reprojection and auto-calibration stay exact.");

        if (ImGui::Checkbox("Auto-Calibrate Sensitivity", &cfg.autoCalibrateSensitivity)) {
            if (!cfg.autoCalibrateSensitivity) {
                cfg.degreesPerCount = telemetry.calibration.degreesPerCount;
            }
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Continuously learn degrees-per-mouse-count from GPU optical flow.");
        ImGui::SameLine();
        if (ImGui::Checkbox("Freeze##Sens", &cfg.freezeCalibration)) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Lock current calibrated sensitivity against further updates.");
        if (!cfg.autoCalibrateSensitivity) {
            if (ImGui::SliderFloat("Deg / Count", &cfg.degreesPerCount, 0.0010f, 0.2000f, "%.4f")) {
                outActions.configChanged = true;
            }
            ImGui::SetItemTooltip("Manual camera rotation angle per raw mouse count.");
        }

        if (ImGui::Checkbox("Auto-Calibrate Latency", &cfg.autoCalibrateLatency)) {
            if (!cfg.autoCalibrateLatency) {
                cfg.latencyCompensationMs = telemetry.latency.autoLatencyMs;
            }
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Automatically align Raw Input timestamps with WGC frame capture latency.");
        ImGui::SameLine();
        if (ImGui::Checkbox("Freeze##Lat", &cfg.freezeLatencyCalibration)) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Lock current solved capture latency offset.");
        if (!cfg.autoCalibrateLatency) {
            if (ImGui::SliderFloat("Latency Comp (ms)", &cfg.latencyCompensationMs, -20.0f, 120.0f, "%.1f ms")) {
                outActions.configChanged = true;
            }
            ImGui::SetItemTooltip("Manual capture-to-present latency offset in milliseconds.");
        }

        if (ImGui::Checkbox("HUD Persistence Mask", &cfg.hudMaskEnabled)) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Detect static UI (crosshair, radar, bars), prevent HUD ghosting, and keep HUD pinned.");

        int edgeInt = static_cast<int>(cfg.edgeFillMode);
        const char* edgeNames[] = {
            "Black (Debug)",
            "Clamped / Extended Edge",
            "Soft Blur Stretch",
            "Dithered Blend",
            "Pull-Push Inpaint (Reflex-Style)"
        };
        if (ImGui::Combo("Edge Fill Mode", &edgeInt, edgeNames, IM_ARRAYSIZE(edgeNames))) {
            cfg.edgeFillMode = static_cast<EdgeFillMode>(edgeInt);
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("How newly revealed borders and HUD-erased holes are reconstructed during fast turns.");
    }

    // 4. Compact Live Telemetry
    if (ImGui::CollapsingHeader("Live Telemetry", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (telemetry.status == EngineStatus::Error && !telemetry.statusDetail.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "Error: %s", telemetry.statusDetail.c_str());
        }

        ImGui::Columns(2, "telCols", false);
        ImGui::Text("Game / Overlay: %.1f / %.1f Hz", telemetry.capturedGameFps, telemetry.overlayRefreshFps);
        ImGui::Text("GPU Warp+Inpaint: %.3f + %.3f ms%s",
                    telemetry.gpuTimings.reprojectMs, telemetry.gpuTimings.inpaintPullPushMs,
                    (cfg.motionMode == MotionReprojectionMode::NvidiaLatewarp && telemetry.latewarpReady) ? " (LW)" : "");
        if (cfg.motionMode == MotionReprojectionMode::NvidiaLatewarp || telemetry.gpuTimings.latewarpMs > 0.0f) {
            ImGui::Text("Latewarp: %.3f ms (%s)",
                        telemetry.gpuTimings.latewarpMs,
                        telemetry.latewarpReady ? (telemetry.latewarpVersion.empty() ? "Ready" : telemetry.latewarpVersion.c_str()) : "Fallback");
        }
        ImGui::Text("Scanout Age: %.3f ms (Latch %.2f)",
                    telemetry.inputToScanoutAgeMs, telemetry.lateLatchDelayMs);
        ImGui::NextColumn();
        ImGui::Text("Calib: %.5f deg/cnt | %.2f ms",
                    telemetry.calibration.degreesPerCount, telemetry.latency.autoLatencyMs);
        ImGui::Text("Snap Err (Sgn/RMS): %+.2f / %.2f px",
                    telemetry.signedSnapErrorPx, telemetry.estimatedSnapErrorPx);
        ImGui::Text("Flow Inliers: %u/%u (Acc %u | Rej %u)%s",
                    telemetry.calibration.inlierBlockCount,
                    telemetry.calibration.validBlockCount,
                    telemetry.calibration.acceptedSamples,
                    telemetry.calibration.rejectedOutliers,
                    telemetry.calibration.highParallaxStrafe ? " [STRAFE]" : "");
        ImGui::Columns(1);
        const char* wasdLabel = telemetry.moveState.wasdActive ? "ACTIVE" : "Idle";
        if (telemetry.depthReady) {
            ImGui::Text("Depth Infer: %.2f ms (Flow %.2f ms) | WASD: %s (X:%+d Z:%+d)",
                        telemetry.depthInferenceMs,
                        telemetry.gpuTimings.denseFlowMs,
                        wasdLabel,
                        telemetry.moveState.moveAxisX,
                        telemetry.moveState.moveAxisZ);
        } else {
            ImGui::Text("Depth: %s (Flow %.2f ms) | WASD: %s (X:%+d Z:%+d)",
                        telemetry.depthStatus.empty() ? "Idle" : telemetry.depthStatus.c_str(),
                        telemetry.gpuTimings.denseFlowMs,
                        wasdLabel,
                        telemetry.moveState.moveAxisX,
                        telemetry.moveState.moveAxisZ);
        }

        ImGui::PlotLines("Overlay FPS", telemetry.overlayFpsHistory.data(),
                         static_cast<int>(telemetry.overlayFpsHistory.size()),
                         0, nullptr, 0.0f, 400.0f, ImVec2(-1.0f, 36.0f));
        ImGui::PlotLines("GPU Warp (ms)", telemetry.gpuWarpMsHistory.data(),
                         static_cast<int>(telemetry.gpuWarpMsHistory.size()),
                         0, nullptr, 0.0f, 2.0f, ImVec2(-1.0f, 36.0f));
    }

    // 5. Advanced & Diagnostics (collapsed by default)
    if (ImGui::CollapsingHeader("Advanced & Diagnostics")) {
        if (!adapters.empty()) {
            int adapterIdx = static_cast<int>((std::min)(cfg.adapterIndex, static_cast<uint32_t>(adapters.size() - 1)));
            auto adapterLabel = [&](int idx) -> std::string {
                const auto& a = adapters[idx];
                char buf[200];
                snprintf(buf, sizeof(buf), "[%u] %s (%llu MB)", a.index, a.nameUtf8.c_str(),
                         static_cast<unsigned long long>(a.dedicatedVramMB));
                return std::string(buf);
            };
            const std::string adPreview = adapterLabel(adapterIdx);
            if (ImGui::BeginCombo("GPU Adapter", adPreview.c_str())) {
                for (int i = 0; i < static_cast<int>(adapters.size()); ++i) {
                    const bool sel = (i == adapterIdx);
                    const std::string lbl = adapterLabel(i);
                    if (ImGui::Selectable(lbl.c_str(), sel)) {
                        cfg.adapterIndex = static_cast<uint32_t>(i);
                        outActions.configChanged = true;
                    }
                    if (sel) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            ImGui::SetItemTooltip("Select DXGI GPU adapter used to run reprojection shaders.");
        }

        int presentInt = static_cast<int>(cfg.presentMode);
        const char* presentModes[] = { "VSync (Monitor Refresh)", "Allow Tearing (Low Latency)" };
        if (ImGui::Combo("Present Mode", &presentInt, presentModes, IM_ARRAYSIZE(presentModes))) {
            cfg.presentMode = static_cast<PresentMode>(presentInt);
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("VSync Flip-Discard runs smoothly at native monitor Hz; Allow Tearing caps to target FPS.");
        if (cfg.presentMode == PresentMode::AllowTearing) {
            if (ImGui::SliderInt("Tearing Target FPS", &cfg.tearingTargetFps, 120, 480)) {
                outActions.configChanged = true;
            }
            ImGui::SetItemTooltip("Software frame pacing cap when Allow Tearing is active.");
        }

        int dbgInt = static_cast<int>(cfg.debugView);
        const char* dbgNames[] = {
            "Final Output",
            "A/B Split Screen (Left: Raw, Right: Warped)",
            "HUD Persistence Mask Heatmap",
            "Optical Flow Vectors / Motion Grid",
            "Background History Cache",
            "Dense Residual Flow",
            "Depth Map Heatmap"
        };
        if (ImGui::Combo("Debug View", &dbgInt, dbgNames, IM_ARRAYSIZE(dbgNames))) {
            cfg.debugView = static_cast<DebugViewMode>(dbgInt);
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Switch between final output and internal pipeline debug visualizations (Alt+Shift+B).");
        if (cfg.debugView == DebugViewMode::ABSplitScreen) {
            if (ImGui::SliderFloat("A/B Split Position", &cfg.abSplitPosition, 0.05f, 0.95f, "%.2f")) {
                outActions.configChanged = true;
            }
        }

        int warpInt = static_cast<int>(cfg.warpMode);
        const char* warpModes[] = { "3DoF Perspective Ray Warp", "2D Planar UV Shift", "Off (Pass-through)" };
        if (ImGui::Combo("Warp Mode", &warpInt, warpModes, IM_ARRAYSIZE(warpModes))) {
            cfg.warpMode = static_cast<WarpMode>(warpInt);
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("3DoF pinhole perspective rotation vs naive 2D shift vs raw pass-through.");

        int sampInt = static_cast<int>(cfg.samplingMode);
        const char* sampModes[] = { "Catmull-Rom 5-Tap (Sharp)", "Bilinear" };
        if (ImGui::Combo("Sampling Filter", &sampInt, sampModes, IM_ARRAYSIZE(sampModes))) {
            cfg.samplingMode = static_cast<SamplingMode>(sampInt);
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Catmull-Rom 5-Tap preserves sharp grid edges during continuous sub-pixel panning.");

        int tsInt = static_cast<int>(cfg.timestampSource);
        const char* tsModes[] = { "WGC SystemRelativeTime", "Arrival QPC" };
        if (ImGui::Combo("Timestamp Source", &tsInt, tsModes, IM_ARRAYSIZE(tsModes))) {
            cfg.timestampSource = static_cast<TimestampSource>(tsInt);
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Choose DWM SystemRelativeTime or callback arrival QPC as frame timestamp origin.");

        if (ImGui::Checkbox("Late Latching (JIT Scanout)", &cfg.lateLatchingEnabled)) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Delay warp dispatch until just before next VBlank (helpful on 60-144 Hz; off recommended at 360 Hz).");
        if (cfg.lateLatchingEnabled) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(130.0f);
            if (ImGui::SliderFloat("Margin", &cfg.scanoutSafetyMarginMs, 0.10f, 2.00f, "%.2f ms")) {
                outActions.configChanged = true;
            }
            ImGui::SetItemTooltip("Target lead time before VBlank for late-latching warp + Present.");
        }

        if (ImGui::SliderFloat("Max Warp Clamp (deg)", &cfg.maxWarpDeg, 2.0f, 40.0f, "%.1f")) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Clamp maximum angular reprojection displacement to prevent extreme stretching.");

        if (ImGui::Checkbox("Strafe Compensation (Exp.)", &cfg.strafeCompEnabled)) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Extrapolate residual screen-space translational flow during steady strafing.");
        if (cfg.strafeCompEnabled) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(130.0f);
            if (ImGui::SliderFloat("Strength", &cfg.strafeCompStrength, 0.0f, 1.0f, "%.2f")) {
                outActions.configChanged = true;
            }
        }

        if (ImGui::SliderFloat("Extrapolation Strength", &cfg.extrapolationStrength, 0.0f, 1.25f, "%.2f")) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Scale factor for Dense Residual Flow and 6DoF translation extrapolation between game frames.");
        if (ImGui::SliderFloat("WASD Brake (ms)", &cfg.wasdBrakeMs, 2.0f, 50.0f, "%.1f ms")) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Exponential decay time constant when releasing WASD movement keys to prevent stop overshoot.");
        if (ImGui::SliderFloat("Disocclusion Threshold", &cfg.disocclusionThreshold, 0.03f, 0.60f, "%.2f")) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Inverse-depth jump threshold used by 2.5D AI Depth Warp to flag newly revealed disocclusion holes.");
        ImGui::Text("Depth Model: %s (%.2f ms)",
                    telemetry.depthStatus.empty() ? "Not initialized" : telemetry.depthStatus.c_str(),
                    telemetry.depthInferenceMs);
        ImGui::SetItemTooltip("Asynchronous DirectML Depth Anything V2 Small inference status and latency.");

        if (ImGui::Checkbox("Invert Y Axis", &cfg.invertY)) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Invert vertical mouse pitch polarity for both calibration and warping.");
        ImGui::SameLine();
        if (ImGui::Button("Reset Calib")) {
            outActions.requestResetCalibration = true;
        }
        ImGui::SetItemTooltip("Reset sensitivity auto-calibrator back to initial value.");
        ImGui::SameLine();
        if (ImGui::Button("Reset Lat")) {
            outActions.requestResetLatency = true;
        }
        ImGui::SetItemTooltip("Reset latency solver window and re-acquire alignment.");

        ImGui::Separator();
        if (ImGui::Checkbox("6-Frame History Ring", &cfg.historyCacheEnabled)) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Cache last 6 real game frames to fill newly exposed edges and HUD-erased holes.");
        ImGui::SameLine();
        if (ImGui::Checkbox("1/2 Res Ring", &cfg.historyCacheHalfRes)) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Store history ring at half resolution to cut VRAM bandwidth.");
        if (cfg.historyCacheEnabled) {
            if (ImGui::SliderFloat("History TTL (ms)", &cfg.historyTtlMs, 80.0f, 800.0f, "%.0f ms")) {
                outActions.configChanged = true;
            }
            ImGui::SetItemTooltip("Expire history slots older than TTL so moving objects do not leave stale pixels.");
        }

        if (cfg.hudMaskEnabled) {
            if (ImGui::SliderFloat("HUD Mask Threshold", &cfg.hudMaskThreshold, 0.15f, 0.90f, "%.2f")) {
                outActions.configChanged = true;
            }
            ImGui::SetItemTooltip("Persistence confidence cutoff for pinning HUD elements unwarped.");
            ImGui::SameLine();
            if (ImGui::Button("Clear Mask")) {
                outActions.requestClearHudMask = true;
            }
        }

        if (ImGui::Checkbox("Overlay Crosshair (Zero-Lag)", &cfg.overlayCrosshairEnabled)) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Render a crisp centered overlay reticle unaffected by capture latency.");
        if (cfg.overlayCrosshairEnabled) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(120.0f);
            if (ImGui::SliderFloat("Size", &cfg.overlayCrosshairSize, 2.0f, 20.0f, "%.0f px")) {
                outActions.configChanged = true;
            }
        }

        ImGui::Separator();
        int menuInt = static_cast<int>(cfg.menuPauseMode);
        const char* menuModes[] = { "Auto (Cursor + Clip Bounds)", "Force Active", "Force Paused" };
        if (ImGui::Combo("Menu Pause Mode", &menuInt, menuModes, IM_ARRAYSIZE(menuModes))) {
            cfg.menuPauseMode = static_cast<MenuPauseMode>(menuInt);
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Automatically bypass warping when an unlocked cursor/menu is detected.");
        if (ImGui::Checkbox("Keep Active When Unfocused", &cfg.keepActiveWhenUnfocused)) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Keep warping live even when clicking the Control Panel window.");

        if (ImGui::Checkbox("Forced Borderless Overscan", &cfg.overscanEnabled)) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Expand borderless game slightly past monitor bounds for real overscan pixels.");
        if (cfg.overscanEnabled) {
            if (ImGui::SliderFloat("Overscan Margin %", &cfg.overscanMarginPct, 1.0f, 10.0f, "%.1f%%")) {
                outActions.configChanged = true;
            }
        }
        if (ImGui::Checkbox("Force Full Monitor Overlay", &cfg.forceFullMonitorOverlay)) {
            outActions.configChanged = true;
        }
        ImGui::SetItemTooltip("Cover full monitor bounds instead of only the game client area.");

        ImGui::Separator();
        ImGui::TextDisabled("Flow %.3f ms | HUD %.3f ms | Ring %.3f ms | Div %.2f deg | Pkts %llu | GPU %+d | TS %s",
                            telemetry.gpuTimings.opticalFlowMs,
                            telemetry.gpuTimings.hudMaskMs,
                            telemetry.gpuTimings.historyCacheMs,
                            telemetry.calibration.parallaxDivergencePx,
                            static_cast<unsigned long long>(rawPacketCount),
                            telemetry.gpuThreadPriority,
                            telemetry.usingSystemRelativeTime ? "SysRel" : "ArrivalQPC");

        if (ImGui::Checkbox("UI Always On Top", &cfg.uiAlwaysOnTop)) {
            outActions.configChanged = true;
            outActions.alwaysOnTopChanged = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Reload Shaders")) {
            outActions.requestReloadShaders = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Save Config")) {
            outActions.requestSaveConfig = true;
        }
        ImGui::SameLine();
        ImGui::Checkbox("Logs", &m_showLogs);
    }

    if (!telemetry.lastShaderError.empty()) {
        ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "Shader Error: %s",
                           telemetry.lastShaderError.c_str());
    }

    if (m_showLogs) {
        ImGui::BeginChild("LogBox", ImVec2(-1.0f, 120.0f), true);
        auto logs = Logger::Instance().Snapshot();
        for (const auto& entry : logs) {
            ImVec4 col(0.82f, 0.85f, 0.90f, 1.0f);
            if (entry.level == LogLevel::Warn) col = ImVec4(0.95f, 0.78f, 0.25f, 1.0f);
            else if (entry.level == LogLevel::Error) col = ImVec4(1.0f, 0.35f, 0.35f, 1.0f);
            ImGui::TextColored(col, "[%6.2f] %s", entry.timeSec, entry.message.c_str());
        }
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 5.0f) {
            ImGui::SetScrollHereY(1.0f);
        }
        ImGui::EndChild();
    }

    ImGui::End();
}

} // namespace asyncwarp
