#pragma once

#include <Windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace asyncwarp {

struct WindowInfo {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    std::string titleUtf8;
    std::string processNameUtf8;
    RECT clientRectScreen{};
    int width = 0;
    int height = 0;
    bool isBorderlessFullscreen = false;
};

class WindowEnumerator {
public:
    static std::vector<WindowInfo> Enumerate(HWND ignoreHwnd1 = nullptr, HWND ignoreHwnd2 = nullptr);
    static HWND FindByTitleSubstring(const std::string& substr, HWND ignoreHwnd1 = nullptr, HWND ignoreHwnd2 = nullptr);

    static bool GetWindowClientRectOnScreen(HWND hwnd, RECT& outRect);
    static bool IsBorderlessFullscreen(HWND hwnd);
    static std::string WideToUtf8(const std::wstring& wide);
    static std::wstring Utf8ToWide(const std::string& utf8);
};

} // namespace asyncwarp
