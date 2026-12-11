#include "core/Hotkeys.h"
#include "core/Logger.h"

namespace asyncwarp {

bool Hotkeys::Register(HWND hwnd) {
    Unregister();
    m_hwnd = hwnd;
    if (!m_hwnd) return false;

    const bool okR = RegisterHotKey(
        m_hwnd,
        static_cast<int>(HotkeyId::ToggleOverlay),
        MOD_ALT | MOD_SHIFT | MOD_NOREPEAT,
        'R') != FALSE;

    const bool okB = RegisterHotKey(
        m_hwnd,
        static_cast<int>(HotkeyId::ToggleABSplit),
        MOD_ALT | MOD_SHIFT | MOD_NOREPEAT,
        'B') != FALSE;

    const bool okU = RegisterHotKey(
        m_hwnd,
        static_cast<int>(HotkeyId::TogglePanel),
        MOD_ALT | MOD_SHIFT | MOD_NOREPEAT,
        'U') != FALSE;

    if (!okR) {
        AW_LOG_WARN("Failed to register hotkey Alt+Shift+R (err=%lu)", GetLastError());
    }
    if (!okB) {
        AW_LOG_WARN("Failed to register hotkey Alt+Shift+B (err=%lu)", GetLastError());
    }
    if (!okU) {
        AW_LOG_WARN("Failed to register hotkey Alt+Shift+U (err=%lu)", GetLastError());
    }

    m_registered = okR || okB || okU;
    return m_registered;
}

void Hotkeys::Unregister() {
    if (m_registered && m_hwnd) {
        UnregisterHotKey(m_hwnd, static_cast<int>(HotkeyId::ToggleOverlay));
        UnregisterHotKey(m_hwnd, static_cast<int>(HotkeyId::ToggleABSplit));
        UnregisterHotKey(m_hwnd, static_cast<int>(HotkeyId::TogglePanel));
    }
    m_registered = false;
    m_hwnd = nullptr;
}

} // namespace asyncwarp
