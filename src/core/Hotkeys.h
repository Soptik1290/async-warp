#pragma once

#include <Windows.h>

namespace asyncwarp {

enum class HotkeyId : int {
    ToggleOverlay = 1, // Alt + Shift + R
    ToggleABSplit = 2  // Alt + Shift + B
};

class Hotkeys {
public:
    bool Register(HWND hwnd);
    void Unregister();

private:
    HWND m_hwnd = nullptr;
    bool m_registered = false;
};

} // namespace asyncwarp
