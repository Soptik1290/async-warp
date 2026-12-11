#include "input/MenuDetector.h"
#include <algorithm>
#include <cmath>

namespace asyncwarp {

void MenuDetector::Reset() noexcept {
    m_blend = 1.0f;
}

MenuState MenuDetector::Update(HWND targetHwnd, MenuPauseMode mode, bool keepActiveUnfocused, float dtSec) noexcept {
    MenuState state{};

    HWND fg = GetForegroundWindow();
    state.targetIsForeground = (targetHwnd != nullptr && fg == targetHwnd);

    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    bool cursorShowing = false;
    if (GetCursorInfo(&ci)) {
        cursorShowing = (ci.flags & CURSOR_SHOWING) != 0;
    }
    state.cursorVisible = cursorShowing;

    RECT clip{};
    bool hasTightClip = false;
    if (GetClipCursor(&clip)) {
        const int clipW = clip.right - clip.left;
        const int clipH = clip.bottom - clip.top;

        HMONITOR mon = targetHwnd
            ? MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTONEAREST)
            : MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            const int monW = mi.rcMonitor.right - mi.rcMonitor.left;
            const int monH = mi.rcMonitor.bottom - mi.rcMonitor.top;
            // Tight center lock (e.g. 1x1..32x32) or smaller-than-monitor confinement indicates gameplay capture
            if (clipW > 0 && clipH > 0 && (clipW < monW - 4 || clipH < monH - 4)) {
                hasTightClip = true;
            }
        } else if (clipW > 0 && clipH > 0 && clipW <= 64 && clipH <= 64) {
            hasTightClip = true;
        }
    }
    state.cursorClipped = hasTightClip;

    bool shouldPause = false;
    if (mode == MenuPauseMode::ForcePaused) {
        shouldPause = true;
    } else if (mode == MenuPauseMode::ForceActive) {
        shouldPause = !keepActiveUnfocused && !state.targetIsForeground;
    } else {
        // Auto mode:
        // 1. If target is not foreground (and keepActiveUnfocused is false), pause.
        // 2. If cursor is visible AND not tightly clipped to a center lockbox, user is in menu/inventory.
        if (!keepActiveUnfocused && !state.targetIsForeground) {
            shouldPause = true;
        } else if (cursorShowing && !hasTightClip) {
            shouldPause = true;
        }
    }

    state.pausedForMenu = shouldPause;

    // Smoothly ramp warpBlend so resuming or pausing never causes a violent jump
    const float targetBlend = shouldPause ? 0.0f : 1.0f;
    const float clampedDt = std::clamp(dtSec, 0.0005f, 0.05f);
    const float rate = shouldPause ? 18.0f : 12.0f; // ~55-80ms smooth transition
    const float alpha = 1.0f - std::exp(-rate * clampedDt);
    m_blend = m_blend + (targetBlend - m_blend) * alpha;
    if (std::abs(m_blend - targetBlend) < 0.002f) {
        m_blend = targetBlend;
    }
    state.warpBlend = m_blend;
    return state;
}

} // namespace asyncwarp
