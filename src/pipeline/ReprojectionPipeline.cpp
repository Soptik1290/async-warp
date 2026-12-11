#include "pipeline/ReprojectionPipeline.h"
#include "core/Logger.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace asyncwarp {

namespace {

constexpr float kDegToRad = 0.017453292519943295f;

struct alignas(16) CBOpticalFlow {
    float uvMin[2];
    float uvMax[2];
    uint32_t flowW;
    uint32_t flowH;
    uint32_t gridCols;
    uint32_t gridRows;
};
static_assert(sizeof(CBOpticalFlow) == 32);

struct alignas(16) CBHudMask {
    float uvMin[2];
    float uvMax[2];
    float frameDeltaYaw;
    float frameDeltaPitch;
    float tanHalfFovX;
    float tanHalfFovY;
    uint32_t maskW;
    uint32_t maskH;
    float motionActive;
    float pad0;
};
static_assert(sizeof(CBHudMask) == 48);

struct alignas(16) CBHistory {
    float uvMin[2];
    float uvMax[2];
    float frameDeltaYaw;
    float frameDeltaPitch;
    float tanHalfFovX;
    float tanHalfFovY;
    uint32_t histW;
    uint32_t histH;
    float historyFovScale;
    float historyDecay;
    float hudThreshold;
    float hudMaskEnabled;
};
static_assert(sizeof(CBHistory) == 64);

struct alignas(16) CBReproject {
    float uvMin[2];
    float uvMax[2];
    float screenSize[2];
    float deltaYaw;
    float deltaPitch;

    float tanHalfFovX;
    float tanHalfFovY;
    float historyFovScale;
    float abSplitPosition;

    int32_t warpMode;
    int32_t edgeFillMode;
    int32_t debugView;
    int32_t historyEnabled;

    int32_t hudMaskEnabled;
    float hudThreshold;
    int32_t crosshairEnabled;
    float crosshairSize;

    uint32_t gridCols;
    uint32_t gridRows;
    uint32_t flowW;
    uint32_t flowH;
};
static_assert(sizeof(CBReproject) == 96);

bool CreateTex2DSrvUav(
    ID3D11Device* dev,
    uint32_t w,
    uint32_t h,
    DXGI_FORMAT fmt,
    bool withUav,
    Microsoft::WRL::ComPtr<ID3D11Texture2D>& outTex,
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& outSrv,
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>* outUav = nullptr) {

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = fmt;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (withUav ? D3D11_BIND_UNORDERED_ACCESS : 0);

    if (FAILED(dev->CreateTexture2D(&desc, nullptr, &outTex))) return false;
    if (FAILED(dev->CreateShaderResourceView(outTex.Get(), nullptr, &outSrv))) return false;
    if (withUav && outUav) {
        if (FAILED(dev->CreateUnorderedAccessView(outTex.Get(), nullptr, outUav->GetAddressOf()))) return false;
    }
    return true;
}

bool CreateConstBuffer(ID3D11Device* dev, UINT byteWidth, Microsoft::WRL::ComPtr<ID3D11Buffer>& outBuf) {
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = byteWidth;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return SUCCEEDED(dev->CreateBuffer(&desc, nullptr, &outBuf));
}

template <typename T>
void UploadCB(ID3D11DeviceContext* ctx, ID3D11Buffer* buf, const T& data) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(ctx->Map(buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        std::memcpy(mapped.pData, &data, sizeof(T));
        ctx->Unmap(buf, 0);
    }
}

void UnbindComputeSlots(ID3D11DeviceContext* ctx) {
    ID3D11ShaderResourceView* nullSrvs[4] = {};
    ID3D11UnorderedAccessView* nullUavs[2] = {};
    ctx->CSSetShaderResources(0, 4, nullSrvs);
    ctx->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
}

void UnbindPixelSrvs(ID3D11DeviceContext* ctx) {
    ID3D11ShaderResourceView* nullSrvs[4] = {};
    ctx->PSSetShaderResources(0, 4, nullSrvs);
}

} // namespace

bool ReprojectionPipeline::Initialize(ID3D11Device* device) {
    Shutdown();
    m_device = device;
    if (!m_device) return false;

    if (!m_shaderMgr.Initialize(m_device)) {
        AW_LOG_ERROR("ReprojectionPipeline: ShaderManager initialization failed");
        Shutdown();
        return false;
    }

    if (!CreateStaticResources()) {
        AW_LOG_ERROR("ReprojectionPipeline: CreateStaticResources failed");
        Shutdown();
        return false;
    }

    return true;
}

void ReprojectionPipeline::Shutdown() {
    ClearAllState();
    m_cbOpticalFlow.Reset();
    m_cbHudMask.Reset();
    m_cbHistory.Reset();
    m_cbReproject.Reset();
    m_linearClampSampler.Reset();
    m_rasterNoCull.Reset();
    m_depthDisabled.Reset();

    m_lumaCurr.Reset();
    m_lumaCurrSRV.Reset();
    m_lumaCurrUAV.Reset();
    m_lumaPrev.Reset();
    m_lumaPrevSRV.Reset();
    m_lumaPrevUAV.Reset();

    m_flowBuffer.Reset();
    m_flowSRV.Reset();
    m_flowUAV.Reset();
    for (auto& s : m_flowStaging) s.Reset();

    m_shaderMgr.Shutdown();
    m_device = nullptr;
}

void ReprojectionPipeline::ClearAllState() {
    m_frameCurr.Reset();
    m_frameCurrSRV.Reset();
    m_framePrev.Reset();
    m_framePrevSRV.Reset();
    m_hudMaskCurr.Reset();
    m_hudMaskCurrSRV.Reset();
    m_hudMaskCurrUAV.Reset();
    m_hudMaskPrev.Reset();
    m_hudMaskPrevSRV.Reset();
    m_hudMaskPrevUAV.Reset();
    m_hudMaskFinal.Reset();
    m_hudMaskFinalSRV.Reset();
    m_hudMaskFinalUAV.Reset();
    m_historyCurr.Reset();
    m_historyCurrSRV.Reset();
    m_historyCurrUAV.Reset();
    m_historyPrev.Reset();
    m_historyPrevSRV.Reset();
    m_historyPrevUAV.Reset();

    m_frameW = 0;
    m_frameH = 0;
    m_maskW = 0;
    m_maskH = 0;
    m_histW = 0;
    m_histH = 0;
    m_hasCurrFrame = false;
    m_hasPrevFrame = false;
    m_pendingStagingIdx = -1;
}

bool ReprojectionPipeline::CreateStaticResources() {
    if (!CreateConstBuffer(m_device, sizeof(CBOpticalFlow), m_cbOpticalFlow)) return false;
    if (!CreateConstBuffer(m_device, sizeof(CBHudMask), m_cbHudMask)) return false;
    if (!CreateConstBuffer(m_device, sizeof(CBHistory), m_cbHistory)) return false;
    if (!CreateConstBuffer(m_device, sizeof(CBReproject), m_cbReproject)) return false;

    // Luma 160x90 buffers
    if (!CreateTex2DSrvUav(m_device, kFlowW, kFlowH, DXGI_FORMAT_R32_FLOAT, true,
                           m_lumaCurr, m_lumaCurrSRV, &m_lumaCurrUAV)) return false;
    if (!CreateTex2DSrvUav(m_device, kFlowW, kFlowH, DXGI_FORMAT_R32_FLOAT, true,
                           m_lumaPrev, m_lumaPrevSRV, &m_lumaPrevUAV)) return false;

    // Flow StructuredBuffer (72 x FlowBlockResult = 16 bytes each)
    D3D11_BUFFER_DESC sbDesc{};
    sbDesc.ByteWidth = kFlowBlockCount * sizeof(FlowBlockResult);
    sbDesc.Usage = D3D11_USAGE_DEFAULT;
    sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    sbDesc.StructureByteStride = sizeof(FlowBlockResult);
    if (FAILED(m_device->CreateBuffer(&sbDesc, nullptr, &m_flowBuffer))) return false;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_UNKNOWN;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    srvDesc.Buffer.NumElements = kFlowBlockCount;
    if (FAILED(m_device->CreateShaderResourceView(m_flowBuffer.Get(), &srvDesc, &m_flowSRV))) return false;

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = DXGI_FORMAT_UNKNOWN;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavDesc.Buffer.NumElements = kFlowBlockCount;
    if (FAILED(m_device->CreateUnorderedAccessView(m_flowBuffer.Get(), &uavDesc, &m_flowUAV))) return false;

    D3D11_BUFFER_DESC stgDesc{};
    stgDesc.ByteWidth = kFlowBlockCount * sizeof(FlowBlockResult);
    stgDesc.Usage = D3D11_USAGE_STAGING;
    stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (auto& s : m_flowStaging) {
        if (FAILED(m_device->CreateBuffer(&stgDesc, nullptr, &s))) return false;
    }

    D3D11_SAMPLER_DESC samp{};
    samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(m_device->CreateSamplerState(&samp, &m_linearClampSampler))) return false;

    D3D11_RASTERIZER_DESC rs{};
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    rs.DepthClipEnable = FALSE;
    if (FAILED(m_device->CreateRasterizerState(&rs, &m_rasterNoCull))) return false;

    D3D11_DEPTH_STENCIL_DESC ds{};
    ds.DepthEnable = FALSE;
    ds.StencilEnable = FALSE;
    if (FAILED(m_device->CreateDepthStencilState(&ds, &m_depthDisabled))) return false;

    return true;
}

bool ReprojectionPipeline::EnsureFrameResources(uint32_t frameW, uint32_t frameH) {
    if (!m_device || frameW == 0 || frameH == 0) return false;
    if (m_frameW == frameW && m_frameH == frameH) {
        return true;
    }

    ClearAllState();
    m_frameW = frameW;
    m_frameH = frameH;

    // FrameCurr / FramePrev (BGRA8_UNORM matching WGC)
    if (!CreateTex2DSrvUav(m_device, m_frameW, m_frameH, DXGI_FORMAT_B8G8R8A8_UNORM, false,
                           m_frameCurr, m_frameCurrSRV)) return false;
    if (!CreateTex2DSrvUav(m_device, m_frameW, m_frameH, DXGI_FORMAT_B8G8R8A8_UNORM, false,
                           m_framePrev, m_framePrevSRV)) return false;

    // HUD Persistence Masks (1/2 res R16_FLOAT)
    m_maskW = (std::max)(16u, m_frameW / 2);
    m_maskH = (std::max)(16u, m_frameH / 2);
    if (!CreateTex2DSrvUav(m_device, m_maskW, m_maskH, DXGI_FORMAT_R16_FLOAT, true,
                           m_hudMaskCurr, m_hudMaskCurrSRV, &m_hudMaskCurrUAV)) return false;
    if (!CreateTex2DSrvUav(m_device, m_maskW, m_maskH, DXGI_FORMAT_R16_FLOAT, true,
                           m_hudMaskPrev, m_hudMaskPrevSRV, &m_hudMaskPrevUAV)) return false;
    if (!CreateTex2DSrvUav(m_device, m_maskW, m_maskH, DXGI_FORMAT_R16_FLOAT, true,
                           m_hudMaskFinal, m_hudMaskFinalSRV, &m_hudMaskFinalUAV)) return false;

    return true;
}

bool ReprojectionPipeline::EnsureHistoryResources(ID3D11DeviceContext* ctx, bool historyHalfRes) {
    if (!m_device || m_frameW == 0 || m_frameH == 0) return false;
    const uint32_t wantW = historyHalfRes ? (std::max)(64u, m_frameW / 2) : m_frameW;
    const uint32_t wantH = historyHalfRes ? (std::max)(64u, m_frameH / 2) : m_frameH;
    if (m_historyCurr && m_histW == wantW && m_histH == wantH) {
        return true;
    }

    m_historyCurr.Reset();
    m_historyCurrSRV.Reset();
    m_historyCurrUAV.Reset();
    m_historyPrev.Reset();
    m_historyPrevSRV.Reset();
    m_historyPrevUAV.Reset();

    m_historyHalfRes = historyHalfRes;
    m_histW = wantW;
    m_histH = wantH;

    if (!CreateTex2DSrvUav(m_device, m_histW, m_histH, DXGI_FORMAT_R8G8B8A8_UNORM, true,
                           m_historyCurr, m_historyCurrSRV, &m_historyCurrUAV)) return false;
    if (!CreateTex2DSrvUav(m_device, m_histW, m_histH, DXGI_FORMAT_R8G8B8A8_UNORM, true,
                           m_historyPrev, m_historyPrevSRV, &m_historyPrevUAV)) return false;

    ClearHistoryCache(ctx);
    return true;
}

void ReprojectionPipeline::ClearHudMask(ID3D11DeviceContext* ctx) {
    if (!ctx) return;
    const float zeros[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (m_hudMaskCurrUAV) ctx->ClearUnorderedAccessViewFloat(m_hudMaskCurrUAV.Get(), zeros);
    if (m_hudMaskPrevUAV) ctx->ClearUnorderedAccessViewFloat(m_hudMaskPrevUAV.Get(), zeros);
    if (m_hudMaskFinalUAV) ctx->ClearUnorderedAccessViewFloat(m_hudMaskFinalUAV.Get(), zeros);
}

void ReprojectionPipeline::ClearHistoryCache(ID3D11DeviceContext* ctx) {
    if (!ctx) return;
    const float zeros[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (m_historyCurrUAV) ctx->ClearUnorderedAccessViewFloat(m_historyCurrUAV.Get(), zeros);
    if (m_historyPrevUAV) ctx->ClearUnorderedAccessViewFloat(m_historyPrevUAV.Get(), zeros);
}

void ReprojectionPipeline::ProcessNewGameFrame(
    ID3D11DeviceContext* ctx,
    ID3D11Texture2D* newlyAcquiredTex,
    int32_t frameMouseDx,
    int32_t frameMouseDy,
    const AsyncWarpConfig& cfg,
    const OverscanUVBounds& uvBounds,
    float degPerCount,
    GpuProfiler* profiler) {

    if (!ctx || !newlyAcquiredTex) return;

    D3D11_TEXTURE2D_DESC texDesc{};
    newlyAcquiredTex->GetDesc(&texDesc);
    if (!EnsureFrameResources(texDesc.Width, texDesc.Height)) {
        return;
    }
    if (!EnsureHistoryResources(ctx, cfg.historyCacheHalfRes)) {
        return;
    }

    // Rotate Curr -> Prev before copying new frame into Curr
    if (m_hasCurrFrame) {
        std::swap(m_frameCurr, m_framePrev);
        std::swap(m_frameCurrSRV, m_framePrevSRV);
        std::swap(m_lumaCurr, m_lumaPrev);
        std::swap(m_lumaCurrSRV, m_lumaPrevSRV);
        std::swap(m_lumaCurrUAV, m_lumaPrevUAV);
        if (cfg.hudMaskEnabled) {
            std::swap(m_hudMaskCurr, m_hudMaskPrev);
            std::swap(m_hudMaskCurrSRV, m_hudMaskPrevSRV);
            std::swap(m_hudMaskCurrUAV, m_hudMaskPrevUAV);
        }
        if (cfg.historyCacheEnabled) {
            std::swap(m_historyCurr, m_historyPrev);
            std::swap(m_historyCurrSRV, m_historyPrevSRV);
            std::swap(m_historyCurrUAV, m_historyPrevUAV);
        }
        m_hasPrevFrame = true;
    }

    ctx->CopyResource(m_frameCurr.Get(), newlyAcquiredTex);
    m_hasCurrFrame = true;

    const auto& sh = m_shaderMgr.Shaders();
    if (!sh.csDownscaleLuma || !sh.csSparseBlockMatch ||
        !sh.csUpdateHudMask || !sh.csDilateFeatherHudMask || !sh.csUpdateHistoryCache) {
        return;
    }

    const float aspect = static_cast<float>(m_frameW) / static_cast<float>((std::max)(1u, m_frameH));
    const float tanHalfFovX = std::tan(0.5f * cfg.horizontalFovDeg * kDegToRad);
    const float tanHalfFovY = tanHalfFovX / (std::max)(aspect, 0.25f);

    const float radPerCount = degPerCount * kDegToRad;
    const float frameDeltaYaw = static_cast<float>(frameMouseDx) * radPerCount;
    const float frameDeltaPitch = (cfg.invertY ? static_cast<float>(frameMouseDy) : static_cast<float>(-frameMouseDy)) * radPerCount;

    UnbindPixelSrvs(ctx);

    // --- Pass B: Optical Flow (160x90 Downscale + 12x6 Block Match) ---
    if (profiler) profiler->BeginPass(ctx, GpuProfiler::Pass::OpticalFlow);
    {
        CBOpticalFlow cbFlow{};
        cbFlow.uvMin[0] = uvBounds.uMin;
        cbFlow.uvMin[1] = uvBounds.vMin;
        cbFlow.uvMax[0] = uvBounds.uMax;
        cbFlow.uvMax[1] = uvBounds.vMax;
        cbFlow.flowW = kFlowW;
        cbFlow.flowH = kFlowH;
        cbFlow.gridCols = kGridCols;
        cbFlow.gridRows = kGridRows;
        UploadCB(ctx, m_cbOpticalFlow.Get(), cbFlow);

        ID3D11Buffer* cbs[] = { m_cbOpticalFlow.Get() };
        ID3D11SamplerState* samps[] = { m_linearClampSampler.Get() };
        ctx->CSSetConstantBuffers(0, 1, cbs);
        ctx->CSSetSamplers(0, 1, samps);

        // B1: Downscale FrameCurr -> LumaCurr
        ID3D11ShaderResourceView* srvsDown[] = { m_frameCurrSRV.Get() };
        ID3D11UnorderedAccessView* uavsDown[] = { m_lumaCurrUAV.Get() };
        ctx->CSSetShader(sh.csDownscaleLuma.Get(), nullptr, 0);
        ctx->CSSetShaderResources(0, 1, srvsDown);
        ctx->CSSetUnorderedAccessViews(0, 1, uavsDown, nullptr);
        ctx->Dispatch((kFlowW + 7) / 8, (kFlowH + 7) / 8, 1);
        UnbindComputeSlots(ctx);

        // B2: Sparse Block Match (when LumaPrev is populated)
        if (m_hasPrevFrame) {
            ID3D11ShaderResourceView* srvsMatch[] = {
                m_frameCurrSRV.Get(),
                m_lumaPrevSRV.Get(),
                m_lumaCurrSRV.Get()
            };
            ID3D11UnorderedAccessView* uavsMatch[] = {
                nullptr,
                m_flowUAV.Get()
            };
            ctx->CSSetShader(sh.csSparseBlockMatch.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 3, srvsMatch);
            ctx->CSSetUnorderedAccessViews(0, 2, uavsMatch, nullptr);
            ctx->Dispatch(kGridCols, kGridRows, 1);
            UnbindComputeSlots(ctx);

            // Copy to double-buffered staging buffer for non-blocking CPU calibration
            ctx->CopyResource(m_flowStaging[m_writeStagingIdx].Get(), m_flowBuffer.Get());
            m_pendingStagingIdx = m_writeStagingIdx;
            m_pendingMouseDx = frameMouseDx;
            m_pendingMouseDy = frameMouseDy;
            m_writeStagingIdx = (m_writeStagingIdx + 1) % 2;
        }
    }
    if (profiler) profiler->EndPass(ctx, GpuProfiler::Pass::OpticalFlow);

    // --- Pass C: Temporal Persistence HUD Mask ---
    if (profiler) profiler->BeginPass(ctx, GpuProfiler::Pass::HudMask);
    if (m_hasPrevFrame && cfg.hudMaskEnabled) {
        const bool movedEnough = (std::abs(frameDeltaYaw) > 0.002f || std::abs(frameDeltaPitch) > 0.002f);
        CBHudMask cbHud{};
        cbHud.uvMin[0] = uvBounds.uMin;
        cbHud.uvMin[1] = uvBounds.vMin;
        cbHud.uvMax[0] = uvBounds.uMax;
        cbHud.uvMax[1] = uvBounds.vMax;
        cbHud.frameDeltaYaw = frameDeltaYaw;
        cbHud.frameDeltaPitch = frameDeltaPitch;
        cbHud.tanHalfFovX = tanHalfFovX;
        cbHud.tanHalfFovY = tanHalfFovY;
        cbHud.maskW = m_maskW;
        cbHud.maskH = m_maskH;
        cbHud.motionActive = movedEnough ? 1.0f : 0.0f;
        UploadCB(ctx, m_cbHudMask.Get(), cbHud);

        ID3D11Buffer* cbs[] = { m_cbHudMask.Get() };
        ID3D11SamplerState* samps[] = { m_linearClampSampler.Get() };
        ctx->CSSetConstantBuffers(0, 1, cbs);
        ctx->CSSetSamplers(0, 1, samps);

        // C1: Update temporal persistence
        ID3D11ShaderResourceView* srvsUpd[] = {
            m_frameCurrSRV.Get(),
            m_framePrevSRV.Get(),
            m_hudMaskPrevSRV.Get()
        };
        ID3D11UnorderedAccessView* uavsUpd[] = { m_hudMaskCurrUAV.Get() };
        ctx->CSSetShader(sh.csUpdateHudMask.Get(), nullptr, 0);
        ctx->CSSetShaderResources(0, 3, srvsUpd);
        ctx->CSSetUnorderedAccessViews(0, 1, uavsUpd, nullptr);
        ctx->Dispatch((m_maskW + 7) / 8, (m_maskH + 7) / 8, 1);
        UnbindComputeSlots(ctx);

        // C2: 5x5 dilation + feathering into HudMaskFinal
        ID3D11ShaderResourceView* srvsDil[] = {
            nullptr,
            nullptr,
            m_hudMaskCurrSRV.Get()
        };
        ID3D11UnorderedAccessView* uavsDil[] = { m_hudMaskFinalUAV.Get() };
        ctx->CSSetShader(sh.csDilateFeatherHudMask.Get(), nullptr, 0);
        ctx->CSSetShaderResources(0, 3, srvsDil);
        ctx->CSSetUnorderedAccessViews(0, 1, uavsDil, nullptr);
        ctx->Dispatch((m_maskW + 7) / 8, (m_maskH + 7) / 8, 1);
        UnbindComputeSlots(ctx);
    }
    if (profiler) profiler->EndPass(ctx, GpuProfiler::Pass::HudMask);

    // --- Pass D: Extended-FOV Background History Cache ---
    if (profiler) profiler->BeginPass(ctx, GpuProfiler::Pass::HistoryCache);
    if (cfg.historyCacheEnabled) {
        CBHistory cbHist{};
        cbHist.uvMin[0] = uvBounds.uMin;
        cbHist.uvMin[1] = uvBounds.vMin;
        cbHist.uvMax[0] = uvBounds.uMax;
        cbHist.uvMax[1] = uvBounds.vMax;
        cbHist.frameDeltaYaw = frameDeltaYaw;
        cbHist.frameDeltaPitch = frameDeltaPitch;
        cbHist.tanHalfFovX = tanHalfFovX;
        cbHist.tanHalfFovY = tanHalfFovY;
        cbHist.histW = m_histW;
        cbHist.histH = m_histH;
        cbHist.historyFovScale = kHistoryFovScale;
        cbHist.historyDecay = cfg.historyDecay;
        cbHist.hudThreshold = cfg.hudMaskThreshold;
        cbHist.hudMaskEnabled = cfg.hudMaskEnabled ? 1.0f : 0.0f;
        UploadCB(ctx, m_cbHistory.Get(), cbHist);

        ID3D11Buffer* cbs[] = { m_cbHistory.Get() };
        ID3D11SamplerState* samps[] = { m_linearClampSampler.Get() };
        ctx->CSSetConstantBuffers(0, 1, cbs);
        ctx->CSSetSamplers(0, 1, samps);

        ID3D11ShaderResourceView* srvsHist[] = {
            m_frameCurrSRV.Get(),
            m_historyPrevSRV.Get(),
            m_hudMaskFinalSRV.Get()
        };
        ID3D11UnorderedAccessView* uavsHist[] = { m_historyCurrUAV.Get() };
        ctx->CSSetShader(sh.csUpdateHistoryCache.Get(), nullptr, 0);
        ctx->CSSetShaderResources(0, 3, srvsHist);
        ctx->CSSetUnorderedAccessViews(0, 1, uavsHist, nullptr);
        ctx->Dispatch((m_histW + 7) / 8, (m_histH + 7) / 8, 1);
        UnbindComputeSlots(ctx);
    }
    if (profiler) profiler->EndPass(ctx, GpuProfiler::Pass::HistoryCache);
}

void ReprojectionPipeline::PollOpticalFlowCalibration(
    ID3D11DeviceContext* ctx,
    SensitivityCalibrator& calibrator,
    const AsyncWarpConfig& cfg) {

    if (!ctx || m_pendingStagingIdx < 0) return;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = ctx->Map(m_flowStaging[m_pendingStagingIdx].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
        return;
    }
    if (SUCCEEDED(hr)) {
        const auto* blocks = static_cast<const FlowBlockResult*>(mapped.pData);
        const float aspect = static_cast<float>(m_frameW) / static_cast<float>((std::max)(1u, m_frameH));
        calibrator.ProcessFlowSample(
            blocks,
            kFlowBlockCount,
            m_pendingMouseDx,
            m_pendingMouseDy,
            cfg.horizontalFovDeg,
            aspect,
            kFlowW,
            kFlowH,
            !cfg.autoCalibrateSensitivity || cfg.freezeCalibration,
            cfg.invertY);
        ctx->Unmap(m_flowStaging[m_pendingStagingIdx].Get(), 0);
        m_pendingStagingIdx = -1;
    }
}

bool ReprojectionPipeline::ReadbackFlowBlocksSync(
    ID3D11DeviceContext* ctx,
    std::array<FlowBlockResult, kFlowBlockCount>& outBlocks) {

    if (!ctx) return false;
    ctx->CopyResource(m_flowStaging[0].Get(), m_flowBuffer.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(m_flowStaging[0].Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return false;
    }
    std::memcpy(outBlocks.data(), mapped.pData, sizeof(FlowBlockResult) * kFlowBlockCount);
    ctx->Unmap(m_flowStaging[0].Get(), 0);
    m_pendingStagingIdx = -1;
    return true;
}

void ReprojectionPipeline::RenderReprojected(
    ID3D11DeviceContext* ctx,
    ID3D11RenderTargetView* targetRtv,
    uint32_t outW,
    uint32_t outH,
    float deltaYawRad,
    float deltaPitchRad,
    const AsyncWarpConfig& cfg,
    const OverscanUVBounds& uvBounds,
    GpuProfiler* profiler) {

    if (!ctx || !targetRtv || outW == 0 || outH == 0) return;

    if (!m_hasCurrFrame) {
        const float clearCol[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        ctx->ClearRenderTargetView(targetRtv, clearCol);
        return;
    }

    const auto& sh = m_shaderMgr.Shaders();
    if (!sh.vsFullscreen || !sh.psReproject) return;

    if (profiler) profiler->BeginPass(ctx, GpuProfiler::Pass::Reproject);

    const float aspect = static_cast<float>(outW) / static_cast<float>((std::max)(1u, outH));
    const float tanHalfFovX = std::tan(0.5f * cfg.horizontalFovDeg * kDegToRad);
    const float tanHalfFovY = tanHalfFovX / (std::max)(aspect, 0.25f);

    CBReproject cb{};
    cb.uvMin[0] = uvBounds.uMin;
    cb.uvMin[1] = uvBounds.vMin;
    cb.uvMax[0] = uvBounds.uMax;
    cb.uvMax[1] = uvBounds.vMax;
    cb.screenSize[0] = static_cast<float>(outW);
    cb.screenSize[1] = static_cast<float>(outH);
    cb.deltaYaw = deltaYawRad;
    cb.deltaPitch = deltaPitchRad;
    cb.tanHalfFovX = tanHalfFovX;
    cb.tanHalfFovY = tanHalfFovY;
    cb.historyFovScale = kHistoryFovScale;
    cb.abSplitPosition = cfg.abSplitPosition;
    cb.warpMode = static_cast<int32_t>(cfg.warpMode);
    cb.edgeFillMode = static_cast<int32_t>(cfg.edgeFillMode);
    cb.debugView = static_cast<int32_t>(cfg.debugView);
    cb.historyEnabled = cfg.historyCacheEnabled ? 1 : 0;
    cb.hudMaskEnabled = cfg.hudMaskEnabled ? 1 : 0;
    cb.hudThreshold = cfg.hudMaskThreshold;
    cb.crosshairEnabled = cfg.overlayCrosshairEnabled ? 1 : 0;
    cb.crosshairSize = cfg.overlayCrosshairSize;
    cb.gridCols = kGridCols;
    cb.gridRows = kGridRows;
    cb.flowW = kFlowW;
    cb.flowH = kFlowH;
    UploadCB(ctx, m_cbReproject.Get(), cb);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(outW);
    vp.Height = static_cast<float>(outH);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    ctx->OMSetRenderTargets(1, &targetRtv, nullptr);
    ctx->OMSetDepthStencilState(m_depthDisabled.Get(), 0);
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(m_rasterNoCull.Get());

    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    ID3D11Buffer* cbs[] = { m_cbReproject.Get() };
    ID3D11SamplerState* samps[] = { m_linearClampSampler.Get() };
    ID3D11ShaderResourceView* srvs[] = {
        m_frameCurrSRV.Get(),
        m_hudMaskFinalSRV.Get(),
        m_historyCurrSRV.Get(),
        m_flowSRV.Get()
    };

    ctx->VSSetShader(sh.vsFullscreen.Get(), nullptr, 0);
    ctx->PSSetShader(sh.psReproject.Get(), nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, cbs);
    ctx->PSSetSamplers(0, 1, samps);
    ctx->PSSetShaderResources(0, 4, srvs);

    ctx->Draw(3, 0);
    UnbindPixelSrvs(ctx);

    if (profiler) profiler->EndPass(ctx, GpuProfiler::Pass::Reproject);
}

} // namespace asyncwarp
