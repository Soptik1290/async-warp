#include "ui/ControlPanel.h"
#include "core/Logger.h"

#include <imgui.h>
#include <algorithm>
#include <cstdio>

namespace asyncwarp {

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

    // Target Window Selection
    if (ImGui::CollapsingHeader("Target & GPU Adapter", ImGuiTreeNodeFlags_DefaultOpen)) {
        // Keep selection synchronized with currentTargetHwnd if attached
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
            ImGui::SameLine();
            if (ImGui::Button("Refresh", ImVec2(80.0f, 0.0f))) {
                outActions.requestRefreshWindows = true;
            }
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
        } else {
            if (ImGui::Button("Detach Overlay (Alt+Shift+R)", ImVec2(-1.0f, 28.0f))) {
                outActions.requestDetach = true;
            }
        }

        // GPU Adapter selector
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
        }

        int presentInt = static_cast<int>(cfg.presentMode);
        const char* presentModes[] = { "VSync (Monitor Refresh)", "Allow Tearing (Low Latency)" };
        if (ImGui::Combo("Present Mode", &presentInt, presentModes, IM_ARRAYSIZE(presentModes))) {
            cfg.presentMode = static_cast<PresentMode>(presentInt);
            outActions.configChanged = true;
        }
        if (cfg.presentMode == PresentMode::AllowTearing) {
            if (ImGui::SliderInt("Tearing Target FPS", &cfg.tearingTargetFps, 120, 480)) {
                outActions.configChanged = true;
            }
        }
    }

    // Live Telemetry
    if (ImGui::CollapsingHeader("Live Telemetry", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (telemetry.status == EngineStatus::Error && !telemetry.statusDetail.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "Error: %s", telemetry.statusDetail.c_str());
        }

        ImGui::Columns(2, "telCols", false);
        ImGui::Text("Captured Game FPS:  %.1f", telemetry.capturedGameFps);
        ImGui::Text("Overlay Refresh:    %.1f Hz", telemetry.overlayRefreshFps);
        ImGui::Text("GPU Warp + Inpaint: %.3f + %.3f ms",
                    telemetry.gpuTimings.reprojectMs, telemetry.gpuTimings.inpaintPullPushMs);
        ImGui::Text("Input->Scanout Age: %.3f ms (Latch %.2f ms)",
                    telemetry.inputToScanoutAgeMs, telemetry.lateLatchDelayMs);
        ImGui::Text("WGC Frame Jitter:   %.2f ms", telemetry.wgcJitterMs);
        ImGui::NextColumn();
        ImGui::Text("Mouse Delta:        (%d, %d)", telemetry.currentDeltaX, telemetry.currentDeltaY);
        ImGui::Text("Applied Warp:       (%.2f, %.2f) deg", telemetry.currentWarpYawDeg, telemetry.currentWarpPitchDeg);
        ImGui::Text("Calib Deg/Count:    %.5f | Lat: %.2f ms",
                    telemetry.calibration.degreesPerCount, telemetry.latency.autoLatencyMs);
        ImGui::Text("Snap Err (Sgn/RMS): %+.2f / %.2f px",
                    telemetry.signedSnapErrorPx, telemetry.estimatedSnapErrorPx);
        ImGui::Text("GPU Prio: %+d | Packets: %llu",
                    telemetry.gpuThreadPriority, static_cast<unsigned long long>(rawPacketCount));
        ImGui::Columns(1);

        ImGui::TextDisabled("Flow: %.3f ms | HUD: %.3f ms | Ring: %.3f ms | Cap: %ux%u | TS: %s%s",
                            telemetry.gpuTimings.opticalFlowMs,
                            telemetry.gpuTimings.hudMaskMs,
                            telemetry.gpuTimings.historyCacheMs,
                            telemetry.captureWidth,
                            telemetry.captureHeight,
                            telemetry.usingSystemRelativeTime ? "SysRelTime" : "ArrivalQPC",
                            telemetry.calibration.highParallaxStrafe ? " [STRAFE GUARD]" : "");

        ImGui::PlotLines("Overlay FPS", telemetry.overlayFpsHistory.data(),
                         static_cast<int>(telemetry.overlayFpsHistory.size()),
                         0, nullptr, 0.0f, 400.0f, ImVec2(-1.0f, 42.0f));
        ImGui::PlotLines("GPU Warp (ms)", telemetry.gpuWarpMsHistory.data(),
                         static_cast<int>(telemetry.gpuWarpMsHistory.size()),
                         0, nullptr, 0.0f, 2.0f, ImVec2(-1.0f, 42.0f));
    }

    // Debug View & Reprojection
    if (ImGui::CollapsingHeader("Reprojection & Debug View", ImGuiTreeNodeFlags_DefaultOpen)) {
        int dbgInt = static_cast<int>(cfg.debugView);
        const char* dbgNames[] = {
            "Final Output",
            "A/B Split Screen (Left: Raw, Right: Warped)",
            "HUD Persistence Mask Heatmap",
            "Optical Flow Vectors / Motion Grid",
            "Background History Cache"
        };
        if (ImGui::Combo("Debug View", &dbgInt, dbgNames, IM_ARRAYSIZE(dbgNames))) {
            cfg.debugView = static_cast<DebugViewMode>(dbgInt);
            outActions.configChanged = true;
        }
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

        if (ImGui::SliderFloat("Horizontal FOV (deg)", &cfg.horizontalFovDeg, 50.0f, 125.0f, "%.1f")) {
            outActions.configChanged = true;
        }
        if (ImGui::SliderFloat("Max Warp Clamp (deg)", &cfg.maxWarpDeg, 2.0f, 40.0f, "%.1f")) {
            outActions.configChanged = true;
        }

        int sampInt = static_cast<int>(cfg.samplingMode);
        const char* sampModes[] = { "Catmull-Rom 5-Tap (Sharp)", "Bilinear" };
        if (ImGui::Combo("Sampling Filter", &sampInt, sampModes, IM_ARRAYSIZE(sampModes))) {
            cfg.samplingMode = static_cast<SamplingMode>(sampInt);
            outActions.configChanged = true;
        }

        int tsInt = static_cast<int>(cfg.timestampSource);
        const char* tsModes[] = { "WGC SystemRelativeTime", "Arrival QPC" };
        if (ImGui::Combo("Timestamp Source", &tsInt, tsModes, IM_ARRAYSIZE(tsModes))) {
            cfg.timestampSource = static_cast<TimestampSource>(tsInt);
            outActions.configChanged = true;
        }

        if (ImGui::Checkbox("Late Latching (JIT Scanout)", &cfg.lateLatchingEnabled)) {
            outActions.configChanged = true;
        }
        if (cfg.lateLatchingEnabled) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(140.0f);
            if (ImGui::SliderFloat("Margin", &cfg.scanoutSafetyMarginMs, 0.10f, 2.00f, "%.2f ms")) {
                outActions.configChanged = true;
            }
        }

        ImGui::Separator();
        if (ImGui::Checkbox("Auto-Calibrate Latency", &cfg.autoCalibrateLatency)) {
            if (!cfg.autoCalibrateLatency) {
                cfg.latencyCompensationMs = telemetry.latency.autoLatencyMs;
            }
            outActions.configChanged = true;
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("Freeze Latency", &cfg.freezeLatencyCalibration)) {
            outActions.configChanged = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Reset Lat")) {
            outActions.requestResetLatency = true;
        }

        float displayLat = cfg.autoCalibrateLatency ? telemetry.latency.autoLatencyMs : cfg.latencyCompensationMs;
        ImGui::BeginDisabled(cfg.autoCalibrateLatency);
        if (ImGui::SliderFloat("Latency Comp (ms)", &displayLat, -20.0f, 120.0f, "%.1f ms")) {
            cfg.latencyCompensationMs = displayLat;
            outActions.configChanged = true;
        }
        ImGui::EndDisabled();
        ImGui::TextDisabled("Latency Solver -> Auto: %.2f ms | Window: %u | Solves: %u",
                            telemetry.latency.autoLatencyMs,
                            telemetry.latency.sampleWindowSize,
                            telemetry.latency.solverUpdates);

        if (ImGui::Checkbox("Strafe Compensation (Exp.)", &cfg.strafeCompEnabled)) {
            outActions.configChanged = true;
        }
        if (cfg.strafeCompEnabled) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(140.0f);
            if (ImGui::SliderFloat("Strength", &cfg.strafeCompStrength, 0.0f, 1.0f, "%.2f")) {
                outActions.configChanged = true;
            }
        }
    }

    // Sensitivity Calibration
    if (ImGui::CollapsingHeader("Sensitivity Calibration (Optical Flow)", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (ImGui::Checkbox("Auto-Calibrate Sensitivity", &cfg.autoCalibrateSensitivity)) {
            if (!cfg.autoCalibrateSensitivity) {
                cfg.degreesPerCount = telemetry.calibration.degreesPerCount;
            }
            outActions.configChanged = true;
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("Freeze Calibration", &cfg.freezeCalibration)) {
            outActions.configChanged = true;
        }

        float displayDeg = cfg.autoCalibrateSensitivity ? telemetry.calibration.degreesPerCount : cfg.degreesPerCount;
        ImGui::BeginDisabled(cfg.autoCalibrateSensitivity);
        if (ImGui::SliderFloat("Deg / Count", &displayDeg, 0.0010f, 0.2000f, "%.4f")) {
            cfg.degreesPerCount = displayDeg;
            outActions.configChanged = true;
        }
        ImGui::EndDisabled();

        if (ImGui::Checkbox("Invert Y Axis", &cfg.invertY)) {
            outActions.configChanged = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Reset Calibration")) {
            outActions.requestResetCalibration = true;
        }
        ImGui::TextDisabled("Valid: %u (Inliers: %u) | Div: %.2f px | Acc: %u | Rej: %u | Flow: (%.2f, %.2f)",
                            telemetry.calibration.validBlockCount,
                            telemetry.calibration.inlierBlockCount,
                            telemetry.calibration.parallaxDivergencePx,
                            telemetry.calibration.acceptedSamples,
                            telemetry.calibration.rejectedOutliers,
                            telemetry.calibration.lastMeasuredDispPxX,
                            telemetry.calibration.lastMeasuredDispPxY);
    }

    // Workarounds: HUD Mask, Edge Fill, History Ring, Menu Detection, Overscan
    if (ImGui::CollapsingHeader("Workarounds (HUD Mask, Edge Fill, Menu, Overscan)", ImGuiTreeNodeFlags_DefaultOpen)) {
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

        if (ImGui::Checkbox("6-Frame History Ring", &cfg.historyCacheEnabled)) {
            outActions.configChanged = true;
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("1/2 Res Ring", &cfg.historyCacheHalfRes)) {
            outActions.configChanged = true;
        }
        if (cfg.historyCacheEnabled) {
            if (ImGui::SliderFloat("History TTL (ms)", &cfg.historyTtlMs, 80.0f, 800.0f, "%.0f ms")) {
                outActions.configChanged = true;
            }
        }

        ImGui::Separator();
        if (ImGui::Checkbox("Temporal HUD Persistence Mask", &cfg.hudMaskEnabled)) {
            outActions.configChanged = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Clear Mask")) {
            outActions.requestClearHudMask = true;
        }
        if (cfg.hudMaskEnabled) {
            if (ImGui::SliderFloat("HUD Mask Threshold", &cfg.hudMaskThreshold, 0.15f, 0.90f, "%.2f")) {
                outActions.configChanged = true;
            }
        }

        if (ImGui::Checkbox("Overlay Crosshair (Zero-Lag)", &cfg.overlayCrosshairEnabled)) {
            outActions.configChanged = true;
        }
        if (cfg.overlayCrosshairEnabled) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(130.0f);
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
        if (ImGui::Checkbox("Keep Active When Target Unfocused", &cfg.keepActiveWhenUnfocused)) {
            outActions.configChanged = true;
        }

        ImGui::Separator();
        if (ImGui::Checkbox("Experimental Forced Borderless Overscan", &cfg.overscanEnabled)) {
            outActions.configChanged = true;
        }
        if (cfg.overscanEnabled) {
            if (ImGui::SliderFloat("Overscan Margin %", &cfg.overscanMarginPct, 1.0f, 10.0f, "%.1f%%")) {
                outActions.configChanged = true;
            }
        }
        if (ImGui::Checkbox("Force Full Monitor Overlay", &cfg.forceFullMonitorOverlay)) {
            outActions.configChanged = true;
        }
    }

    // Tools & Footer
    ImGui::Separator();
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
    ImGui::Checkbox("Show Logs", &m_showLogs);

    if (!telemetry.lastShaderError.empty()) {
        ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "Shader Error: %s",
                           telemetry.lastShaderError.c_str());
    }

    if (m_showLogs) {
        ImGui::BeginChild("LogBox", ImVec2(-1.0f, 135.0f), true);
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
