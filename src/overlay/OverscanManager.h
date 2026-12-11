#pragma once

#include <Windows.h>

namespace asyncwarp {

struct OverscanUVBounds {
    float uMin = 0.0f;
    float vMin = 0.0f;
    float uMax = 1.0f;
    float vMax = 1.0f;
};

class OverscanManager {
public:
    OverscanManager() = default;
    ~OverscanManager();

    OverscanManager(const OverscanManager&) = delete;
    OverscanManager& operator=(const OverscanManager&) = delete;

    // Applies or updates overscan expansion on targetHwnd. Restores original rect when disabled.
    OverscanUVBounds Update(HWND targetHwnd, bool enabled, float marginPct);

    // Always restores original window rect if currently expanded
    void Restore();

    bool IsExpanded() const noexcept { return m_expanded; }

private:
    HWND m_hwnd = nullptr;
    RECT m_originalRect{};
    float m_appliedMarginPct = 0.0f;
    bool m_expanded = false;
};

} // namespace asyncwarp
