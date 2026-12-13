#include "pipeline/ReprojectionPipeline.h"
#include "core/Logger.h"
#include "core/Timer.h"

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
    float frameTexelSize[2];
    float frameDeltaYaw;
    float frameDeltaPitch;
    float tanHalfFovX;
    float tanHalfFovY;
    uint32_t maskW;
    uint32_t maskH;
    float motionActive;
    float pad0[3];
};
static_assert(sizeof(CBHudMask) == 64);

struct alignas(16) CBHistoryRing {
    float uvMin[2];
    float uvMax[2];
    uint32_t ringW;
    uint32_t ringH;
    uint32_t writeSlice;
    float hudMaskEnabled;
};
static_assert(sizeof(CBHistoryRing) == 32);

struct alignas(16) CBInpaint {
    uint32_t dstSize[2];
    uint32_t srcSize[2];
};
static_assert(sizeof(CBInpaint) == 16);

struct alignas(16) CBDenseFlow {
    float uvMin[2];
    float uvMax[2];
    float frameDeltaYaw;
    float frameDeltaPitch;
    float tanHalfFovX;
    float tanHalfFovY;
    uint32_t dstW;
    uint32_t dstH;
    uint32_t srcW;
    uint32_t srcH;
    float hudThreshold;
    float motionScale;
    float pad0[2];
};
static_assert(sizeof(CBDenseFlow) == 64);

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

    float frameSize[2];
    int32_t samplingMode;
    int32_t historySlotCount;

    float residualStrafeUV[2];
    int32_t pullPushPass;
    float pad1;

    int32_t motionMode;
    float extrapFactor;
    float disocclusionThresh;
    int32_t depthValid;

    float predT[3];
    int32_t latewarpActive;

    float historySlots[6][4];
    float historyTrans[6][4];
    float historyExtra[6][4];
};
static_assert(sizeof(CBReproject) == 448);

bool CreateTex2DSrvUav(
    ID3D11Device* dev,
    uint32_t w,
    uint32_t h,
    DXGI_FORMAT fmt,
    bool withUav,
    Microsoft::WRL::ComPtr<ID3D11Texture2D>& outTex,
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& outSrv,
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>* outUav = nullptr,
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView>* outRtv = nullptr) {

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = fmt;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE |
                     (withUav ? D3D11_BIND_UNORDERED_ACCESS : 0) |
                     (outRtv ? D3D11_BIND_RENDER_TARGET : 0);

    if (FAILED(dev->CreateTexture2D(&desc, nullptr, &outTex))) return false;
    if (FAILED(dev->CreateShaderResourceView(outTex.Get(), nullptr, &outSrv))) return false;
    if (withUav && outUav) {
        if (FAILED(dev->CreateUnorderedAccessView(outTex.Get(), nullptr, outUav->GetAddressOf()))) return false;
    }
    if (outRtv) {
        if (FAILED(dev->CreateRenderTargetView(outTex.Get(), nullptr, outRtv->GetAddressOf()))) return false;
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
    ID3D11ShaderResourceView* nullSrvs[10] = {};
    ID3D11UnorderedAccessView* nullUavs[5] = {};
    ctx->CSSetShaderResources(0, 10, nullSrvs);
    ctx->CSSetUnorderedAccessViews(0, 5, nullUavs, nullptr);
}

void UnbindPixelSrvs(ID3D11DeviceContext* ctx) {
    ID3D11ShaderResourceView* nullSrvs[9] = {};
    ctx->PSSetShaderResources(0, 9, nullSrvs);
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

    // Probe BYO DLL presence cleanly without creating a D3D12 device until Mode 4 is selected
    m_latewarp.ProbeDllAvailability();
    return true;
}

void ReprojectionPipeline::Shutdown() {
    m_latewarp.Shutdown();
    m_cbLatewarpPrep.Reset();
    ClearAllState();
    ClearOutputState();

    m_cbOpticalFlow.Reset();
    m_cbDenseFlow.Reset();
    m_cbHudMask.Reset();
    m_cbHistoryRing.Reset();
    m_cbInpaint.Reset();
    m_cbReproject.Reset();
    m_linearClampSampler.Reset();
    m_rasterNoCull.Reset();
    m_depthDisabled.Reset();

    for (int i = 0; i < 3; ++i) {
        m_densePrevLuma[i].Reset(); m_densePrevLumaSRV[i].Reset(); m_densePrevLumaUAV[i].Reset();
        m_denseCurrLuma[i].Reset(); m_denseCurrLumaSRV[i].Reset(); m_denseCurrLumaUAV[i].Reset();
    }
    m_denseFlowRaw.Reset(); m_denseFlowRawSRV.Reset(); m_denseFlowRawUAV.Reset();
    m_denseFlowFiltered.Reset(); m_denseFlowFilteredSRV.Reset(); m_denseFlowFilteredUAV.Reset();
    m_denseGridBuffer.Reset(); m_denseGridUAV.Reset();
    for (auto& s : m_denseGridStaging) s.Reset();
    for (auto& m : m_pendingDenseMeta) m = PendingDenseGridMeta{};
    m_depthCapTex.Reset(); m_depthCapUAV.Reset();
    for (auto& s : m_depthCapStaging) s.Reset();
    m_depthCapPending = { false, false };
    ClearDepthState();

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
    for (auto& m : m_pendingFlowMeta) m = PendingFlowMeta{};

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
    m_hudTemp.Reset();
    m_hudTempSRV.Reset();
    m_hudTempUAV.Reset();
    m_hudMaskFilled.Reset();
    m_hudMaskFilledSRV.Reset();
    m_hudMaskFilledUAV.Reset();
    m_hudMaskFilledPrev.Reset();
    m_hudMaskFilledPrevSRV.Reset();
    m_hudMaskFilledPrevUAV.Reset();
    m_hudMaskFinal.Reset();
    m_hudMaskFinalSRV.Reset();
    m_hudMaskFinalUAV.Reset();

    m_historyRing.Reset();
    m_historyRingSRV.Reset();
    m_historyRingUAV.Reset();
    for (auto& s : m_ringSlots) s = HistorySlotMeta{};
    m_ringWriteIdx = 0;

    m_frameW = 0;
    m_frameH = 0;
    m_maskW = 0;
    m_maskH = 0;
    m_histW = 0;
    m_histH = 0;
    m_hasCurrFrame = false;
    m_hasPrevFrame = false;
    m_newFramePendingForLatewarp = false;
    m_lwGameYawRad = 0.0f;
    m_lwGamePitchRad = 0.0f;
    m_lwGamePos = Translation3D{};
    for (auto& m : m_pendingFlowMeta) m.active = false;
}

void ReprojectionPipeline::ClearOutputState() {
    m_warpedScene.Reset();
    m_warpedSceneRTV.Reset();
    m_warpedSceneSRV.Reset();
    for (uint32_t i = 0; i < kInpaintLevels; ++i) {
        m_inpaintPull[i].Reset();
        m_inpaintPullSRV[i].Reset();
        m_inpaintPullUAV[i].Reset();
        if (i + 1 < kInpaintLevels) {
            m_inpaintPush[i].Reset();
            m_inpaintPushSRV[i].Reset();
            m_inpaintPushUAV[i].Reset();
        }
    }
    m_outW = 0;
    m_outH = 0;
}

bool ReprojectionPipeline::CreateStaticResources() {
    if (!CreateConstBuffer(m_device, sizeof(CBOpticalFlow), m_cbOpticalFlow)) return false;
    if (!CreateConstBuffer(m_device, sizeof(CBDenseFlow), m_cbDenseFlow)) return false;
    if (!CreateConstBuffer(m_device, sizeof(CBHudMask), m_cbHudMask)) return false;
    if (!CreateConstBuffer(m_device, sizeof(CBHistoryRing), m_cbHistoryRing)) return false;
    if (!CreateConstBuffer(m_device, sizeof(CBInpaint), m_cbInpaint)) return false;
    if (!CreateConstBuffer(m_device, sizeof(CBReproject), m_cbReproject)) return false;
    if (!CreateConstBuffer(m_device, 48, m_cbLatewarpPrep)) return false;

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

    // Dense Residual Flow 3-level luma pyramids (320x180, 160x90, 80x45)
    for (uint32_t lvl = 0; lvl < 3; ++lvl) {
        const uint32_t pw = kDenseW >> lvl;
        const uint32_t ph = kDenseH >> lvl;
        if (!CreateTex2DSrvUav(m_device, pw, ph, DXGI_FORMAT_R16_FLOAT, true,
                               m_densePrevLuma[lvl], m_densePrevLumaSRV[lvl], &m_densePrevLumaUAV[lvl])) return false;
        if (!CreateTex2DSrvUav(m_device, pw, ph, DXGI_FORMAT_R16_FLOAT, true,
                               m_denseCurrLuma[lvl], m_denseCurrLumaSRV[lvl], &m_denseCurrLumaUAV[lvl])) return false;
    }
    if (!CreateTex2DSrvUav(m_device, kDenseW, kDenseH, DXGI_FORMAT_R16G16B16A16_FLOAT, true,
                           m_denseFlowRaw, m_denseFlowRawSRV, &m_denseFlowRawUAV)) return false;
    if (!CreateTex2DSrvUav(m_device, kDenseW, kDenseH, DXGI_FORMAT_R16G16B16A16_FLOAT, true,
                           m_denseFlowFiltered, m_denseFlowFilteredSRV, &m_denseFlowFilteredUAV)) return false;

    {
        D3D11_BUFFER_DESC dsb{};
        dsb.ByteWidth = kDenseGridCount * sizeof(DenseFlowGridSample);
        dsb.Usage = D3D11_USAGE_DEFAULT;
        dsb.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        dsb.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        dsb.StructureByteStride = sizeof(DenseFlowGridSample);
        if (FAILED(m_device->CreateBuffer(&dsb, nullptr, &m_denseGridBuffer))) return false;

        D3D11_UNORDERED_ACCESS_VIEW_DESC duv{};
        duv.Format = DXGI_FORMAT_UNKNOWN;
        duv.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        duv.Buffer.NumElements = kDenseGridCount;
        if (FAILED(m_device->CreateUnorderedAccessView(m_denseGridBuffer.Get(), &duv, &m_denseGridUAV))) return false;

        dsb.Usage = D3D11_USAGE_STAGING;
        dsb.BindFlags = 0;
        dsb.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (auto& s : m_denseGridStaging) {
            if (FAILED(m_device->CreateBuffer(&dsb, nullptr, &s))) return false;
        }
    }

    // 336x196 non-blocking capture staging for async DepthEstimator
    {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kDepthInW; td.Height = kDepthInH; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m_depthCapTex))) return false;
        if (FAILED(m_device->CreateUnorderedAccessView(m_depthCapTex.Get(), nullptr, &m_depthCapUAV))) return false;

        td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (auto& s : m_depthCapStaging) {
            if (FAILED(m_device->CreateTexture2D(&td, nullptr, &s))) return false;
        }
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

    if (!CreateTex2DSrvUav(m_device, m_frameW, m_frameH, DXGI_FORMAT_B8G8R8A8_UNORM, false,
                           m_frameCurr, m_frameCurrSRV)) return false;
    if (!CreateTex2DSrvUav(m_device, m_frameW, m_frameH, DXGI_FORMAT_B8G8R8A8_UNORM, false,
                           m_framePrev, m_framePrevSRV)) return false;

    m_maskW = (std::max)(16u, m_frameW / 2);
    m_maskH = (std::max)(16u, m_frameH / 2);
    if (!CreateTex2DSrvUav(m_device, m_maskW, m_maskH, DXGI_FORMAT_R16_FLOAT, true,
                           m_hudMaskCurr, m_hudMaskCurrSRV, &m_hudMaskCurrUAV)) return false;
    if (!CreateTex2DSrvUav(m_device, m_maskW, m_maskH, DXGI_FORMAT_R16_FLOAT, true,
                           m_hudMaskPrev, m_hudMaskPrevSRV, &m_hudMaskPrevUAV)) return false;
    if (!CreateTex2DSrvUav(m_device, m_maskW, m_maskH, DXGI_FORMAT_R16G16_FLOAT, true,
                           m_hudTemp, m_hudTempSRV, &m_hudTempUAV)) return false;
    if (!CreateTex2DSrvUav(m_device, m_maskW, m_maskH, DXGI_FORMAT_R16_FLOAT, true,
                           m_hudMaskFilled, m_hudMaskFilledSRV, &m_hudMaskFilledUAV)) return false;
    if (!CreateTex2DSrvUav(m_device, m_maskW, m_maskH, DXGI_FORMAT_R16_FLOAT, true,
                           m_hudMaskFilledPrev, m_hudMaskFilledPrevSRV, &m_hudMaskFilledPrevUAV)) return false;
    if (!CreateTex2DSrvUav(m_device, m_maskW, m_maskH, DXGI_FORMAT_R16_FLOAT, true,
                           m_hudMaskFinal, m_hudMaskFinalSRV, &m_hudMaskFinalUAV)) return false;

    return true;
}

bool ReprojectionPipeline::EnsureHistoryResources(ID3D11DeviceContext* ctx, bool historyHalfRes) {
    if (!m_device || m_frameW == 0 || m_frameH == 0) return false;
    const uint32_t wantW = historyHalfRes ? (std::max)(64u, m_frameW / 2) : m_frameW;
    const uint32_t wantH = historyHalfRes ? (std::max)(64u, m_frameH / 2) : m_frameH;
    if (m_historyRing && m_histW == wantW && m_histH == wantH) {
        return true;
    }

    m_historyRing.Reset();
    m_historyRingSRV.Reset();
    m_historyRingUAV.Reset();

    m_historyHalfRes = historyHalfRes;
    m_histW = wantW;
    m_histH = wantH;

    D3D11_TEXTURE2D_DESC arrDesc{};
    arrDesc.Width = m_histW;
    arrDesc.Height = m_histH;
    arrDesc.MipLevels = 1;
    arrDesc.ArraySize = kHistoryRingSize;
    arrDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    arrDesc.SampleDesc.Count = 1;
    arrDesc.Usage = D3D11_USAGE_DEFAULT;
    arrDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(m_device->CreateTexture2D(&arrDesc, nullptr, &m_historyRing))) return false;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    srvDesc.Texture2DArray.MipLevels = 1;
    srvDesc.Texture2DArray.FirstArraySlice = 0;
    srvDesc.Texture2DArray.ArraySize = kHistoryRingSize;
    if (FAILED(m_device->CreateShaderResourceView(m_historyRing.Get(), &srvDesc, &m_historyRingSRV))) return false;

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
    uavDesc.Texture2DArray.MipSlice = 0;
    uavDesc.Texture2DArray.FirstArraySlice = 0;
    uavDesc.Texture2DArray.ArraySize = kHistoryRingSize;
    if (FAILED(m_device->CreateUnorderedAccessView(m_historyRing.Get(), &uavDesc, &m_historyRingUAV))) return false;

    ClearHistoryCache(ctx);
    return true;
}

bool ReprojectionPipeline::EnsureOutputResources(uint32_t outW, uint32_t outH) {
    if (!m_device || outW == 0 || outH == 0) return false;
    if (m_outW == outW && m_outH == outH && m_warpedScene) {
        return true;
    }

    ClearOutputState();
    m_outW = outW;
    m_outH = outH;

    if (!CreateTex2DSrvUav(m_device, m_outW, m_outH, DXGI_FORMAT_R8G8B8A8_UNORM, false,
                           m_warpedScene, m_warpedSceneSRV, nullptr, &m_warpedSceneRTV)) {
        return false;
    }

    // 5-level Pull-Push pyramid (1/2 res down to 1/32 res)
    uint32_t w = (std::max)(16u, m_outW / 2);
    uint32_t h = (std::max)(16u, m_outH / 2);
    for (uint32_t i = 0; i < kInpaintLevels; ++i) {
        m_mipW[i] = w;
        m_mipH[i] = h;
        if (!CreateTex2DSrvUav(m_device, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, true,
                               m_inpaintPull[i], m_inpaintPullSRV[i], &m_inpaintPullUAV[i])) {
            ClearOutputState();
            return false;
        }
        if (i + 1 < kInpaintLevels) {
            if (!CreateTex2DSrvUav(m_device, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, true,
                                   m_inpaintPush[i], m_inpaintPushSRV[i], &m_inpaintPushUAV[i])) {
                ClearOutputState();
                return false;
            }
        }
        w = (std::max)(2u, w / 2);
        h = (std::max)(2u, h / 2);
    }
    return true;
}

void ReprojectionPipeline::ClearHudMask(ID3D11DeviceContext* ctx) {
    if (!ctx) return;
    const float zeros[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (m_hudMaskCurrUAV) ctx->ClearUnorderedAccessViewFloat(m_hudMaskCurrUAV.Get(), zeros);
    if (m_hudMaskPrevUAV) ctx->ClearUnorderedAccessViewFloat(m_hudMaskPrevUAV.Get(), zeros);
    if (m_hudTempUAV) ctx->ClearUnorderedAccessViewFloat(m_hudTempUAV.Get(), zeros);
    if (m_hudMaskFilledUAV) ctx->ClearUnorderedAccessViewFloat(m_hudMaskFilledUAV.Get(), zeros);
    if (m_hudMaskFilledPrevUAV) ctx->ClearUnorderedAccessViewFloat(m_hudMaskFilledPrevUAV.Get(), zeros);
    if (m_hudMaskFinalUAV) ctx->ClearUnorderedAccessViewFloat(m_hudMaskFinalUAV.Get(), zeros);
}

void ReprojectionPipeline::ClearHistoryCache(ID3D11DeviceContext* ctx) {
    if (!ctx) return;
    const float zeros[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (m_historyRingUAV) ctx->ClearUnorderedAccessViewFloat(m_historyRingUAV.Get(), zeros);
    for (auto& s : m_ringSlots) s = HistorySlotMeta{};
    m_ringWriteIdx = 0;
    m_lwGameYawRad = 0.0f;
    m_lwGamePitchRad = 0.0f;
    m_lwGamePos = Translation3D{};
    m_newFramePendingForLatewarp = true;
    m_latewarp.ResetHistory();
}

void ReprojectionPipeline::ProcessNewGameFrame(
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
    bool wasMenuPaused,
    bool freezeHudLearning) {

    if (!ctx || !newlyAcquiredTex) return;

    D3D11_TEXTURE2D_DESC texDesc{};
    newlyAcquiredTex->GetDesc(&texDesc);
    if (!EnsureFrameResources(texDesc.Width, texDesc.Height)) {
        return;
    }
    if (!EnsureHistoryResources(ctx, cfg.historyCacheHalfRes)) {
        return;
    }

    const auto& sh = m_shaderMgr.Shaders();
    const float aspect = static_cast<float>(m_frameW) / static_cast<float>((std::max)(1u, m_frameH));
    const float tanHalfFovX = std::tan(0.5f * cfg.horizontalFovDeg * kDegToRad);
    const float tanHalfFovY = tanHalfFovX / (std::max)(aspect, 0.25f);

    const float radPerCount = degPerCount * kDegToRad;
    const float frameDeltaYaw = static_cast<float>(frameMouseDx) * radPerCount;
    const float frameDeltaPitch = (cfg.invertY ? static_cast<float>(frameMouseDy) : static_cast<float>(-frameMouseDy)) * radPerCount;

    UnbindPixelSrvs(ctx);

    // --- Pass D: Before overwriting FrameCurr, push outgoing FrameCurr + HudMaskFinal into 6-Frame History Ring ---
    if (profiler) profiler->BeginPass(ctx, GpuProfiler::Pass::HistoryCache);
    if (m_hasCurrFrame && cfg.historyCacheEnabled && sh.csWriteHistorySlice) {
        CBHistoryRing cbRing{};
        cbRing.uvMin[0] = uvBounds.uMin;
        cbRing.uvMin[1] = uvBounds.vMin;
        cbRing.uvMax[0] = uvBounds.uMax;
        cbRing.uvMax[1] = uvBounds.vMax;
        cbRing.ringW = m_histW;
        cbRing.ringH = m_histH;
        cbRing.writeSlice = m_ringWriteIdx;
        cbRing.hudMaskEnabled = cfg.hudMaskEnabled ? 1.0f : 0.0f;
        UploadCB(ctx, m_cbHistoryRing.Get(), cbRing);

        ID3D11Buffer* cbs[] = { m_cbHistoryRing.Get() };
        ID3D11SamplerState* samps[] = { m_linearClampSampler.Get() };
        ID3D11ShaderResourceView* srvs[] = { m_frameCurrSRV.Get(), m_hudMaskFinalSRV.Get() };
        ID3D11UnorderedAccessView* uavs[] = { m_historyRingUAV.Get() };

        ctx->CSSetShader(sh.csWriteHistorySlice.Get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, cbs);
        ctx->CSSetSamplers(0, 1, samps);
        ctx->CSSetShaderResources(0, 2, srvs);
        ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
        ctx->Dispatch((m_histW + 7) / 8, (m_histH + 7) / 8, 1);
        UnbindComputeSlots(ctx);

        HistorySlotMeta newSlot{};
        newSlot.captureQpc = (prevBaseQpc > 0) ? prevBaseQpc : currBaseQpc;
        newSlot.valid = true;
        m_ringSlots[m_ringWriteIdx] = newSlot;
        m_ringWriteIdx = (m_ringWriteIdx + 1) % kHistoryRingSize;

        for (auto& s : m_ringSlots) {
            if (s.valid) {
                s.cumYawFromCurr += frameDeltaYaw;
                s.cumPitchFromCurr += frameDeltaPitch;
            }
        }
    }
    if (profiler) profiler->EndPass(ctx, GpuProfiler::Pass::HistoryCache);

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
            std::swap(m_hudMaskFilled, m_hudMaskFilledPrev);
            std::swap(m_hudMaskFilledSRV, m_hudMaskFilledPrevSRV);
            std::swap(m_hudMaskFilledUAV, m_hudMaskFilledPrevUAV);
        }
        m_hasPrevFrame = true;
    }

    ctx->CopyResource(m_frameCurr.Get(), newlyAcquiredTex);
    m_hasCurrFrame = true;
    m_newFramePendingForLatewarp = true;
    if (m_hasPrevFrame && !wasMenuPaused) {
        m_lwGameYawRad += frameDeltaYaw;
        m_lwGamePitchRad = std::clamp(m_lwGamePitchRad + frameDeltaPitch, -1.45f, 1.45f);
    }

    if (!sh.csDownscaleLuma || !sh.csSparseBlockMatch ||
        !sh.csUpdateHudMask || !sh.csHudFillH || !sh.csHudFillV || !sh.csDilateFeatherHudMask) {
        return;
    }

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

        ID3D11ShaderResourceView* srvsDown[] = { m_frameCurrSRV.Get() };
        ID3D11UnorderedAccessView* uavsDown[] = { m_lumaCurrUAV.Get() };
        ctx->CSSetShader(sh.csDownscaleLuma.Get(), nullptr, 0);
        ctx->CSSetShaderResources(0, 1, srvsDown);
        ctx->CSSetUnorderedAccessViews(0, 1, uavsDown, nullptr);
        ctx->Dispatch((kFlowW + 7) / 8, (kFlowH + 7) / 8, 1);
        UnbindComputeSlots(ctx);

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

            ctx->CopyResource(m_flowStaging[m_writeStagingIdx].Get(), m_flowBuffer.Get());
            m_pendingFlowMeta[m_writeStagingIdx] = PendingFlowMeta{
                prevBaseQpc, currBaseQpc, frameMouseDx, frameMouseDy, frameDtSec, wasMenuPaused, true
            };
            m_readStagingIdx = m_writeStagingIdx;
            m_writeStagingIdx = (m_writeStagingIdx + 1) % 2;
        }
    }
    if (profiler) profiler->EndPass(ctx, GpuProfiler::Pass::OpticalFlow);

    // --- Pass C: Temporal Persistence HUD Mask + Bounded Interior Fill + 3x3 Feather ---
    if (profiler) profiler->BeginPass(ctx, GpuProfiler::Pass::HudMask);
    if (m_hasPrevFrame && cfg.hudMaskEnabled) {
        const float rotMag = std::sqrt(frameDeltaYaw * frameDeltaYaw + frameDeltaPitch * frameDeltaPitch);
        const bool movedEnough = (rotMag > 0.00611f); // > 0.35 deg
        CBHudMask cbHud{};
        cbHud.uvMin[0] = uvBounds.uMin;
        cbHud.uvMin[1] = uvBounds.vMin;
        cbHud.uvMax[0] = uvBounds.uMax;
        cbHud.uvMax[1] = uvBounds.vMax;
        cbHud.frameTexelSize[0] = 1.0f / static_cast<float>((std::max)(1u, m_frameW));
        cbHud.frameTexelSize[1] = 1.0f / static_cast<float>((std::max)(1u, m_frameH));
        cbHud.frameDeltaYaw = frameDeltaYaw;
        cbHud.frameDeltaPitch = frameDeltaPitch;
        cbHud.tanHalfFovX = tanHalfFovX;
        cbHud.tanHalfFovY = tanHalfFovY;
        cbHud.maskW = m_maskW;
        cbHud.maskH = m_maskH;
        cbHud.motionActive = (movedEnough && !freezeHudLearning) ? 1.0f : 0.0f;
        UploadCB(ctx, m_cbHudMask.Get(), cbHud);

        ID3D11Buffer* cbs[] = { m_cbHudMask.Get() };
        ID3D11SamplerState* samps[] = { m_linearClampSampler.Get() };
        ctx->CSSetConstantBuffers(0, 1, cbs);
        ctx->CSSetSamplers(0, 1, samps);

        const UINT gx = (m_maskW + 7) / 8;
        const UINT gy = (m_maskH + 7) / 8;

        // C1: Seed edge persistence (HudMaskPrev -> HudMaskCurr)
        {
            ID3D11ShaderResourceView* srvs[] = { m_frameCurrSRV.Get(), m_framePrevSRV.Get(), m_hudMaskPrevSRV.Get() };
            ID3D11UnorderedAccessView* uavs[] = { m_hudMaskCurrUAV.Get() };
            ctx->CSSetShader(sh.csUpdateHudMask.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 3, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(gx, gy, 1);
            UnbindComputeSlots(ctx);
        }

        // C2: Separable bounded horizontal enclosure scan (HudMaskCurr -> HudTemp)
        {
            ID3D11ShaderResourceView* srvs[] = { m_frameCurrSRV.Get(), m_framePrevSRV.Get(), m_hudMaskCurrSRV.Get() };
            ID3D11UnorderedAccessView* uavs[] = { nullptr, m_hudTempUAV.Get() };
            ctx->CSSetShader(sh.csHudFillH.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 3, srvs);
            ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
            ctx->Dispatch(gx, gy, 1);
            UnbindComputeSlots(ctx);
        }

        // C3: Separable bounded vertical enclosure scan + temporal hysteresis (HudTemp + HudMaskFilledPrev -> HudMaskFilled)
        {
            ID3D11ShaderResourceView* srvs[] = { nullptr, nullptr, nullptr, m_hudTempSRV.Get(), m_hudMaskFilledPrevSRV.Get() };
            ID3D11UnorderedAccessView* uavs[] = { m_hudMaskFilledUAV.Get() };
            ctx->CSSetShader(sh.csHudFillV.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 5, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(gx, gy, 1);
            UnbindComputeSlots(ctx);
        }

        // C4: Tight 3x3 dilation + feathering (HudMaskFilled -> HudMaskFinal)
        {
            ID3D11ShaderResourceView* srvs[] = { nullptr, nullptr, m_hudMaskFilledSRV.Get() };
            ID3D11UnorderedAccessView* uavs[] = { m_hudMaskFinalUAV.Get() };
            ctx->CSSetShader(sh.csDilateFeatherHudMask.Get(), nullptr, 0);
            ctx->CSSetShaderResources(0, 3, srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(gx, gy, 1);
            UnbindComputeSlots(ctx);
        }
    }
    if (profiler) profiler->EndPass(ctx, GpuProfiler::Pass::HudMask);
}

bool ReprojectionPipeline::PollOpticalFlowCalibration(
    ID3D11DeviceContext* ctx,
    SensitivityCalibrator& calibrator,
    const AsyncWarpConfig& cfg,
    CompletedFlowSample* outCompleted,
    const RawInputManager* rawInput,
    float activeLatencyMs) {

    if (!ctx) return false;

    // Check oldest/pending slots cleanly
    for (int offset = 0; offset < 2; ++offset) {
        const int idx = (m_readStagingIdx + offset) % 2;
        auto& meta = m_pendingFlowMeta[idx];
        if (!meta.active) continue;

        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT hr = ctx->Map(m_flowStaging[idx].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
            continue;
        }
        if (SUCCEEDED(hr)) {
            if (meta.wasMenuPaused) {
                ctx->Unmap(m_flowStaging[idx].Get(), 0);
                if (outCompleted) {
                    outCompleted->prevBaseQpc = meta.prevBaseQpc;
                    outCompleted->currBaseQpc = meta.currBaseQpc;
                    outCompleted->mouseDx = 0;
                    outCompleted->mouseDy = 0;
                    outCompleted->frameDtSec = meta.frameDtSec;
                    outCompleted->wasMenuPaused = true;
                    outCompleted->calibration = calibrator.Report();
                }
                meta.active = false;
                return false;
            }

            int32_t alignedDx = meta.mouseDx;
            int32_t alignedDy = meta.mouseDy;
            if (rawInput && meta.prevBaseQpc > 0 && meta.currBaseQpc > meta.prevBaseQpc) {
                const int64_t latTicks = MsToQpc(static_cast<double>(activeLatencyMs));
                const MouseDelta d = rawInput->QueryDeltaBetween(
                    meta.prevBaseQpc - latTicks,
                    meta.currBaseQpc - latTicks);
                alignedDx = d.dx;
                alignedDy = d.dy;
            }

            const auto* blocks = static_cast<const FlowBlockResult*>(mapped.pData);
            const float aspect = static_cast<float>(m_frameW) / static_cast<float>((std::max)(1u, m_frameH));
            calibrator.ProcessFlowSample(
                blocks,
                kFlowBlockCount,
                alignedDx,
                alignedDy,
                cfg.horizontalFovDeg,
                aspect,
                kFlowW,
                kFlowH,
                !cfg.autoCalibrateSensitivity || cfg.freezeCalibration,
                cfg.invertY);
            ctx->Unmap(m_flowStaging[idx].Get(), 0);

            if (outCompleted) {
                outCompleted->prevBaseQpc = meta.prevBaseQpc;
                outCompleted->currBaseQpc = meta.currBaseQpc;
                outCompleted->mouseDx = alignedDx;
                outCompleted->mouseDy = alignedDy;
                outCompleted->frameDtSec = meta.frameDtSec;
                outCompleted->wasMenuPaused = false;
                outCompleted->calibration = calibrator.Report();
            }
            meta.active = false;
            return true;
        }
        meta.active = false;
    }
    return false;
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
    for (auto& m : m_pendingFlowMeta) m.active = false;
    return true;
}

void ReprojectionPipeline::DispatchDenseResidualFlow(
    ID3D11DeviceContext* ctx,
    float frameDeltaYawRad,
    float frameDeltaPitchRad,
    int64_t prevBaseQpc,
    int64_t currBaseQpc,
    float frameDtSec,
    bool wasMenuPaused,
    const AsyncWarpConfig& cfg,
    const OverscanUVBounds& uvBounds,
    GpuProfiler* profiler) {

    if (!ctx || !m_hasPrevFrame || !m_hasCurrFrame) return;
    const auto& sh = m_shaderMgr.Shaders();
    if (!sh.csWarpPrevRotation || !sh.csDownsampleLuma2x ||
        !sh.csDenseFlowMatch || !sh.csFilterDenseFlow || !sh.csSampleFlowGrid) {
        return;
    }

    if (profiler) profiler->BeginPass(ctx, GpuProfiler::Pass::DenseResidualFlow);

    const float aspect = static_cast<float>((std::max)(1u, m_frameW)) /
                         static_cast<float>((std::max)(1u, m_frameH));
    const float tanHalfFovX = std::tan(0.5f * cfg.horizontalFovDeg * kDegToRad);
    const float tanHalfFovY = tanHalfFovX / (std::max)(aspect, 0.25f);

    ID3D11Buffer* cbs[] = { m_cbDenseFlow.Get() };
    ID3D11SamplerState* samps[] = { m_linearClampSampler.Get() };
    ctx->CSSetConstantBuffers(0, 1, cbs);
    ctx->CSSetSamplers(0, 1, samps);

    auto makeCB = [&](uint32_t dW, uint32_t dH, uint32_t sW, uint32_t sH) {
        CBDenseFlow cb{};
        cb.uvMin[0] = uvBounds.uMin; cb.uvMin[1] = uvBounds.vMin;
        cb.uvMax[0] = uvBounds.uMax; cb.uvMax[1] = uvBounds.vMax;
        cb.frameDeltaYaw = frameDeltaYawRad;
        cb.frameDeltaPitch = frameDeltaPitchRad;
        cb.tanHalfFovX = tanHalfFovX;
        cb.tanHalfFovY = tanHalfFovY;
        cb.dstW = dW; cb.dstH = dH;
        cb.srcW = sW; cb.srcH = sH;
        cb.hudThreshold = cfg.hudMaskThreshold;
        cb.motionScale = 1.0f;
        UploadCB(ctx, m_cbDenseFlow.Get(), cb);
    };

    // 1. CSWarpPrevRotation -> L0 (320x180)
    makeCB(kDenseW, kDenseH, m_frameW, m_frameH);
    {
        ID3D11ShaderResourceView* srvs[] = { m_frameCurrSRV.Get(), m_framePrevSRV.Get() };
        ID3D11UnorderedAccessView* uavs[] = { m_densePrevLumaUAV[0].Get(), m_denseCurrLumaUAV[0].Get() };
        ctx->CSSetShader(sh.csWarpPrevRotation.Get(), nullptr, 0);
        ctx->CSSetShaderResources(0, 2, srvs);
        ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        ctx->Dispatch((kDenseW + 7) / 8, (kDenseH + 7) / 8, 1);
        UnbindComputeSlots(ctx);
    }

    // 2. Build L1 (160x90) and L2 (80x45)
    ctx->CSSetShader(sh.csDownsampleLuma2x.Get(), nullptr, 0);
    for (uint32_t lvl = 1; lvl < 3; ++lvl) {
        const uint32_t dW = kDenseW >> lvl;
        const uint32_t dH = kDenseH >> lvl;
        const uint32_t sW = kDenseW >> (lvl - 1);
        const uint32_t sH = kDenseH >> (lvl - 1);
        makeCB(dW, dH, sW, sH);
        ID3D11ShaderResourceView* srvs[] = { nullptr, nullptr, nullptr, m_densePrevLumaSRV[lvl - 1].Get(), m_denseCurrLumaSRV[lvl - 1].Get() };
        ID3D11UnorderedAccessView* uavs[] = { m_densePrevLumaUAV[lvl].Get(), m_denseCurrLumaUAV[lvl].Get() };
        ctx->CSSetShaderResources(0, 5, srvs);
        ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        ctx->Dispatch((dW + 7) / 8, (dH + 7) / 8, 1);
        UnbindComputeSlots(ctx);
    }

    // 3. Coarse-to-fine block matching -> Raw Dense Flow (320x180)
    makeCB(kDenseW, kDenseH, kDenseW, kDenseH);
    {
        ID3D11ShaderResourceView* srvs[] = {
            nullptr, nullptr, nullptr,
            m_densePrevLumaSRV[0].Get(), m_denseCurrLumaSRV[0].Get(),
            m_densePrevLumaSRV[1].Get(), m_denseCurrLumaSRV[1].Get(),
            m_densePrevLumaSRV[2].Get(), m_denseCurrLumaSRV[2].Get()
        };
        ID3D11UnorderedAccessView* uavs[] = { nullptr, nullptr, m_denseFlowRawUAV.Get() };
        ctx->CSSetShader(sh.csDenseFlowMatch.Get(), nullptr, 0);
        ctx->CSSetShaderResources(0, 9, srvs);
        ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
        ctx->Dispatch((kDenseW + 7) / 8, (kDenseH + 7) / 8, 1);
        UnbindComputeSlots(ctx);
    }

    // 4. Spatial bilateral filter + HUD mask zeroing -> Filtered Dense Flow (320x180)
    {
        ID3D11ShaderResourceView* srvs[] = {
            nullptr, nullptr, m_hudMaskFinalSRV.Get(),
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            m_denseFlowRawSRV.Get()
        };
        ID3D11UnorderedAccessView* uavs[] = { nullptr, nullptr, m_denseFlowFilteredUAV.Get() };
        ctx->CSSetShader(sh.csFilterDenseFlow.Get(), nullptr, 0);
        ctx->CSSetShaderResources(0, 10, srvs);
        ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
        ctx->Dispatch((kDenseW + 7) / 8, (kDenseH + 7) / 8, 1);
        UnbindComputeSlots(ctx);
    }

    // 5. Sample 16x9 structured grid & async stage for CPU TranslationEstimator
    {
        ID3D11ShaderResourceView* srvs[] = {
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            m_denseFlowFilteredSRV.Get()
        };
        ID3D11UnorderedAccessView* uavs[] = { nullptr, nullptr, nullptr, m_denseGridUAV.Get() };
        ctx->CSSetShader(sh.csSampleFlowGrid.Get(), nullptr, 0);
        ctx->CSSetShaderResources(0, 10, srvs);
        ctx->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
        ctx->Dispatch(kDenseGridCols, kDenseGridRows, 1);
        UnbindComputeSlots(ctx);

        ctx->CopyResource(m_denseGridStaging[m_writeDenseIdx].Get(), m_denseGridBuffer.Get());
        m_pendingDenseMeta[m_writeDenseIdx] = PendingDenseGridMeta{
            prevBaseQpc, currBaseQpc, frameDtSec, wasMenuPaused, true
        };
        m_readDenseIdx = m_writeDenseIdx;
        m_writeDenseIdx = (m_writeDenseIdx + 1) % 2;
    }

    if (profiler) profiler->EndPass(ctx, GpuProfiler::Pass::DenseResidualFlow);
}

bool ReprojectionPipeline::PollDenseFlowGrid(
    ID3D11DeviceContext* ctx,
    std::array<DenseFlowGridSample, kDenseGridCount>& outSamples,
    int64_t& outPrevQpc,
    int64_t& outCurrQpc,
    float& outDtSec,
    bool& outMenuPaused) {

    if (!ctx) return false;
    for (int offset = 0; offset < 2; ++offset) {
        const int idx = (m_readDenseIdx + offset) % 2;
        auto& meta = m_pendingDenseMeta[idx];
        if (!meta.active) continue;

        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT hr = ctx->Map(m_denseGridStaging[idx].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) continue;
        if (SUCCEEDED(hr)) {
            std::memcpy(outSamples.data(), mapped.pData, sizeof(DenseFlowGridSample) * kDenseGridCount);
            ctx->Unmap(m_denseGridStaging[idx].Get(), 0);
            outPrevQpc = meta.prevBaseQpc;
            outCurrQpc = meta.currBaseQpc;
            outDtSec = meta.frameDtSec;
            outMenuPaused = meta.wasMenuPaused;
            meta.active = false;
            return true;
        }
        meta.active = false;
    }
    return false;
}

bool ReprojectionPipeline::ReadbackDenseFlowGridSync(
    ID3D11DeviceContext* ctx,
    std::array<DenseFlowGridSample, kDenseGridCount>& outSamples) {

    if (!ctx || !m_denseGridBuffer || !m_denseGridStaging[0]) return false;
    ctx->CopyResource(m_denseGridStaging[0].Get(), m_denseGridBuffer.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(m_denseGridStaging[0].Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return false;
    }
    std::memcpy(outSamples.data(), mapped.pData, sizeof(DenseFlowGridSample) * kDenseGridCount);
    ctx->Unmap(m_denseGridStaging[0].Get(), 0);
    for (auto& m : m_pendingDenseMeta) m.active = false;
    return true;
}

void ReprojectionPipeline::DispatchDepthColorDownscale(ID3D11DeviceContext* ctx, const OverscanUVBounds& uvBounds) {
    if (!ctx || !m_hasCurrFrame || !m_depthCapTex || !m_depthCapUAV) return;
    const auto& sh = m_shaderMgr.Shaders();
    if (!sh.csDownscaleColorForDepth) return;

    CBDenseFlow cb{};
    cb.uvMin[0] = uvBounds.uMin; cb.uvMin[1] = uvBounds.vMin;
    cb.uvMax[0] = uvBounds.uMax; cb.uvMax[1] = uvBounds.vMax;
    cb.dstW = kDepthInW; cb.dstH = kDepthInH;
    UploadCB(ctx, m_cbDenseFlow.Get(), cb);

    ID3D11Buffer* cbs[] = { m_cbDenseFlow.Get() };
    ID3D11SamplerState* samps[] = { m_linearClampSampler.Get() };
    ID3D11ShaderResourceView* srvs[] = { m_frameCurrSRV.Get() };
    ID3D11UnorderedAccessView* uavs[] = { nullptr, nullptr, nullptr, nullptr, m_depthCapUAV.Get() };
    ctx->CSSetShader(sh.csDownscaleColorForDepth.Get(), nullptr, 0);
    ctx->CSSetConstantBuffers(0, 1, cbs);
    ctx->CSSetSamplers(0, 1, samps);
    ctx->CSSetShaderResources(0, 1, srvs);
    ctx->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
    ctx->Dispatch((kDepthInW + 7) / 8, (kDepthInH + 7) / 8, 1);
    UnbindComputeSlots(ctx);

    ctx->CopyResource(m_depthCapStaging[m_writeDepthCapIdx].Get(), m_depthCapTex.Get());
    m_depthCapPending[m_writeDepthCapIdx] = true;
    m_readDepthCapIdx = m_writeDepthCapIdx;
    m_writeDepthCapIdx = (m_writeDepthCapIdx + 1) % 2;
}

void ReprojectionPipeline::TrySubmitDepthFrameNonBlocking(ID3D11DeviceContext* ctx, DepthEstimator& depthEstimator) {
    if (!ctx || !depthEstimator.IsReady()) return;
    for (int offset = 0; offset < 2; ++offset) {
        const int idx = (m_readDepthCapIdx + offset) % 2;
        if (!m_depthCapPending[idx]) continue;

        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT hr = ctx->Map(m_depthCapStaging[idx].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) continue;
        if (SUCCEEDED(hr)) {
            depthEstimator.SubmitFrameNonBlocking(
                static_cast<const uint8_t*>(mapped.pData),
                kDepthInW,
                kDepthInH,
                mapped.RowPitch);
            ctx->Unmap(m_depthCapStaging[idx].Get(), 0);
        }
        m_depthCapPending[idx] = false;
        break;
    }
}

bool ReprojectionPipeline::UploadDepthMapR16F(ID3D11DeviceContext* ctx, const uint16_t* dataR16F, uint32_t w, uint32_t h) {
    if (!ctx || !m_device || !dataR16F || w == 0 || h == 0) return false;
    if (m_depthTexW != w || m_depthTexH != h || !m_depthTex) {
        m_depthTex.Reset();
        m_depthTexSRV.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m_depthTex))) return false;
        if (FAILED(m_device->CreateShaderResourceView(m_depthTex.Get(), nullptr, &m_depthTexSRV))) return false;
        m_depthTexW = w;
        m_depthTexH = h;
    }
    ctx->UpdateSubresource(m_depthTex.Get(), 0, nullptr, dataR16F, w * sizeof(uint16_t), 0);
    m_depthValid = true;
    ++m_depthSeq;
    return true;
}

bool ReprojectionPipeline::UploadDepthMapFloatForTest(ID3D11DeviceContext* ctx, const float* dataFloat, uint32_t w, uint32_t h) {
    if (!dataFloat || w == 0 || h == 0) return false;
    std::vector<uint16_t> r16(static_cast<size_t>(w) * h);
    for (size_t i = 0; i < r16.size(); ++i) {
        r16[i] = DepthEstimator::FloatToHalf(dataFloat[i]);
    }
    return UploadDepthMapR16F(ctx, r16.data(), w, h);
}

void ReprojectionPipeline::ClearDepthState() {
    m_depthTex.Reset();
    m_depthTexSRV.Reset();
    m_depthTexW = 0;
    m_depthTexH = 0;
    m_depthValid = false;
    ++m_depthSeq;
}

void ReprojectionPipeline::NotifyHistoryStepTranslation(const Translation3D& frameT, float medFlowUvX, float medFlowUvY) {
    m_lwGamePos.tx += frameT.tx;
    m_lwGamePos.ty += frameT.ty;
    m_lwGamePos.tz += frameT.tz;
    for (auto& s : m_ringSlots) {
        if (s.valid) {
            s.cumTxFromCurr += frameT.tx;
            s.cumTyFromCurr += frameT.ty;
            s.cumTzFromCurr += frameT.tz;
            s.cumFlowUvX += medFlowUvX;
            s.cumFlowUvY += medFlowUvY;
        }
    }
}

void ReprojectionPipeline::RenderReprojected(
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
    GpuProfiler* profiler,
    Translation3D predT,
    float extrapFactor,
    bool wasdActive) {

    if (!ctx || !targetRtv || outW == 0 || outH == 0) return;

    if (!m_hasCurrFrame) {
        const float clearCol[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        ctx->ClearRenderTargetView(targetRtv, clearCol);
        return;
    }

    const auto& sh = m_shaderMgr.Shaders();
    if (!sh.vsFullscreen || !sh.psReproject) return;

    const bool wantsLatewarp = (cfg.motionMode == MotionReprojectionMode::NvidiaLatewarp) &&
                             (cfg.warpMode != WarpMode::Off) &&
                             (cfg.debugView == DebugViewMode::FinalOutput ||
                              cfg.debugView == DebugViewMode::ABSplitScreen);

    bool latewarpUsed = false;
    if (wantsLatewarp && sh.csPrepareLatewarpInputs) {
        if (!m_latewarp.IsReady() && m_latewarp.IsDllPresent() && m_latewarp.StatusText().find("standby") != std::string::npos) {
            m_latewarp.Initialize(m_device);
        }
    }
    if (wantsLatewarp && sh.csPrepareLatewarpInputs && m_latewarp.IsReady() && m_latewarp.EnsureResources(outW, outH)) {
        const float uvMinArr[2] = { uvBounds.uMin, uvBounds.vMin };
        const float uvMaxArr[2] = { uvBounds.uMax, uvBounds.vMax };
        bool ranThisCall = false;
        if (m_latewarp.Evaluate(
                ctx,
                sh.csPrepareLatewarpInputs.Get(),
                m_cbLatewarpPrep.Get(),
                m_linearClampSampler.Get(),
                m_frameCurrSRV.Get(),
                m_hudMaskFinalSRV.Get(),
                m_depthTexSRV.Get(),
                uvMinArr,
                uvMaxArr,
                m_depthValid,
                cfg.hudMaskEnabled,
                cfg.hudMaskThreshold,
                m_newFramePendingForLatewarp,
                m_depthSeq,
                m_lwGameYawRad,
                m_lwGamePitchRad,
                m_lwGamePos,
                deltaYawRad,
                deltaPitchRad,
                predT,
                cfg.horizontalFovDeg,
                ranThisCall) &&
            ranThisCall &&
            m_latewarp.OutputSRV() != nullptr) {
            m_newFramePendingForLatewarp = false;
            latewarpUsed = true;
            if (profiler) {
                profiler->SetLatewarpMs(m_latewarp.LastGpuMs());
            }
        }
    } else if (profiler) {
        profiler->SetLatewarpMs(0.0f);
    }

    if (profiler) profiler->BeginPass(ctx, GpuProfiler::Pass::Reproject);

    const bool usePullPush = !latewarpUsed &&
                             (cfg.edgeFillMode == EdgeFillMode::PullPushInpaint) &&
                             (cfg.debugView == DebugViewMode::FinalOutput ||
                              cfg.debugView == DebugViewMode::ABSplitScreen) &&
                             sh.psCompositeFinal && sh.csPullDown && sh.csPushUp &&
                             EnsureOutputResources(outW, outH);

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
    cb.frameSize[0] = static_cast<float>((std::max)(1u, m_frameW));
    cb.frameSize[1] = static_cast<float>((std::max)(1u, m_frameH));
    cb.samplingMode = static_cast<int32_t>(cfg.samplingMode);
    cb.residualStrafeUV[0] = residualStrafeUvX;
    cb.residualStrafeUV[1] = residualStrafeUvY;
    cb.pullPushPass = usePullPush ? 1 : 0;

    cb.motionMode = static_cast<int32_t>(
        (cfg.motionMode == MotionReprojectionMode::NvidiaLatewarp && !latewarpUsed)
            ? MotionReprojectionMode::Async25DDepth
            : cfg.motionMode);
    cb.extrapFactor = extrapFactor;
    cb.disocclusionThresh = cfg.disocclusionThreshold;
    cb.depthValid = m_depthValid ? 1 : 0;
    cb.predT[0] = predT.tx;
    cb.predT[1] = predT.ty;
    cb.predT[2] = predT.tz;
    cb.latewarpActive = latewarpUsed ? 1 : 0;

    // WASD-adaptive History TTL: in Pure 3DoF mode during WASD movement, trim TTL to 65 ms so stale frames do not ghost pillars
    const float effectiveTtlMs = (cfg.motionMode == MotionReprojectionMode::Pure3DoF && wasdActive)
        ? (std::min)(cfg.historyTtlMs, 65.0f)
        : cfg.historyTtlMs;

    // Populate 6 History Ring slots ordered newest -> oldest, filtering by TTL
    int slotOutIdx = 0;
    for (uint32_t age = 1; age <= kHistoryRingSize; ++age) {
        const uint32_t ringIdx = (m_ringWriteIdx + kHistoryRingSize - age) % kHistoryRingSize;
        const auto& meta = m_ringSlots[ringIdx];
        const double ageMs = (meta.captureQpc > 0 && nowQpc > meta.captureQpc)
            ? QpcToMs(nowQpc - meta.captureQpc)
            : 0.0;
        const bool alive = meta.valid && (ageMs <= static_cast<double>(effectiveTtlMs));
        cb.historySlots[slotOutIdx][0] = meta.cumYawFromCurr;
        cb.historySlots[slotOutIdx][1] = meta.cumPitchFromCurr;
        cb.historySlots[slotOutIdx][2] = static_cast<float>(ringIdx);
        cb.historySlots[slotOutIdx][3] = alive ? 1.0f : 0.0f;

        cb.historyTrans[slotOutIdx][0] = meta.cumTxFromCurr;
        cb.historyTrans[slotOutIdx][1] = meta.cumTyFromCurr;
        cb.historyTrans[slotOutIdx][2] = meta.cumTzFromCurr;
        cb.historyTrans[slotOutIdx][3] = meta.cumFlowUvX;
        cb.historyExtra[slotOutIdx][0] = meta.cumFlowUvY;
        ++slotOutIdx;
    }
    cb.historySlotCount = slotOutIdx;
    UploadCB(ctx, m_cbReproject.Get(), cb);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(outW);
    vp.Height = static_cast<float>(outH);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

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
        m_historyRingSRV.Get(),
        m_flowSRV.Get(),
        nullptr,
        nullptr,
        m_denseFlowFilteredSRV.Get(),
        m_depthTexSRV.Get(),
        latewarpUsed ? m_latewarp.OutputSRV() : nullptr
    };

    ctx->VSSetShader(sh.vsFullscreen.Get(), nullptr, 0);
    ctx->PSSetShader(sh.psReproject.Get(), nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, cbs);
    ctx->PSSetSamplers(0, 1, samps);
    ctx->PSSetShaderResources(0, 9, srvs);

    if (!usePullPush) {
        ctx->OMSetRenderTargets(1, &targetRtv, nullptr);
        ctx->Draw(3, 0);
        UnbindPixelSrvs(ctx);
        if (profiler) profiler->EndPass(ctx, GpuProfiler::Pass::Reproject);
        return;
    }

    // Stage 1: Render warped background + hole validity mask into m_warpedSceneRTV
    ID3D11RenderTargetView* warpedRtv = m_warpedSceneRTV.Get();
    ctx->OMSetRenderTargets(1, &warpedRtv, nullptr);
    ctx->Draw(3, 0);
    UnbindPixelSrvs(ctx);
    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
    if (profiler) profiler->EndPass(ctx, GpuProfiler::Pass::Reproject);

    // Stage 2: 5-Level Pull-Push Inpainting Pyramid on holes (a == 0)
    if (profiler) profiler->BeginPass(ctx, GpuProfiler::Pass::InpaintPullPush);
    {
        ID3D11Buffer* cbInps[] = { m_cbInpaint.Get() };
        ctx->CSSetConstantBuffers(0, 1, cbInps);
        ctx->CSSetSamplers(0, 1, samps);

        // Pull Down: WarpedScene -> Pull[0] -> Pull[1] -> Pull[2] -> Pull[3] -> Pull[4]
        ctx->CSSetShader(sh.csPullDown.Get(), nullptr, 0);
        for (uint32_t lvl = 0; lvl < kInpaintLevels; ++lvl) {
            CBInpaint cbi{};
            cbi.dstSize[0] = m_mipW[lvl];
            cbi.dstSize[1] = m_mipH[lvl];
            cbi.srcSize[0] = (lvl == 0) ? m_outW : m_mipW[lvl - 1];
            cbi.srcSize[1] = (lvl == 0) ? m_outH : m_mipH[lvl - 1];
            UploadCB(ctx, m_cbInpaint.Get(), cbi);

            ID3D11ShaderResourceView* pullSrc[] = { (lvl == 0) ? m_warpedSceneSRV.Get() : m_inpaintPullSRV[lvl - 1].Get() };
            ID3D11UnorderedAccessView* pullDst[] = { m_inpaintPullUAV[lvl].Get() };
            ctx->CSSetShaderResources(0, 1, pullSrc);
            ctx->CSSetUnorderedAccessViews(0, 1, pullDst, nullptr);
            ctx->Dispatch((m_mipW[lvl] + 7) / 8, (m_mipH[lvl] + 7) / 8, 1);
            UnbindComputeSlots(ctx);
        }

        // Push Up: Pull[4]+Pull[3] -> Push[3], ..., Push[1]+Pull[0] -> Push[0]
        ctx->CSSetShader(sh.csPushUp.Get(), nullptr, 0);
        for (int lvl = static_cast<int>(kInpaintLevels) - 2; lvl >= 0; --lvl) {
            CBInpaint cbi{};
            cbi.dstSize[0] = m_mipW[lvl];
            cbi.dstSize[1] = m_mipH[lvl];
            cbi.srcSize[0] = m_mipW[lvl + 1];
            cbi.srcSize[1] = m_mipH[lvl + 1];
            UploadCB(ctx, m_cbInpaint.Get(), cbi);

            ID3D11ShaderResourceView* coarseSrv = (lvl == static_cast<int>(kInpaintLevels) - 2)
                ? m_inpaintPullSRV[lvl + 1].Get()
                : m_inpaintPushSRV[lvl + 1].Get();
            ID3D11ShaderResourceView* pushSrc[] = { coarseSrv, m_inpaintPullSRV[lvl].Get() };
            ID3D11UnorderedAccessView* pushDst[] = { m_inpaintPushUAV[lvl].Get() };
            ctx->CSSetShaderResources(0, 2, pushSrc);
            ctx->CSSetUnorderedAccessViews(0, 1, pushDst, nullptr);
            ctx->Dispatch((m_mipW[lvl] + 7) / 8, (m_mipH[lvl] + 7) / 8, 1);
            UnbindComputeSlots(ctx);
        }
    }
    if (profiler) profiler->EndPass(ctx, GpuProfiler::Pass::InpaintPullPush);

    // Stage 3: Final Composite to SwapChain Backbuffer (holes filled by Push[0], crisp HUD + A/B + crosshair)
    ctx->OMSetRenderTargets(1, &targetRtv, nullptr);
    ctx->PSSetShader(sh.psCompositeFinal.Get(), nullptr, 0);
    ID3D11ShaderResourceView* finalSrvs[] = {
        m_frameCurrSRV.Get(),
        m_hudMaskFinalSRV.Get(),
        nullptr,
        nullptr,
        m_warpedSceneSRV.Get(),
        m_inpaintPushSRV[0].Get()
    };
    ctx->PSSetShaderResources(0, 6, finalSrvs);
    ctx->Draw(3, 0);
    UnbindPixelSrvs(ctx);
}

} // namespace asyncwarp
