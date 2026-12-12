#pragma once

#include "core/Config.h"
#include "input/RawInputManager.h"
#include "overlay/OverscanManager.h"
#include "pipeline/GpuProfiler.h"
#include "pipeline/SensitivityCalibrator.h"
#include "pipeline/ShaderManager.h"

#include <d3d11.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>

namespace asyncwarp {

struct CompletedFlowSample {
    int64_t prevBaseQpc = 0;
    int64_t currBaseQpc = 0;
    int32_t mouseDx = 0;
    int32_t mouseDy = 0;
    float frameDtSec = 0.033f;
    bool wasMenuPaused = false;
    CalibrationReport calibration{};
};

class ReprojectionPipeline {
public:
    static constexpr uint32_t kFlowW = 160;
    static constexpr uint32_t kFlowH = 90;
    static constexpr uint32_t kGridCols = 12;
    static constexpr uint32_t kGridRows = 6;
    static constexpr uint32_t kFlowBlockCount = kGridCols * kGridRows; // 72
    static constexpr uint32_t kHistoryRingSize = 6;
    static constexpr uint32_t kInpaintLevels = 5;
    static constexpr float kHistoryFovScale = 1.35f;

    bool Initialize(ID3D11Device* device);
    void Shutdown();

    bool CheckHotReload() { return m_shaderMgr.CheckHotReload(); }
    bool ForceReloadShaders() { return m_shaderMgr.ForceReloadAll(); }
    uint32_t ShaderReloadCount() const noexcept { return m_shaderMgr.ReloadCount(); }
    const std::string& LastShaderError() const noexcept { return m_shaderMgr.LastError(); }

    bool EnsureFrameResources(uint32_t frameW, uint32_t frameH);
    bool EnsureHistoryResources(ID3D11DeviceContext* ctx, bool historyHalfRes);
    bool EnsureOutputResources(uint32_t outW, uint32_t outH);

    void ClearHudMask(ID3D11DeviceContext* ctx);
    void ClearHistoryCache(ID3D11DeviceContext* ctx);

    // Call whenever a new captured game texture arrives.
    // Runs OpticalFlow (Pass B), HudMask (Pass C), and HistoryRing (Pass D).
    void ProcessNewGameFrame(
        ID3D11DeviceContext* ctx,
        ID3D11Texture2D* newlyAcquiredTex,
        int32_t frameMouseDx,
        int32_t frameMouseDy,
        int64_t prevBaseQpc,
        int64_t currBaseQpc,
        float frameDtSec,
        const AsyncWarpConfig& cfg,
        const OverscanUVBounds& uvBounds,
        float degPerCount,
        GpuProfiler* profiler,
        bool wasMenuPaused = false,
        bool freezeHudLearning = false);

    // Non-blocking readback; returns true when a previously dispatched flow pass finishes.
    bool PollOpticalFlowCalibration(
        ID3D11DeviceContext* ctx,
        SensitivityCalibrator& calibrator,
        const AsyncWarpConfig& cfg,
        CompletedFlowSample* outCompleted = nullptr,
        const RawInputManager* rawInput = nullptr,
        float activeLatencyMs = 8.0f);

    // Synchronous optical flow readback (used in --self-test)
    bool ReadbackFlowBlocksSync(
        ID3D11DeviceContext* ctx,
        std::array<FlowBlockResult, kFlowBlockCount>& outBlocks);

    // Pass A: Renders reprojected output (with optional Pull-Push Inpainting) to target RTV
    void RenderReprojected(
        ID3D11DeviceContext* ctx,
        ID3D11RenderTargetView* targetRtv,
        uint32_t outW,
        uint32_t outH,
        float deltaYawRad,
        float deltaPitchRad,
        float residualStrafeUvX,
        float residualStrafeUvY,
        int64_t nowQpc,
        const AsyncWarpConfig& cfg,
        const OverscanUVBounds& uvBounds,
        GpuProfiler* profiler);

    // Accessors for --self-test verification
    ID3D11Texture2D* FrameCurrTexture() const noexcept { return m_frameCurr.Get(); }
    ID3D11Texture2D* HudMaskTexture() const noexcept { return m_hudMaskFinal.Get(); }
    ID3D11Texture2D* HistoryRingTexture() const noexcept { return m_historyRing.Get(); }
    bool HasValidFrame() const noexcept { return m_hasCurrFrame; }

private:
    bool CreateStaticResources();
    void ClearAllState();
    void ClearOutputState();

    struct HistorySlotMeta {
        float cumYawFromCurr = 0.0f;
        float cumPitchFromCurr = 0.0f;
        int64_t captureQpc = 0;
        bool valid = false;
    };

    struct PendingFlowMeta {
        int64_t prevBaseQpc = 0;
        int64_t currBaseQpc = 0;
        int32_t mouseDx = 0;
        int32_t mouseDy = 0;
        float frameDtSec = 0.033f;
        bool wasMenuPaused = false;
        bool active = false;
    };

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
    std::array<PendingFlowMeta, 2> m_pendingFlowMeta{};
    int m_writeStagingIdx = 0;
    int m_readStagingIdx = 0;

    // HUD persistence mask (1/2 res R16_FLOAT + R16G16_FLOAT temp)
    uint32_t m_maskW = 0;
    uint32_t m_maskH = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_hudMaskCurr;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_hudMaskCurrSRV;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_hudMaskCurrUAV;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_hudMaskPrev;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_hudMaskPrevSRV;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_hudMaskPrevUAV;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_hudTemp;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_hudTempSRV;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_hudTempUAV;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_hudMaskFilled;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_hudMaskFilledSRV;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_hudMaskFilledUAV;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_hudMaskFinal;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_hudMaskFinalSRV;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_hudMaskFinalUAV;

    // 6-Frame History Ring Buffer (Texture2DArray RGBA8_UNORM)
    uint32_t m_histW = 0;
    uint32_t m_histH = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_historyRing;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_historyRingSRV;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_historyRingUAV;
    std::array<HistorySlotMeta, kHistoryRingSize> m_ringSlots{};
    uint32_t m_ringWriteIdx = 0;

    // Pull-Push Inpainting & Stage-1 Warped Scene Buffer
    uint32_t m_outW = 0;
    uint32_t m_outH = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_warpedScene;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_warpedSceneRTV;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_warpedSceneSRV;

    std::array<uint32_t, kInpaintLevels> m_mipW{};
    std::array<uint32_t, kInpaintLevels> m_mipH{};
    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, kInpaintLevels> m_inpaintPull;
    std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, kInpaintLevels> m_inpaintPullSRV;
    std::array<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>, kInpaintLevels> m_inpaintPullUAV;

    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, kInpaintLevels - 1> m_inpaintPush;
    std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, kInpaintLevels - 1> m_inpaintPushSRV;
    std::array<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>, kInpaintLevels - 1> m_inpaintPushUAV;

    // Constant buffers & pipeline states
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_cbOpticalFlow;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_cbHudMask;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_cbHistoryRing;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_cbInpaint;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_cbReproject;

    Microsoft::WRL::ComPtr<ID3D11SamplerState> m_linearClampSampler;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> m_rasterNoCull;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> m_depthDisabled;
};

} // namespace asyncwarp
