#include "core/WindowEnumerator.h"

#include <dwmapi.h>
#include <Psapi.h>
#include <algorithm>
#include <cctype>

namespace asyncwarp {

namespace {

std::string QueryProcessNameUtf8(DWORD pid) {
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return "";
    wchar_t pathBuf[MAX_PATH]{};
    DWORD size = MAX_PATH;
    std::string result;
    if (QueryFullProcessImageNameW(hProc, 0, pathBuf, &size)) {
        std::wstring full(pathBuf, size);
        size_t pos = full.find_last_of(L"\\/");
        std::wstring base = (pos != std::wstring::npos) ? full.substr(pos + 1) : full;
        result = WindowEnumerator::WideToUtf8(base);
    }
    CloseHandle(hProc);
    return result;
}

struct EnumContext {
    HWND ignore1 = nullptr;
    HWND ignore2 = nullptr;
    std::vector<WindowInfo> list;
};

BOOL CALLBACK EnumWindowsProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumContext*>(lParam);
    if (!hwnd || hwnd == ctx->ignore1 || hwnd == ctx->ignore2) {
        return TRUE;
    }
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
        return TRUE;
    }

    // Skip tool windows unless they have standard app styles
    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW) {
        return TRUE;
    }

    // Skip cloaked UWP/shell windows
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
        return TRUE;
    }

    int titleLen = GetWindowTextLengthW(hwnd);
    if (titleLen <= 0) {
        return TRUE;
    }

    std::wstring titleW(static_cast<size_t>(titleLen) + 1, L'\0');
    int copied = GetWindowTextW(hwnd, titleW.data(), titleLen + 1);
    if (copied <= 0) {
        return TRUE;
    }
    titleW.resize(static_cast<size_t>(copied));

    RECT clientScreen{};
    if (!WindowEnumerator::GetWindowClientRectOnScreen(hwnd, clientScreen)) {
        return TRUE;
    }
    int w = clientScreen.right - clientScreen.left;
    int h = clientScreen.bottom - clientScreen.top;
    if (w < 64 || h < 64) {
        return TRUE;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);

    WindowInfo info;
    info.hwnd = hwnd;
    info.pid = pid;
    info.titleUtf8 = WindowEnumerator::WideToUtf8(titleW);
    info.processNameUtf8 = QueryProcessNameUtf8(pid);
    info.clientRectScreen = clientScreen;
    info.width = w;
    info.height = h;
    info.isBorderlessFullscreen = WindowEnumerator::IsBorderlessFullscreen(hwnd);

    ctx->list.push_back(std::move(info));
    return TRUE;
}

} // namespace

std::vector<WindowInfo> WindowEnumerator::Enumerate(HWND ignoreHwnd1, HWND ignoreHwnd2) {
    EnumContext ctx;
    ctx.ignore1 = ignoreHwnd1;
    ctx.ignore2 = ignoreHwnd2;
    EnumWindows(EnumWindowsProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.list;
}

HWND WindowEnumerator::FindByTitleSubstring(const std::string& substr, HWND ignoreHwnd1, HWND ignoreHwnd2) {
    std::string needle = substr;
    std::transform(needle.begin(), needle.end(), needle.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });

    auto list = Enumerate(ignoreHwnd1, ignoreHwnd2);
    for (const auto& w : list) {
        std::string hay = w.titleUtf8;
        std::transform(hay.begin(), hay.end(), hay.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (hay.find(needle) != std::string::npos) {
            return w.hwnd;
        }
    }
    return nullptr;
}

bool WindowEnumerator::GetWindowClientRectOnScreen(HWND hwnd, RECT& outRect) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return false;
    POINT tl{ rc.left, rc.top };
    POINT br{ rc.right, rc.bottom };
    if (!ClientToScreen(hwnd, &tl)) return false;
    if (!ClientToScreen(hwnd, &br)) return false;
    outRect = RECT{ tl.x, tl.y, br.x, br.y };
    return (outRect.right > outRect.left) && (outRect.bottom > outRect.top);
}

bool WindowEnumerator::IsBorderlessFullscreen(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;

    RECT wr{};
    if (!GetWindowRect(hwnd, &wr)) return false;

    return wr.left <= mi.rcMonitor.left &&
           wr.top <= mi.rcMonitor.top &&
           wr.right >= mi.rcMonitor.right &&
           wr.bottom >= mi.rcMonitor.bottom;
}

std::string WindowEnumerator::WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    int bytes = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                    nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return {};
    std::string out(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                        out.data(), bytes, nullptr, nullptr);
    return out;
}

std::wstring WindowEnumerator::Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    int chars = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                    nullptr, 0);
    if (chars <= 0) return {};
    std::wstring out(static_cast<size_t>(chars), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                        out.data(), chars);
    return out;
}

} // namespace asyncwarp
