#include "pipeline/GpuProfiler.h"

namespace asyncwarp {

bool GpuProfiler::Initialize(ID3D11Device* device) {
    Shutdown();
    if (!device) return false;

    D3D11_QUERY_DESC disjointDesc{};
    disjointDesc.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;

    D3D11_QUERY_DESC tsDesc{};
    tsDesc.Query = D3D11_QUERY_TIMESTAMP;

    for (auto& fq : m_ring) {
        if (FAILED(device->CreateQuery(&disjointDesc, &fq.disjoint))) {
            Shutdown();
            return false;
        }
        for (uint32_t i = 0; i < kPassCount; ++i) {
            if (FAILED(device->CreateQuery(&tsDesc, &fq.start[i])) ||
                FAILED(device->CreateQuery(&tsDesc, &fq.end[i]))) {
                Shutdown();
                return false;
            }
        }
    }
    return true;
}

void GpuProfiler::Shutdown() {
    for (auto& fq : m_ring) {
        fq.disjoint.Reset();
        for (uint32_t i = 0; i < kPassCount; ++i) {
            fq.start[i].Reset();
            fq.end[i].Reset();
            fq.used[i] = false;
        }
        fq.active = false;
    }
    m_writeIdx = 0;
    m_latest = GpuPassTimings{};
}

void GpuProfiler::BeginFrame(ID3D11DeviceContext* ctx) {
    if (!ctx) return;
    auto& fq = m_ring[m_writeIdx];
    fq.used.fill(false);
    fq.active = true;
    ctx->Begin(fq.disjoint.Get());
}

void GpuProfiler::BeginPass(ID3D11DeviceContext* ctx, Pass pass) {
    if (!ctx) return;
    auto& fq = m_ring[m_writeIdx];
    const uint32_t idx = static_cast<uint32_t>(pass);
    if (!fq.active || idx >= kPassCount) return;
    ctx->End(fq.start[idx].Get());
}

void GpuProfiler::EndPass(ID3D11DeviceContext* ctx, Pass pass) {
    if (!ctx) return;
    auto& fq = m_ring[m_writeIdx];
    const uint32_t idx = static_cast<uint32_t>(pass);
    if (!fq.active || idx >= kPassCount) return;
    ctx->End(fq.end[idx].Get());
    fq.used[idx] = true;
}

void GpuProfiler::EndFrame(ID3D11DeviceContext* ctx) {
    if (!ctx) return;
    auto& fq = m_ring[m_writeIdx];
    if (!fq.active) return;
    ctx->End(fq.disjoint.Get());
    m_writeIdx = (m_writeIdx + 1) % kRingSize;
}

void GpuProfiler::CollectAvailableResults(ID3D11DeviceContext* ctx) {
    if (!ctx) return;

    for (uint32_t offset = 1; offset < kRingSize; ++offset) {
        const uint32_t idx = (m_writeIdx + offset) % kRingSize;
        auto& fq = m_ring[idx];
        if (!fq.active) continue;

        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjointData{};
        HRESULT hr = ctx->GetData(fq.disjoint.Get(), &disjointData, sizeof(disjointData), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr != S_OK) continue;

        if (!disjointData.Disjoint && disjointData.Frequency > 0) {
            auto readMs = [&](uint32_t pIdx, float& outField) {
                if (!fq.used[pIdx]) {
                    return;
                }
                UINT64 t0 = 0, t1 = 0;
                if (ctx->GetData(fq.start[pIdx].Get(), &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                    ctx->GetData(fq.end[pIdx].Get(), &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                    t1 >= t0) {
                    outField = static_cast<float>(static_cast<double>(t1 - t0) * 1000.0 /
                                                  static_cast<double>(disjointData.Frequency));
                }
            };

            readMs(static_cast<uint32_t>(Pass::OpticalFlow), m_latest.opticalFlowMs);
            readMs(static_cast<uint32_t>(Pass::DenseResidualFlow), m_latest.denseFlowMs);
            readMs(static_cast<uint32_t>(Pass::HudMask), m_latest.hudMaskMs);
            readMs(static_cast<uint32_t>(Pass::HistoryCache), m_latest.historyCacheMs);
            readMs(static_cast<uint32_t>(Pass::InpaintPullPush), m_latest.inpaintPullPushMs);
            readMs(static_cast<uint32_t>(Pass::Reproject), m_latest.reprojectMs);
            m_latest.totalWarpPassMs = m_latest.reprojectMs + m_latest.inpaintPullPushMs + m_latest.latewarpMs;
        }
        fq.active = false;
    }
}

} // namespace asyncwarp
