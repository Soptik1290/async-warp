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

    RAWINPUTDEVICE rids[2]{};
    rids[0].usUsagePage = 0x01; // Generic Desktop Controls
    rids[0].usUsage = 0x02;     // Mouse
    rids[0].dwFlags = RIDEV_INPUTSINK;
    rids[0].hwndTarget = m_hwnd;

    rids[1].usUsagePage = 0x01; // Generic Desktop Controls
    rids[1].usUsage = 0x06;     // Keyboard
    rids[1].dwFlags = RIDEV_INPUTSINK;
    rids[1].hwndTarget = m_hwnd;

    if (!RegisterRawInputDevices(rids, 2, sizeof(RAWINPUTDEVICE))) {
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
    rids[0].dwFlags = RIDEV_REMOVE;
    rids[0].hwndTarget = nullptr;
    rids[1].dwFlags = RIDEV_REMOVE;
    rids[1].hwndTarget = nullptr;
    RegisterRawInputDevices(rids, 2, sizeof(RAWINPUTDEVICE));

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
    if (raw->header.dwType == RIM_TYPEMOUSE) {
        const RAWMOUSE& m = raw->data.mouse;
        // Only accumulate relative mouse motion (ignore absolute touch/tablet coordinates)
        if ((m.usFlags & MOUSE_MOVE_ABSOLUTE) == 0 && (m.lLastX != 0 || m.lLastY != 0)) {
            PushPacket(QpcNow(), static_cast<int32_t>(m.lLastX), static_cast<int32_t>(m.lLastY));
        }
        return;
    }

    if (raw->header.dwType == RIM_TYPEKEYBOARD) {
        const RAWKEYBOARD& kb = raw->data.keyboard;
        uint32_t bit = 0;
        switch (kb.VKey) {
        case 'W': case VK_UP:    bit = kMoveKeyW; break;
        case 'S': case VK_DOWN:  bit = kMoveKeyS; break;
        case 'A': case VK_LEFT:  bit = kMoveKeyA; break;
        case 'D': case VK_RIGHT: bit = kMoveKeyD; break;
        case VK_SPACE:           bit = kMoveKeyJump; break;
        case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
                                 bit = kMoveKeyCrouch; break;
        default: break;
        }
        if (bit != 0) {
            const bool isBreak = (kb.Flags & RI_KEY_BREAK) != 0;
            const uint32_t cur = m_keyMask.load(std::memory_order_relaxed);
            const uint32_t next = isBreak ? (cur & ~bit) : (cur | bit);
            if (next != cur) {
                ApplyMoveKeyMask(next, QpcNow());
            }
        }
    }
}

void RawInputManager::ApplyMoveKeyMask(uint32_t newMask, int64_t qpc) noexcept {
    constexpr uint32_t kWasdBits = kMoveKeyW | kMoveKeyS | kMoveKeyA | kMoveKeyD;
    const uint32_t prevMask = m_keyMask.exchange(newMask, std::memory_order_acq_rel);
    const bool wasWasd = (prevMask & kWasdBits) != 0;
    const bool nowWasd = (newMask & kWasdBits) != 0;
    if (!wasWasd && nowWasd) {
        m_lastMovePressQpc.store(qpc, std::memory_order_release);
    } else if (wasWasd && !nowWasd) {
        m_lastMoveReleaseQpc.store(qpc, std::memory_order_release);
    }
}

void RawInputManager::InjectSyntheticMoveKeys(uint32_t keyMask, int64_t qpc) noexcept {
    ApplyMoveKeyMask(keyMask, qpc);
}

MoveInputState RawInputManager::QueryMoveState(int64_t nowQpc) const noexcept {
    if (nowQpc <= 0) nowQpc = QpcNow();
    const uint32_t mask = m_keyMask.load(std::memory_order_acquire);
    const int64_t pressQpc = m_lastMovePressQpc.load(std::memory_order_acquire);
    const int64_t releaseQpc = m_lastMoveReleaseQpc.load(std::memory_order_acquire);

    MoveInputState s{};
    s.moveAxisX = static_cast<int8_t>(((mask & kMoveKeyD) ? 1 : 0) - ((mask & kMoveKeyA) ? 1 : 0));
    s.moveAxisZ = static_cast<int8_t>(((mask & kMoveKeyW) ? 1 : 0) - ((mask & kMoveKeyS) ? 1 : 0));
    s.jumpHeld = (mask & kMoveKeyJump) != 0;
    s.crouchHeld = (mask & kMoveKeyCrouch) != 0;
    s.wasdActive = (mask & (kMoveKeyW | kMoveKeyS | kMoveKeyA | kMoveKeyD)) != 0;
    if (pressQpc > 0 && nowQpc >= pressQpc) {
        s.msSinceMoveKeyPressed = static_cast<float>(QpcToMs(nowQpc - pressQpc));
    }
    if (releaseQpc > 0 && nowQpc >= releaseQpc) {
        s.msSinceMoveKeyReleased = static_cast<float>(QpcToMs(nowQpc - releaseQpc));
    }
    return s;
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
