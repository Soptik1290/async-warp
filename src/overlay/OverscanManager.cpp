#include "overlay/OverscanManager.h"
#include "core/Logger.h"

#include <algorithm>
#include <cmath>

namespace asyncwarp {

OverscanManager::~OverscanManager() {
    Restore();
}

OverscanUVBounds OverscanManager::Update(HWND targetHwnd, bool enabled, float marginPct) {
    OverscanUVBounds bounds{};

    if (!enabled || !targetHwnd || !IsWindow(targetHwnd)) {
        Restore();
        return bounds;
    }

    marginPct = std::clamp(marginPct, 1.0f, 10.0f);

    if (m_expanded && m_hwnd != targetHwnd) {
        Restore();
    }

    HMONITOR mon = MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        return bounds;
    }

    const int monW = mi.rcMonitor.right - mi.rcMonitor.left;
    const int monH = mi.rcMonitor.bottom - mi.rcMonitor.top;
    if (monW <= 0 || monH <= 0) return bounds;

    if (!m_expanded) {
        if (!GetWindowRect(targetHwnd, &m_originalRect)) {
            return bounds;
        }
        m_hwnd = targetHwnd;
    }

    const float frac = marginPct * 0.01f;
    const int padX = static_cast<int>(std::round(static_cast<float>(monW) * frac));
    const int padY = static_cast<int>(std::round(static_cast<float>(monH) * frac));

    const int newX = mi.rcMonitor.left - padX;
    const int newY = mi.rcMonitor.top - padY;
    const int newW = monW + 2 * padX;
    const int newH = monH + 2 * padY;

    if (!m_expanded || std::abs(m_appliedMarginPct - marginPct) > 0.05f) {
        SetWindowPos(
            targetHwnd,
            nullptr,
            newX, newY, newW, newH,
            SWP_NOZORDER | SWP_NOACTIVATE);
        m_expanded = true;
        m_appliedMarginPct = marginPct;
        AW_LOG_INFO("Overscan applied: +%.1f%% (%dx%d)", marginPct, newW, newH);
    }

    // Compute normalized crop rectangle corresponding to the monitor center inside the expanded window
    bounds.uMin = static_cast<float>(padX) / static_cast<float>(newW);
    bounds.vMin = static_cast<float>(padY) / static_cast<float>(newH);
    bounds.uMax = static_cast<float>(padX + monW) / static_cast<float>(newW);
    bounds.vMax = static_cast<float>(padY + monH) / static_cast<float>(newH);
    return bounds;
}

void OverscanManager::Restore() {
    if (!m_expanded) return;

    if (m_hwnd && IsWindow(m_hwnd)) {
        const int w = m_originalRect.right - m_originalRect.left;
        const int h = m_originalRect.bottom - m_originalRect.top;
        SetWindowPos(
            m_hwnd,
            nullptr,
            m_originalRect.left,
            m_originalRect.top,
            w,
            h,
            SWP_NOZORDER | SWP_NOACTIVATE);
        AW_LOG_INFO("Overscan restored original target window rect");
    }

    m_hwnd = nullptr;
    m_expanded = false;
    m_appliedMarginPct = 0.0f;
}

} // namespace asyncwarp
