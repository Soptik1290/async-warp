#pragma once

#include <Windows.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <thread>

namespace asyncwarp {

struct MouseDelta {
    int32_t dx = 0;
    int32_t dy = 0;
};

struct MoveInputState {
    bool wasdActive = false;
    int8_t moveAxisX = 0; // -1 (A/Left) .. +1 (D/Right)
    int8_t moveAxisZ = 0; // -1 (S/Down) .. +1 (W/Up)
    bool jumpHeld = false;
    bool crouchHeld = false;
    float msSinceMoveKeyPressed = 9999.0f;
    float msSinceMoveKeyReleased = 9999.0f;
};

struct MousePacket {
    int64_t qpc = 0;
    int32_t dx = 0;
    int32_t dy = 0;
};

class RawInputManager {
public:
    RawInputManager() = default;
    ~RawInputManager();

    RawInputManager(const RawInputManager&) = delete;
    RawInputManager& operator=(const RawInputManager&) = delete;

    bool Start();
    void Stop();

    // Sum of all relative mouse packets strictly after effectiveQpc up to now
    MouseDelta QueryDeltaSince(int64_t effectiveQpc) const noexcept;

    // Sum of all relative mouse packets in (startQpc, endQpc]
    MouseDelta QueryDeltaBetween(int64_t startQpc, int64_t endQpc) const noexcept;

    // Sum of packets in the last windowMs milliseconds (for HUD telemetry)
    MouseDelta GetRecentDeltaMs(double windowMs) const noexcept;

    // Inject synthetic packet (used in --self-test or automated diagnostics)
    void InjectSyntheticPacket(int64_t qpc, int32_t dx, int32_t dy) noexcept;

    // Lock-free WASD / movement keyboard state snapshot
    static constexpr uint32_t kMoveKeyW      = 1u << 0;
    static constexpr uint32_t kMoveKeyS      = 1u << 1;
    static constexpr uint32_t kMoveKeyA      = 1u << 2;
    static constexpr uint32_t kMoveKeyD      = 1u << 3;
    static constexpr uint32_t kMoveKeyJump   = 1u << 4;
    static constexpr uint32_t kMoveKeyCrouch = 1u << 5;

    MoveInputState QueryMoveState(int64_t nowQpc = 0) const noexcept;
    void InjectSyntheticMoveKeys(uint32_t keyMask, int64_t qpc) noexcept;

    uint64_t PacketCount() const noexcept { return m_packetCount.load(std::memory_order_relaxed); }

private:
    void ThreadMain();
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    void HandleRawInput(HRAWINPUT hRawInput) noexcept;
    void PushPacket(int64_t qpc, int32_t dx, int32_t dy) noexcept;
    void ApplyMoveKeyMask(uint32_t newMask, int64_t qpc) noexcept;

    static constexpr size_t kCapacity = 4096;

    mutable std::atomic_flag m_lock = ATOMIC_FLAG_INIT;
    std::array<MousePacket, kCapacity> m_ring{};
    size_t m_writeIdx = 0;
    size_t m_count = 0;

    std::atomic<uint64_t> m_packetCount{ 0 };
    std::atomic<uint32_t> m_keyMask{ 0 };
    std::atomic<int64_t> m_lastMovePressQpc{ 0 };
    std::atomic<int64_t> m_lastMoveReleaseQpc{ 0 };
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_startedOk{ false };
    HANDLE m_readyEvent = nullptr;
    HWND m_hwnd = nullptr;
    DWORD m_threadId = 0;
    std::thread m_thread;
};

} // namespace asyncwarp
