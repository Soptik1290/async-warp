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

    uint64_t PacketCount() const noexcept { return m_packetCount.load(std::memory_order_relaxed); }

private:
    void ThreadMain();
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    void HandleRawInput(HRAWINPUT hRawInput) noexcept;
    void PushPacket(int64_t qpc, int32_t dx, int32_t dy) noexcept;

    static constexpr size_t kCapacity = 2048;

    mutable std::atomic_flag m_lock = ATOMIC_FLAG_INIT;
    std::array<MousePacket, kCapacity> m_ring{};
    size_t m_writeIdx = 0;
    size_t m_count = 0;

    std::atomic<uint64_t> m_packetCount{ 0 };
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_startedOk{ false };
    HANDLE m_readyEvent = nullptr;
    HWND m_hwnd = nullptr;
    DWORD m_threadId = 0;
    std::thread m_thread;
};

} // namespace asyncwarp
