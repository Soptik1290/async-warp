#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace asyncwarp {

struct DepthInitOptions {
    bool enableOrtProfiling = false;
    bool lockFreeDims = true;
    bool enableGraphCapture = false;
    uint32_t targetW = 336;
    uint32_t targetH = 196;
    std::wstring profilePrefix = L"ort_depth_profile";
};

struct DepthPhaseTimings {
    float preprocessMs = 0.0f;
    float ortRunMs = 0.0f;
    float postprocessMs = 0.0f;
    float totalMs = 0.0f;
};

class DepthEstimator {
public:
    DepthEstimator();
    ~DepthEstimator();

    DepthEstimator(const DepthEstimator&) = delete;
    DepthEstimator& operator=(const DepthEstimator&) = delete;

    bool Initialize(uint32_t adapterIndex, const std::wstring& modelPathOverride = L"");
    bool InitializeWithOptions(
        uint32_t adapterIndex,
        const std::wstring& modelPathOverride,
        const DepthInitOptions& initOpts);
    void Shutdown();
    std::string EndProfiling();
    DepthPhaseTimings LastPhaseTimings() const noexcept { return m_lastPhases; }

    bool IsReady() const noexcept { return m_ready.load(std::memory_order_acquire); }
    const std::string& StatusString() const noexcept { return m_status; }
    float LatestInferenceMs() const noexcept { return m_latestInferMs.load(std::memory_order_relaxed); }
    uint32_t DepthWidth() const noexcept { return m_outW.load(std::memory_order_relaxed); }
    uint32_t DepthHeight() const noexcept { return m_outH.load(std::memory_order_relaxed); }

    // Non-blocking submit from CPU staging/copy buffer (drops safely if worker is busy)
    bool SubmitFrameNonBlocking(const uint8_t* bgraData, uint32_t width, uint32_t height, uint32_t rowPitch);

    // Lock-free / fast try-consume of latest smoothed inverse depth map (R16_FLOAT + float copy)
    bool TryConsumeLatestDepth(
        std::vector<uint16_t>& outR16F,
        std::vector<float>& outFloat,
        uint32_t& outW,
        uint32_t& outH,
        float& outInferMs);

    // Synchronous inference helper for --self-test verification
    bool InferSyncForTest(
        const uint8_t* bgraData,
        uint32_t width,
        uint32_t height,
        uint32_t rowPitch,
        std::vector<float>& outFloat,
        uint32_t& outW,
        uint32_t& outH,
        float& outInferMs);

    static uint16_t FloatToHalf(float value) noexcept;

private:
    struct Impl;
    void WorkerMain();
    bool RunInferenceOnPending(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h);
    static std::wstring ResolveModelPath(const std::wstring& overridePath);

    std::unique_ptr<Impl> m_impl;
    std::string m_status = "Not initialized";
    std::atomic<bool> m_ready{ false };
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_workerBusy{ false };
    std::atomic<float> m_latestInferMs{ 0.0f };
    std::atomic<uint32_t> m_outW{ 0 };
    std::atomic<uint32_t> m_outH{ 0 };

    std::mutex m_submitMutex;
    std::condition_variable m_submitCv;
    bool m_hasPendingInput = false;
    std::vector<uint8_t> m_pendingBgra;
    uint32_t m_pendingW = 0;
    uint32_t m_pendingH = 0;

    std::mutex m_outputMutex;
    bool m_hasNewOutput = false;
    std::vector<uint16_t> m_outR16F;
    std::vector<float> m_outFloat;
    uint32_t m_latestOutW = 0;
    uint32_t m_latestOutH = 0;

    std::vector<float> m_emaDepth;
    DepthPhaseTimings m_lastPhases{};
    std::thread m_worker;
};

} // namespace asyncwarp
