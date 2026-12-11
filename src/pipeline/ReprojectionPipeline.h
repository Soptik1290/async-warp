#pragma once

#include "core/Config.h"
#include "overlay/OverscanManager.h"
#include "pipeline/GpuProfiler.h"
#include "pipeline/SensitivityCalibrator.h"
#include "pipeline/ShaderManager.h"

#include <d3d11.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>

namespace asyncwarp {

class ReprojectionPipeline {
public:
    static constexpr uint32_t kFlowW = 160;
    static constexpr uint32_t kFlowH = 90;
    static constexpr uint32_t kGridCols = 12;
    static constexpr uint32_t kGridRows = 6;
    static constexpr uint32_t kFlowBlockCount = kGridCols * kGridRows; // 72
    static constexpr float kHistoryFovScale = 1.35f;

    bool Initialize(ID3D11Device* device);
    void Shutdown();

    bool CheckHotReload() { return m_shaderMgr.CheckHotReload(); }
    bool ForceReloadShaders() { return m_shaderMgr.ForceReloadAll(); }
    uint32_t ShaderReloadCount() const noexcept { return m_shaderMgr.ReloadCount(); }
    const std::string& LastShaderError() const noexcept { return m_shaderMgr.LastError(); }

    // Ensures FrameCurr/Prev and HudMask textures match incoming frame dimensions
    bool EnsureFrameResources(uint32_t frameW, uint32_t frameH);
    bool EnsureHistoryResources(ID3D11DeviceContext* ctx, bool historyHalfRes);

    void ClearHudMask(ID3D11DeviceContext* ctx);
    void ClearHistoryCache(ID3D11DeviceContext* ctx);

    // Call whenever a new captured game texture arrives (copied into FrameCurr).
    // Runs OpticalFlow (Pass B), HudMask (Pass C), and HistoryCache (Pass D).
    void ProcessNewGameFrame(
        ID3D11DeviceContext* ctx,
        ID3D11Texture2D* newlyAcquiredTex,
        int32_t frameMouseDx,
        int32_t frameMouseDy,
        const AsyncWarpConfig& cfg,
        const OverscanUVBounds& uvBounds,
        float degPerCount,
        GpuProfiler* profiler);

    // Collects async optical flow readback from previous dispatch if ready, updating calibrator.
    void PollOpticalFlowCalibration(
        ID3D11DeviceContext* ctx,
        SensitivityCalibrator& calibrator,
        const AsyncWarpConfig& cfg);

    // Synchronous optical flow readback (used in --self-test)
    bool ReadbackFlowBlocksSync(
        ID3D11DeviceContext* ctx,
        std::array<FlowBlockResult, kFlowBlockCount>& outBlocks);

    // Pass A: Renders reprojected output to target RTV
    void RenderReprojected(
        ID3D11DeviceContext* ctx,
        ID3D11RenderTargetView* targetRtv,
        uint32_t outW,
        uint32_t outH,
        float deltaYawRad,
        float deltaPitchRad,
        const AsyncWarpConfig& cfg,
        const OverscanUVBounds& uvBounds,
        GpuProfiler* profiler);

    // Accessors for --self-test verification
    ID3D11Texture2D* FrameCurrTexture() const noexcept { return m_frameCurr.Get(); }
    ID3D11Texture2D* HudMaskTexture() const noexcept { return m_hudMaskFinal.Get(); }
    ID3D11Texture2D* HistoryTexture() const noexcept { return m_historyCurr.Get(); }
    bool HasValidFrame() const noexcept { return m_hasCurrFrame; }

private:
    bool CreateStaticResources();
    void ClearAllState();

    ID3D11Device* m_device = nullptr;
    ShaderManager m_shaderMgr;

    // Frame pair
    uint32_t m_frameW = 0;
    uint32_t m_frameH = 0;
    bool m_historyHalfRes = false;
    bool m_hasCurrFrame = false;
    bool m_hasPrevFrame = false;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_frameCurr;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_frameCurrSRV;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_framePrev;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_framePrevSRV;

    // Optical flow (160x90 R32_FLOAT + 72-block StructuredBuffer)
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_lumaCurr;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_lumaCurrSRV;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_lumaCurrUAV;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_lumaPrev;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_lumaPrevSRV;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_lumaPrevUAV;

    Microsoft::WRL::ComPtr<ID3D11Buffer> m_flowBuffer;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_flowSRV;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_flowUAV;

    std::array<Microsoft::WRL::ComPtr<ID3D11Buffer>, 2> m_flowStaging;
    int32_t m_pendingStagingIdx = -1;
    int32_t m_pendingMouseDx = 0;
    int32_t m_pendingMouseDy = 0;
    int m_writeStagingIdx = 0;

    // HUD persistence mask (1/2 res R16_FLOAT)
    uint32_t m_maskW = 0;
    uint32_t m_maskH = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_hudMaskCurr;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_hudMaskCurrSRV;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_hudMaskCurrUAV;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_hudMaskPrev;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_hudMaskPrevSRV;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_hudMaskPrevUAV;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_hudMaskFinal;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_hudMaskFinalSRV;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_hudMaskFinalUAV;

    // Extended-FOV Background History Cache (RGBA8_UNORM)
    uint32_t m_histW = 0;
    uint32_t m_histH = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_historyCurr;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_historyCurrSRV;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_historyCurrUAV;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_historyPrev;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_historyPrevSRV;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_historyPrevUAV;

    // Constant buffers & pipeline states
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_cbOpticalFlow;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_cbHudMask;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_cbHistory;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_cbReproject;

    Microsoft::WRL::ComPtr<ID3D11SamplerState> m_linearClampSampler;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> m_rasterNoCull;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> m_depthDisabled;
};

} // namespace asyncwarp
