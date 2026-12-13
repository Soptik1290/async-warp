#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>

namespace asyncwarp {

struct GpuPassTimings {
    float opticalFlowMs = 0.0f;
    float denseFlowMs = 0.0f;
    float hudMaskMs = 0.0f;
    float historyCacheMs = 0.0f;
    float inpaintPullPushMs = 0.0f;
    float reprojectMs = 0.0f;
    float latewarpMs = 0.0f;
    float totalWarpPassMs = 0.0f;
};

class GpuProfiler {
public:
    enum class Pass : uint32_t {
        OpticalFlow = 0,
        DenseResidualFlow = 1,
        HudMask = 2,
        HistoryCache = 3,
        InpaintPullPush = 4,
        Reproject = 5,
        Count = 6
    };

    bool Initialize(ID3D11Device* device);
    void Shutdown();

    void BeginFrame(ID3D11DeviceContext* ctx);
    void BeginPass(ID3D11DeviceContext* ctx, Pass pass);
    void EndPass(ID3D11DeviceContext* ctx, Pass pass);
    void EndFrame(ID3D11DeviceContext* ctx);

    // Non-blocking readback (D3D11_ASYNC_GETDATA_DONOTFLUSH)
    void CollectAvailableResults(ID3D11DeviceContext* ctx);
    void SetLatewarpMs(float ms) noexcept { m_latest.latewarpMs = ms; }

    const GpuPassTimings& LatestTimings() const noexcept { return m_latest; }

private:
    static constexpr uint32_t kRingSize = 8;
    static constexpr uint32_t kPassCount = static_cast<uint32_t>(Pass::Count);

    struct FrameQueries {
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint;
        std::array<Microsoft::WRL::ComPtr<ID3D11Query>, kPassCount> start;
        std::array<Microsoft::WRL::ComPtr<ID3D11Query>, kPassCount> end;
        std::array<bool, kPassCount> used{};
        bool active = false;
    };

    std::array<FrameQueries, kRingSize> m_ring;
    uint32_t m_writeIdx = 0;
    GpuPassTimings m_latest{};
};

} // namespace asyncwarp
