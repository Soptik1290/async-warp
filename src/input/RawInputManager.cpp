#include "input/RawInputManager.h"
#include "core/Logger.h"
#include "core/Timer.h"

namespace asyncwarp {

namespace {
constexpr wchar_t kRawInputClassName[] = L"AsyncWarp_RawInputSink";

class SpinLockGuard {
public:
    explicit SpinLockGuard(std::atomic_flag& flag) noexcept : m_flag(flag) {
        while (m_flag.test_and_set(std::memory_order_acquire)) {
#if defined(_MSC_VER)
            _mm_pause();
#endif
        }
    }
    ~SpinLockGuard() noexcept {
        m_flag.clear(std::memory_order_release);
    }
private:
    std::atomic_flag& m_flag;
};
} // namespace

RawInputManager::~RawInputManager() {
    Stop();
}

bool RawInputManager::Start() {
    if (m_running.load()) return true;

    m_readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_readyEvent) {
        AW_LOG_ERROR("RawInputManager: CreateEventW failed");
        return false;
    }

    m_startedOk.store(false);
    m_running.store(true);
    m_thread = std::thread(&RawInputManager::ThreadMain, this);

    WaitForSingleObject(m_readyEvent, 3000);
    CloseHandle(m_readyEvent);
    m_readyEvent = nullptr;

    if (!m_startedOk.load()) {
        Stop();
        return false;
    }

    AW_LOG_INFO("RawInput thread started (TIME_CRITICAL)");
    return true;
}

void RawInputManager::Stop() {
    if (!m_running.exchange(false)) {
        if (m_thread.joinable()) m_thread.join();
        return;
    }

    if (m_hwnd) {
        PostMessageW(m_hwnd, WM_CLOSE, 0, 0);
    } else if (m_threadId != 0) {
        PostThreadMessageW(m_threadId, WM_QUIT, 0, 0);
    }

    if (m_thread.joinable()) {
        m_thread.join();
    }
    m_hwnd = nullptr;
    m_threadId = 0;
}

void RawInputManager::ThreadMain() {
    m_threadId = GetCurrentThreadId();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &RawInputManager::WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kRawInputClassName;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(
        0,
        kRawInputClassName,
        L"AsyncWarpRawInput",
        0,
        0, 0, 0, 0,
        HWND_MESSAGE,
        nullptr,
        hInst,
        this
    );

    if (!m_hwnd) {
        AW_LOG_ERROR("RawInputManager: CreateWindowExW(HWND_MESSAGE) failed (%lu)", GetLastError());
        if (m_readyEvent) SetEvent(m_readyEvent);
        return;
    }

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01; // Generic Desktop Controls
    rid.usUsage = 0x02;     // Mouse
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = m_hwnd;

    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        AW_LOG_ERROR("RawInputManager: RegisterRawInputDevices failed (%lu)", GetLastError());
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
        if (m_readyEvent) SetEvent(m_readyEvent);
        return;
    }

    m_startedOk.store(true);
    if (m_readyEvent) SetEvent(m_readyEvent);

    MSG msg{};
    while (m_running.load(std::memory_order_relaxed) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // Unregister raw input
    rid.dwFlags = RIDEV_REMOVE;
    rid.hwndTarget = nullptr;
    RegisterRawInputDevices(&rid, 1, sizeof(rid));

    if (m_hwnd && IsWindow(m_hwnd)) {
        DestroyWindow(m_hwnd);
    }
    m_hwnd = nullptr;
}

LRESULT CALLBACK RawInputManager::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }

    auto* self = reinterpret_cast<RawInputManager*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_INPUT:
        if (self) {
            self->HandleRawInput(reinterpret_cast<HRAWINPUT>(lParam));
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

void RawInputManager::HandleRawInput(HRAWINPUT hRawInput) noexcept {
    // Stack buffer sized for RAWINPUT + HID overhead; zero heap allocation
    alignas(8) uint8_t buffer[128];
    UINT size = sizeof(buffer);
    if (GetRawInputData(hRawInput, RID_INPUT, buffer, &size, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1)) {
        return;
    }

    const auto* raw = reinterpret_cast<const RAWINPUT*>(buffer);
    if (raw->header.dwType != RIM_TYPEMOUSE) {
        return;
    }

    const RAWMOUSE& m = raw->data.mouse;
    // Only accumulate relative mouse motion (ignore absolute touch/tablet coordinates)
    if ((m.usFlags & MOUSE_MOVE_ABSOLUTE) != 0) {
        return;
    }

    if (m.lLastX != 0 || m.lLastY != 0) {
        PushPacket(QpcNow(), static_cast<int32_t>(m.lLastX), static_cast<int32_t>(m.lLastY));
    }
}

void RawInputManager::PushPacket(int64_t qpc, int32_t dx, int32_t dy) noexcept {
    SpinLockGuard guard(m_lock);
    m_ring[m_writeIdx] = MousePacket{ qpc, dx, dy };
    m_writeIdx = (m_writeIdx + 1) % kCapacity;
    if (m_count < kCapacity) {
        ++m_count;
    }
    m_packetCount.fetch_add(1, std::memory_order_relaxed);
}

void RawInputManager::InjectSyntheticPacket(int64_t qpc, int32_t dx, int32_t dy) noexcept {
    PushPacket(qpc, dx, dy);
}

MouseDelta RawInputManager::QueryDeltaSince(int64_t effectiveQpc) const noexcept {
    SpinLockGuard guard(m_lock);
    MouseDelta sum{};
    if (m_count == 0) return sum;

    // Walk backwards from most recent packet so we exit early
    for (size_t i = 0; i < m_count; ++i) {
        const size_t idx = (m_writeIdx + kCapacity - 1 - i) % kCapacity;
        const MousePacket& p = m_ring[idx];
        if (p.qpc <= effectiveQpc) {
            break;
        }
        sum.dx += p.dx;
        sum.dy += p.dy;
    }
    return sum;
}

MouseDelta RawInputManager::QueryDeltaBetween(int64_t startQpc, int64_t endQpc) const noexcept {
    SpinLockGuard guard(m_lock);
    MouseDelta sum{};
    if (m_count == 0 || endQpc <= startQpc) return sum;

    for (size_t i = 0; i < m_count; ++i) {
        const size_t idx = (m_writeIdx + kCapacity - 1 - i) % kCapacity;
        const MousePacket& p = m_ring[idx];
        if (p.qpc <= startQpc) {
            break;
        }
        if (p.qpc <= endQpc) {
            sum.dx += p.dx;
            sum.dy += p.dy;
        }
    }
    return sum;
}

MouseDelta RawInputManager::GetRecentDeltaMs(double windowMs) const noexcept {
    const int64_t cutoff = QpcNow() - MsToQpc(windowMs);
    return QueryDeltaSince(cutoff);
}

} // namespace asyncwarp
