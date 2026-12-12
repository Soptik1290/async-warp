#pragma once

#include "core/Config.h"
#include "core/WindowEnumerator.h"
#include "pipeline/Dx11Device.h"
#include "pipeline/ReprojectionEngine.h"

#include <Windows.h>
#include <vector>

namespace asyncwarp {

struct ControlPanelActions {
    bool requestAttach = false;
    bool requestDetach = false;
    bool requestRefreshWindows = false;
    bool requestResetCalibration = false;
    bool requestResetLatency = false;
    bool requestClearHudMask = false;
    bool requestReloadShaders = false;
    bool requestSaveConfig = false;
    bool requestRunBenchmark = false;
    bool requestCancelBenchmark = false;
    bool configChanged = false;
    bool alwaysOnTopChanged = false;
    HWND selectedTargetHwnd = nullptr;
};

class ControlPanel {
public:
    void ApplyDarkTheme();
    void Render(
        AsyncWarpConfig& cfg,
        const TelemetrySnapshot& telemetry,
        const std::vector<WindowInfo>& windows,
        const std::vector<GpuAdapterInfo>& adapters,
        HWND currentTargetHwnd,
        bool isAttached,
        uint64_t rawPacketCount,
        bool isBenchmarkRunning,
        const std::string& benchmarkStatus,
        ControlPanelActions& outActions);

private:
    int m_selectedWindowIdx = 0;
    int m_selectedPresetIdx = 0;
    bool m_showLogs = false;
};

} // namespace asyncwarp
