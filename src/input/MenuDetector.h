#pragma once

#include "core/Config.h"
#include <Windows.h>

namespace asyncwarp {

struct MenuState {
    bool targetIsForeground = false;
    bool cursorVisible = false;
    bool cursorClipped = false;
    bool pausedForMenu = false;
    float warpBlend = 1.0f; // Smoothly ramps 0..1 on resume/pause
};

class MenuDetector {
public:
    void Reset() noexcept;
    MenuState Update(HWND targetHwnd, MenuPauseMode mode, bool keepActiveUnfocused, float dtSec) noexcept;

private:
    float m_blend = 1.0f;
};

} // namespace asyncwarp
