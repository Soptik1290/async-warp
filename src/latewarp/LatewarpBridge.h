#pragma once

#include "pipeline/TranslationEstimator.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <string>

struct NVSDK_NGX_Parameter;
struct NVSDK_NGX_Handle;

namespace asyncwarp {

// Optional runtime-loaded NVIDIA Latewarp (Reflex 2 / BYO nvngx_latewarp.dll) bridge.
// Runs a companion D3D12 device on the exact same DXGI adapter LUID as Dx11Device and
// communicates via zero-copy NT-handle shared textures & shared fences.
class LatewarpBridge {
public:
    static constexpr float kNearPlane = 0.1f;

    LatewarpBridge() = default;
    ~LatewarpBridge();

    LatewarpBridge(const LatewarpBridge&) = delete;
    LatewarpBridge& operator=(const LatewarpBridge&) = delete;

    // Lightweight check (zero D3D12 / NGX load) so Modes 1-3 incur zero D3D12/NGX overhead.
    bool ProbeDllAvailability();

    // Dynamically loads system _nvngx.dll + local nvngx_latewarp.dll and initializes NGX D3D12.
    // Returns true if Ready; false cleanly with human-readable StatusText() if DLL/GPU unsupported.
    bool Initialize(ID3D11Device* d3d11Device);
    void Shutdown();

    bool IsDllPresent() const noexcept { return m_dllPresent; }
    bool IsSupported() const noexcept { return m_supported; }
    bool IsReady() const noexcept { return m_initialized && m_supported; }
    const std::string& StatusText() const noexcept { return m_status; }
    const std::string& DllVersion() const noexcept { return m_dllVersion; }
    float LastGpuMs() const noexcept { return m_lastGpuMs; }

    // Ensures shared D3D11/D3D12 textures and NGX Latewarp feature exist for (width, height).
    bool EnsureResources(uint32_t width, uint32_t height);
    void ResetHistory() noexcept { m_needInitialRegister = true; m_lastUploadedDepthSeq = UINT64_MAX; }

    // Executes Latewarp reprojection into OutputShaderResourceView() (usable directly in D3D11 PSCompositeFinal).
    // - isNewRenderedFrame=true: performs initial IsRenderedFrame=1 registration pass before target warp.
    // - predT matches TranslationEstimator's normalized translation convention (same scale/axis as Mode 3).
    bool Evaluate(
        ID3D11DeviceContext* d3d11Ctx,
        ID3D11ComputeShader* prepareCS,
        ID3D11Buffer* prepCB,
        ID3D11SamplerState* linearClampSampler,
        ID3D11ShaderResourceView* frameCurrSRV,
        ID3D11ShaderResourceView* hudMaskSRV,
        ID3D11ShaderResourceView* depthSRV,
        const float uvMin[2],
        const float uvMax[2],
        bool depthValid,
        bool hudMaskEnabled,
        float hudThreshold,
        bool isNewRenderedFrame,
        uint64_t depthSeq,
        float gameYawRad,
        float gamePitchRad,
        const Translation3D& gamePos,
        float deltaYawRad,
        float deltaPitchRad,
        const Translation3D& predT,
        float horizontalFovDeg,
        bool& outRanThisCall);

    ID3D11ShaderResourceView* OutputSRV() const noexcept { return m_d11OutputSRVs[m_activeOutIdx].Get(); }
    ID3D11Texture2D* OutputTexture11() const noexcept { return m_d11OutputTexs[m_activeOutIdx].Get(); }

    // Exposed for Test 14 deterministic verification of matrix & axis math.
    static void BuildCameraMatrices(
        float gameYawRad,
        float gamePitchRad,
        const Translation3D& gamePos,
        float deltaYawRad,
        float deltaPitchRad,
        const Translation3D& predT,
        float horizontalFovDeg,
        uint32_t width,
        uint32_t height,
        std::array<float, 16>& outSourceView,
        std::array<float, 16>& outTargetView,
        std::array<float, 16>& outProj) noexcept;

private:
    bool CreateD3D12DeviceForD3D11Adapter(ID3D11Device* d3d11Device);
    bool CreateSharedTexturePair(
        const char* debugName,
        uint32_t width,
        uint32_t height,
        DXGI_FORMAT format,
        D3D12_RESOURCE_STATES initialState,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outD12,
        Microsoft::WRL::ComPtr<ID3D11Texture2D>& outD11);
    void ReleaseResources();
    void DrainGpu();

    struct NgxApi;
    NgxApi* m_ngx = nullptr;

    Microsoft::WRL::ComPtr<ID3D11Device5> m_d11Device5;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> m_d11Context4;

    Microsoft::WRL::ComPtr<ID3D12Device> m_d12Device;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> m_d12Queue;
    std::array<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>, 4> m_cmdAllocs;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    // Cross-API shared fences
    Microsoft::WRL::ComPtr<ID3D12Fence> m_d11ToD12Fence12;
    Microsoft::WRL::ComPtr<ID3D11Fence> m_d11ToD12Fence11;
    uint64_t m_fenceVal11To12 = 0;

    Microsoft::WRL::ComPtr<ID3D12Fence> m_d12ToD11Fence12;
    Microsoft::WRL::ComPtr<ID3D11Fence> m_d12ToD11Fence11;
    uint64_t m_fenceVal12To11 = 0;

    Microsoft::WRL::ComPtr<ID3D12Fence> m_drainFence;
    HANDLE m_drainEvent = nullptr;
    uint64_t m_drainValue = 0;

    // Timestamp query for D3D12 Latewarp pass timing (2 slots x 4 ring entries)
    static constexpr uint32_t kQueryRingSize = 4;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> m_tsQueryHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_tsReadbackBuf;
    std::array<uint64_t, kQueryRingSize> m_queryFenceVals{};
    uint32_t m_queryCursor = 0;
    double m_timestampFreqHz = 0.0;
    float m_lastGpuMs = 0.0f;

    // Zero-clear helper descriptor heaps for MotionVectors & UIColorAlpha
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_clearCpuHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_clearGpuHeap;

    // Shared resources (D3D12 + D3D11 views)
    uint32_t m_width = 0;
    uint32_t m_height = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_d12Color;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_d11ColorTex;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_d11ColorUAV;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_d12Depth;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_d11DepthTex;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_d11DepthUAV;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_d12NoWarpMask;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_d11NoWarpMaskTex;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_d11NoWarpMaskUAV;

    static constexpr uint32_t kOutputRingSize = 2;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kOutputRingSize> m_d12Outputs;
    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, kOutputRingSize> m_d11OutputTexs;
    std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, kOutputRingSize> m_d11OutputSRVs;
    uint32_t m_activeOutIdx = 0;

    // Pure D3D12 zero-initialized buffers required by Latewarp EvaluateFeature
    Microsoft::WRL::ComPtr<ID3D12Resource> m_d12MotionVectors;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_d12UiColorAlpha;
    bool m_zeroBuffersCleared = false;

    // NGX feature state
    NVSDK_NGX_Parameter* m_ngxParams = nullptr;
    NVSDK_NGX_Handle* m_ngxFeature = nullptr;
    uint32_t m_featureW = 0;
    uint32_t m_featureH = 0;
    uint32_t m_frameId = 0;
    bool m_needInitialRegister = true;
    uint64_t m_lastUploadedDepthSeq = UINT64_MAX;
    bool m_lastHudMaskEnabled = false;
    float m_lastHudThreshold = -1.0f;

    bool m_dllPresent = false;
    bool m_initialized = false;
    bool m_supported = false;
    std::string m_status = "Not initialized";
    std::string m_dllVersion;
};

} // namespace asyncwarp
