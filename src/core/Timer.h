#pragma once

#include <Windows.h>
#include <array>
#include <cstddef>
#include <cstdint>

namespace asyncwarp {

inline int64_t QpcFrequency() noexcept {
    static const int64_t freq = []() {
        LARGE_INTEGER li{};
        QueryPerformanceFrequency(&li);
        return li.QuadPart > 0 ? li.QuadPart : 10'000'000LL;
    }();
    return freq;
}

inline int64_t QpcNow() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline double QpcToMs(int64_t deltaTicks) noexcept {
    return (static_cast<double>(deltaTicks) * 1000.0) / static_cast<double>(QpcFrequency());
}

inline double QpcToSec(int64_t deltaTicks) noexcept {
    return static_cast<double>(deltaTicks) / static_cast<double>(QpcFrequency());
}

inline int64_t MsToQpc(double ms) noexcept {
    return static_cast<int64_t>((ms / 1000.0) * static_cast<double>(QpcFrequency()));
}

template <size_t N>
class RingHistory {
public:
    void Push(float v) noexcept {
        m_data[m_head] = v;
        m_head = (m_head + 1) % N;
        if (m_count < N) {
            ++m_count;
        }
    }

    void Clear() noexcept {
        m_data.fill(0.0f);
        m_head = 0;
        m_count = 0;
    }

    size_t Size() const noexcept { return m_count; }
    constexpr size_t Capacity() const noexcept { return N; }

    // Index 0 is oldest sample, Size()-1 is newest sample
    float At(size_t logicalIdx) const noexcept {
        if (logicalIdx >= m_count) return 0.0f;
        const size_t start = (m_count < N) ? 0 : m_head;
        return m_data[(start + logicalIdx) % N];
    }

    float Average() const noexcept {
        if (m_count == 0) return 0.0f;
        double sum = 0.0;
        for (size_t i = 0; i < m_count; ++i) {
            sum += m_data[i];
        }
        return static_cast<float>(sum / static_cast<double>(m_count));
    }

    // Copy ordered samples into outBuf (oldest -> newest)
    void CopyOrdered(std::array<float, N>& outBuf) const noexcept {
        for (size_t i = 0; i < N; ++i) {
            outBuf[i] = (i < m_count) ? At(i) : 0.0f;
        }
    }

private:
    std::array<float, N> m_data{};
    size_t m_head = 0;
    size_t m_count = 0;
};

} // namespace asyncwarp
