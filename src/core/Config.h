#pragma once

#include <cstdint>
#include <string>

namespace asyncwarp {

enum class WarpMode : int {
    Perspective3DoF = 0,
    Planar2D = 1,
    Off = 2
};

enum class MotionReprojectionMode : int {
    Pure3DoF = 0,
    DenseResidualFlow = 1,
    Async25DDepth = 2,
    NvidiaLatewarp = 3
};

enum class EdgeFillMode : int {
    Black = 0,
    ClampedEdge = 1,
    SoftBlurStretch = 2,
    DitheredBlend = 3,
    PullPushInpaint = 4
};

enum class DebugViewMode : int {
    FinalOutput = 0,
    ABSplitScreen = 1,
    HudMaskHeatmap = 2,
    OpticalFlowGrid = 3,
    HistoryCache = 4,
    DenseResidualFlow = 5,
    DepthMapHeatmap = 6
};

enum class MenuPauseMode : int {
    Auto = 0,
    ForceActive = 1,
    ForcePaused = 2
};

enum class PresentMode : int {
    VSyncMonitorRefresh = 0,
    AllowTearing = 1
};

enum class SamplingMode : int {
    CatmullRom5Tap = 0,
    Bilinear = 1
};

enum class TimestampSource : int {
    WgcSystemRelativeTime = 0,
    ArrivalQpc = 1
};

struct AsyncWarpConfig {
    // Reprojection & camera
    MotionReprojectionMode motionMode = MotionReprojectionMode::Pure3DoF;
    WarpMode warpMode = WarpMode::Perspective3DoF;
    float horizontalFovDeg = 90.0f;
    float maxWarpDeg = 25.0f;
    SamplingMode samplingMode = SamplingMode::CatmullRom5Tap;
    float extrapolationStrength = 0.85f;
    float wasdBrakeMs = 10.0f;
    float disocclusionThreshold = 0.18f;

    // Sensitivity / calibration
    bool autoCalibrateSensitivity = true;
    bool freezeCalibration = false;
    float degreesPerCount = 0.022f;
    bool invertY = false;

    // Timing, latency calibration & late latching
    bool autoCalibrateLatency = true;
    bool freezeLatencyCalibration = false;
    float latencyCompensationMs = 8.0f;
    TimestampSource timestampSource = TimestampSource::WgcSystemRelativeTime;
    bool lateLatchingEnabled = false;
    float scanoutSafetyMarginMs = 0.45f;

    // Strafe / parallax compensation (experimental)
    bool strafeCompEnabled = false;
    float strafeCompStrength = 0.35f;

    // Edge fill & history ring buffer
    EdgeFillMode edgeFillMode = EdgeFillMode::PullPushInpaint;
    bool historyCacheEnabled = true;
    bool historyCacheHalfRes = false;
    float historyDecay = 0.96f;
    float historyTtlMs = 250.0f;

    // HUD persistence masking & crosshair
    bool hudMaskEnabled = true;
    float hudMaskThreshold = 0.55f;
    bool overlayCrosshairEnabled = false;
    float overlayCrosshairSize = 6.0f;

    // Menu / cursor pause behavior
    MenuPauseMode menuPauseMode = MenuPauseMode::Auto;
    bool keepActiveWhenUnfocused = false;

    // Experimental overscan & overlay sizing
    bool overscanEnabled = false;
    float overscanMarginPct = 6.0f;
    bool forceFullMonitorOverlay = false;

    // Debug visualization
    DebugViewMode debugView = DebugViewMode::FinalOutput;
    float abSplitPosition = 0.5f;

    // Device & presentation
    uint32_t adapterIndex = 0;
    PresentMode presentMode = PresentMode::VSyncMonitorRefresh;
    int tearingTargetFps = 240;

    // UI window
    bool uiAlwaysOnTop = true;

    bool operator==(const AsyncWarpConfig&) const = default;
};

class ConfigStore {
public:
    static std::string SerializeJson(const AsyncWarpConfig& cfg);
    static bool DeserializeJson(const std::string& json, AsyncWarpConfig& outCfg);

    static bool SaveToFile(const AsyncWarpConfig& cfg, const std::wstring& path);
    static bool LoadFromFile(const std::wstring& path, AsyncWarpConfig& outCfg);
    static std::wstring DefaultConfigPath();
};

} // namespace asyncwarp
