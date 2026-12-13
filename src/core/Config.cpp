#include "core/Config.h"
#include "core/Logger.h"

#include <Windows.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

namespace asyncwarp {

namespace {

template <typename T>
T ClampVal(T v, T lo, T hi) {
    return (v < lo) ? lo : (v > hi ? hi : v);
}

bool ExtractRawValue(const std::string& json, const char* key, std::string& outToken) {
    const std::string pattern = std::string("\"") + key + "\"";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) {
        ++pos;
    }
    if (pos >= json.size()) return false;

    size_t end = pos;
    while (end < json.size() && json[end] != ',' && json[end] != '}' &&
           !std::isspace(static_cast<unsigned char>(json[end]))) {
        ++end;
    }
    outToken = json.substr(pos, end - pos);
    return !outToken.empty();
}

void ParseBool(const std::string& json, const char* key, bool& target) {
    std::string tok;
    if (ExtractRawValue(json, key, tok)) {
        if (tok == "true") target = true;
        else if (tok == "false") target = false;
    }
}

void ParseInt(const std::string& json, const char* key, int& target, int lo, int hi) {
    std::string tok;
    if (ExtractRawValue(json, key, tok)) {
        char* endPtr = nullptr;
        long v = std::strtol(tok.c_str(), &endPtr, 10);
        if (endPtr != tok.c_str()) {
            target = ClampVal(static_cast<int>(v), lo, hi);
        }
    }
}

void ParseFloat(const std::string& json, const char* key, float& target, float lo, float hi) {
    std::string tok;
    if (ExtractRawValue(json, key, tok)) {
        char* endPtr = nullptr;
        float v = std::strtof(tok.c_str(), &endPtr);
        if (endPtr != tok.c_str()) {
            target = ClampVal(v, lo, hi);
        }
    }
}

} // namespace

std::string ConfigStore::SerializeJson(const AsyncWarpConfig& cfg) {
    std::ostringstream os;
    os << "{\n";
    os << "  \"motionMode\": " << static_cast<int>(cfg.motionMode) << ",\n";
    os << "  \"warpMode\": " << static_cast<int>(cfg.warpMode) << ",\n";
    os << "  \"horizontalFovDeg\": " << cfg.horizontalFovDeg << ",\n";
    os << "  \"maxWarpDeg\": " << cfg.maxWarpDeg << ",\n";
    os << "  \"samplingMode\": " << static_cast<int>(cfg.samplingMode) << ",\n";
    os << "  \"extrapolationStrength\": " << cfg.extrapolationStrength << ",\n";
    os << "  \"wasdBrakeMs\": " << cfg.wasdBrakeMs << ",\n";
    os << "  \"disocclusionThreshold\": " << cfg.disocclusionThreshold << ",\n";
    os << "  \"autoCalibrateSensitivity\": " << (cfg.autoCalibrateSensitivity ? "true" : "false") << ",\n";
    os << "  \"freezeCalibration\": " << (cfg.freezeCalibration ? "true" : "false") << ",\n";
    os << "  \"degreesPerCount\": " << cfg.degreesPerCount << ",\n";
    os << "  \"invertY\": " << (cfg.invertY ? "true" : "false") << ",\n";
    os << "  \"autoCalibrateLatency\": " << (cfg.autoCalibrateLatency ? "true" : "false") << ",\n";
    os << "  \"freezeLatencyCalibration\": " << (cfg.freezeLatencyCalibration ? "true" : "false") << ",\n";
    os << "  \"latencyCompensationMs\": " << cfg.latencyCompensationMs << ",\n";
    os << "  \"timestampSource\": " << static_cast<int>(cfg.timestampSource) << ",\n";
    os << "  \"lateLatchingEnabled\": " << (cfg.lateLatchingEnabled ? "true" : "false") << ",\n";
    os << "  \"scanoutSafetyMarginMs\": " << cfg.scanoutSafetyMarginMs << ",\n";
    os << "  \"strafeCompEnabled\": " << (cfg.strafeCompEnabled ? "true" : "false") << ",\n";
    os << "  \"strafeCompStrength\": " << cfg.strafeCompStrength << ",\n";
    os << "  \"edgeFillMode\": " << static_cast<int>(cfg.edgeFillMode) << ",\n";
    os << "  \"historyCacheEnabled\": " << (cfg.historyCacheEnabled ? "true" : "false") << ",\n";
    os << "  \"historyCacheHalfRes\": " << (cfg.historyCacheHalfRes ? "true" : "false") << ",\n";
    os << "  \"historyDecay\": " << cfg.historyDecay << ",\n";
    os << "  \"historyTtlMs\": " << cfg.historyTtlMs << ",\n";
    os << "  \"hudMaskEnabled\": " << (cfg.hudMaskEnabled ? "true" : "false") << ",\n";
    os << "  \"hudMaskThreshold\": " << cfg.hudMaskThreshold << ",\n";
    os << "  \"overlayCrosshairEnabled\": " << (cfg.overlayCrosshairEnabled ? "true" : "false") << ",\n";
    os << "  \"overlayCrosshairSize\": " << cfg.overlayCrosshairSize << ",\n";
    os << "  \"menuPauseMode\": " << static_cast<int>(cfg.menuPauseMode) << ",\n";
    os << "  \"keepActiveWhenUnfocused\": " << (cfg.keepActiveWhenUnfocused ? "true" : "false") << ",\n";
    os << "  \"overscanEnabled\": " << (cfg.overscanEnabled ? "true" : "false") << ",\n";
    os << "  \"overscanMarginPct\": " << cfg.overscanMarginPct << ",\n";
    os << "  \"forceFullMonitorOverlay\": " << (cfg.forceFullMonitorOverlay ? "true" : "false") << ",\n";
    os << "  \"debugView\": " << static_cast<int>(cfg.debugView) << ",\n";
    os << "  \"abSplitPosition\": " << cfg.abSplitPosition << ",\n";
    os << "  \"adapterIndex\": " << cfg.adapterIndex << ",\n";
    os << "  \"presentMode\": " << static_cast<int>(cfg.presentMode) << ",\n";
    os << "  \"tearingTargetFps\": " << cfg.tearingTargetFps << ",\n";
    os << "  \"uiAlwaysOnTop\": " << (cfg.uiAlwaysOnTop ? "true" : "false") << "\n";
    os << "}\n";
    return os.str();
}

bool ConfigStore::DeserializeJson(const std::string& json, AsyncWarpConfig& outCfg) {
    if (json.find('{') == std::string::npos || json.find('}') == std::string::npos) {
        return false;
    }
    AsyncWarpConfig c = outCfg;

    int motionModeInt = static_cast<int>(c.motionMode);
    ParseInt(json, "motionMode", motionModeInt, 0, 2);
    c.motionMode = static_cast<MotionReprojectionMode>(motionModeInt);

    int warpModeInt = static_cast<int>(c.warpMode);
    ParseInt(json, "warpMode", warpModeInt, 0, 2);
    c.warpMode = static_cast<WarpMode>(warpModeInt);

    ParseFloat(json, "horizontalFovDeg", c.horizontalFovDeg, 45.0f, 130.0f);
    ParseFloat(json, "maxWarpDeg", c.maxWarpDeg, 1.0f, 45.0f);
    int samplingInt = static_cast<int>(c.samplingMode);
    ParseInt(json, "samplingMode", samplingInt, 0, 1);
    c.samplingMode = static_cast<SamplingMode>(samplingInt);
    ParseFloat(json, "extrapolationStrength", c.extrapolationStrength, 0.0f, 1.25f);
    ParseFloat(json, "wasdBrakeMs", c.wasdBrakeMs, 2.0f, 50.0f);
    ParseFloat(json, "disocclusionThreshold", c.disocclusionThreshold, 0.03f, 0.60f);

    ParseBool(json, "autoCalibrateSensitivity", c.autoCalibrateSensitivity);
    ParseBool(json, "freezeCalibration", c.freezeCalibration);
    ParseFloat(json, "degreesPerCount", c.degreesPerCount, 0.001f, 0.5f);
    ParseBool(json, "invertY", c.invertY);

    ParseBool(json, "autoCalibrateLatency", c.autoCalibrateLatency);
    ParseBool(json, "freezeLatencyCalibration", c.freezeLatencyCalibration);
    ParseFloat(json, "latencyCompensationMs", c.latencyCompensationMs, -20.0f, 120.0f);
    int tsSourceInt = static_cast<int>(c.timestampSource);
    ParseInt(json, "timestampSource", tsSourceInt, 0, 1);
    c.timestampSource = static_cast<TimestampSource>(tsSourceInt);
    ParseBool(json, "lateLatchingEnabled", c.lateLatchingEnabled);
    ParseFloat(json, "scanoutSafetyMarginMs", c.scanoutSafetyMarginMs, 0.10f, 2.00f);
    ParseBool(json, "strafeCompEnabled", c.strafeCompEnabled);
    ParseFloat(json, "strafeCompStrength", c.strafeCompStrength, 0.0f, 1.0f);

    int edgeFillInt = static_cast<int>(c.edgeFillMode);
    ParseInt(json, "edgeFillMode", edgeFillInt, 0, 4);
    c.edgeFillMode = static_cast<EdgeFillMode>(edgeFillInt);

    ParseBool(json, "historyCacheEnabled", c.historyCacheEnabled);
    ParseBool(json, "historyCacheHalfRes", c.historyCacheHalfRes);
    ParseFloat(json, "historyDecay", c.historyDecay, 0.70f, 0.999f);
    ParseFloat(json, "historyTtlMs", c.historyTtlMs, 80.0f, 800.0f);

    ParseBool(json, "hudMaskEnabled", c.hudMaskEnabled);
    ParseFloat(json, "hudMaskThreshold", c.hudMaskThreshold, 0.1f, 0.95f);
    ParseBool(json, "overlayCrosshairEnabled", c.overlayCrosshairEnabled);
    ParseFloat(json, "overlayCrosshairSize", c.overlayCrosshairSize, 2.0f, 24.0f);

    int menuPauseInt = static_cast<int>(c.menuPauseMode);
    ParseInt(json, "menuPauseMode", menuPauseInt, 0, 2);
    c.menuPauseMode = static_cast<MenuPauseMode>(menuPauseInt);
    ParseBool(json, "keepActiveWhenUnfocused", c.keepActiveWhenUnfocused);

    ParseBool(json, "overscanEnabled", c.overscanEnabled);
    ParseFloat(json, "overscanMarginPct", c.overscanMarginPct, 1.0f, 10.0f);
    ParseBool(json, "forceFullMonitorOverlay", c.forceFullMonitorOverlay);

    int debugViewInt = static_cast<int>(c.debugView);
    ParseInt(json, "debugView", debugViewInt, 0, 6);
    c.debugView = static_cast<DebugViewMode>(debugViewInt);
    ParseFloat(json, "abSplitPosition", c.abSplitPosition, 0.05f, 0.95f);

    int adapterInt = static_cast<int>(c.adapterIndex);
    ParseInt(json, "adapterIndex", adapterInt, 0, 16);
    c.adapterIndex = static_cast<uint32_t>(adapterInt);

    int presentInt = static_cast<int>(c.presentMode);
    ParseInt(json, "presentMode", presentInt, 0, 1);
    c.presentMode = static_cast<PresentMode>(presentInt);
    ParseInt(json, "tearingTargetFps", c.tearingTargetFps, 60, 1000);
    ParseBool(json, "uiAlwaysOnTop", c.uiAlwaysOnTop);

    outCfg = c;
    return true;
}

bool ConfigStore::SaveToFile(const AsyncWarpConfig& cfg, const std::wstring& path) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) {
        AW_LOG_WARN("Failed to save config file.");
        return false;
    }
    const std::string data = SerializeJson(cfg);
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
    return f.good();
}

bool ConfigStore::LoadFromFile(const std::wstring& path, AsyncWarpConfig& outCfg) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) {
        return false;
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    return DeserializeJson(ss.str(), outCfg);
}

std::wstring ConfigStore::DefaultConfigPath() {
    wchar_t exePath[MAX_PATH]{};
    DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return L"asyncwarp_config.json";
    }
    std::wstring path(exePath, len);
    size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        path.resize(slash + 1);
    } else {
        path.clear();
    }
    path += L"asyncwarp_config.json";
    return path;
}

} // namespace asyncwarp
