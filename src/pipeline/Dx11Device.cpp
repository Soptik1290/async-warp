#include "pipeline/Dx11Device.h"
#include "core/Logger.h"
#include "core/WindowEnumerator.h"

#include <algorithm>

namespace asyncwarp {

std::vector<GpuAdapterInfo> Dx11Device::EnumerateAdapters() {
    std::vector<GpuAdapterInfo> out;
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return out;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc))) {
            const bool isSw = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            if (!isSw) {
                GpuAdapterInfo info;
                info.index = static_cast<uint32_t>(out.size());
                info.nameUtf8 = WindowEnumerator::WideToUtf8(desc.Description);
                info.dedicatedVramMB = desc.DedicatedVideoMemory / (1024ULL * 1024ULL);
                info.luid = desc.AdapterLuid;
                info.isSoftware = false;
                out.push_back(std::move(info));
            }
        }
        adapter.Reset();
    }
    return out;
}

bool Dx11Device::Initialize(uint32_t adapterIndex) {
    Shutdown();

    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&m_factory));
    if (FAILED(hr)) {
        AW_LOG_ERROR("Dx11Device: CreateDXGIFactory1 failed (0x%08X)", hr);
        return false;
    }

    // Check tearing support on IDXGIFactory5
    Microsoft::WRL::ComPtr<IDXGIFactory5> factory5;
    if (SUCCEEDED(m_factory.As(&factory5))) {
        BOOL allowTearing = FALSE;
        if (SUCCEEDED(factory5->CheckFeatureSupport(
                DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing)))) {
            m_tearingSupported = (allowTearing == TRUE);
        }
    }

    // Collect hardware adapters
    std::vector<Microsoft::WRL::ComPtr<IDXGIAdapter1>> hwAdapters;
    std::vector<GpuAdapterInfo> hwInfos;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; m_factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            GpuAdapterInfo info;
            info.index = static_cast<uint32_t>(hwAdapters.size());
            info.nameUtf8 = WindowEnumerator::WideToUtf8(desc.Description);
            info.dedicatedVramMB = desc.DedicatedVideoMemory / (1024ULL * 1024ULL);
            info.luid = desc.AdapterLuid;
            hwAdapters.push_back(adapter);
            hwInfos.push_back(std::move(info));
        }
        adapter.Reset();
    }

    IDXGIAdapter* chosenAdapter = nullptr;
    D3D_DRIVER_TYPE driverType = D3D_DRIVER_TYPE_HARDWARE;
    if (!hwAdapters.empty()) {
        const uint32_t clamped = (std::min)(adapterIndex, static_cast<uint32_t>(hwAdapters.size() - 1));
        chosenAdapter = hwAdapters[clamped].Get();
        driverType = D3D_DRIVER_TYPE_UNKNOWN;
        m_adapterIndex = clamped;
        m_adapterName = hwInfos[clamped].nameUtf8;
    } else {
        m_adapterIndex = 0;
        m_adapterName = "Default Hardware Adapter";
    }

    // BGRA support is mandatory for Windows.Graphics.Capture interop
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#if defined(_DEBUG)
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0
    };
    D3D_FEATURE_LEVEL outLevel = D3D_FEATURE_LEVEL_11_0;

    hr = D3D11CreateDevice(
        chosenAdapter,
        driverType,
        nullptr,
        flags,
        levels,
        ARRAYSIZE(levels),
        D3D11_SDK_VERSION,
        &m_device,
        &outLevel,
        &m_context);

#if defined(_DEBUG)
    if (FAILED(hr)) {
        flags &= ~D3D11_CREATE_DEVICE_DEBUG;
        hr = D3D11CreateDevice(
            chosenAdapter, driverType, nullptr, flags,
            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
            &m_device, &outLevel, &m_context);
    }
#endif

    if (FAILED(hr) || !m_device || !m_context) {
        AW_LOG_ERROR("Dx11Device: D3D11CreateDevice failed (0x%08X)", hr);
        Shutdown();
        return false;
    }

    // Defensive multithread protection for WGC interop
    Microsoft::WRL::ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(m_device.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
    }

    // Request highest GPU scheduling priority (+7) when permitted
    m_gpuPriority = 0;
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
    if (SUCCEEDED(m_device.As(&dxgiDev))) {
        HRESULT prioHr = dxgiDev->SetGPUThreadPriority(7);
        if (SUCCEEDED(prioHr)) {
            INT readBack = 0;
            if (SUCCEEDED(dxgiDev->GetGPUThreadPriority(&readBack))) {
                m_gpuPriority = static_cast<int>(readBack);
            } else {
                m_gpuPriority = 7;
            }
            AW_LOG_INFO("GPU thread priority set to %d", m_gpuPriority);
        } else {
            AW_LOG_INFO("GPU thread priority +7 not granted (HRESULT 0x%08X); using default priority 0", prioHr);
        }
    }

    AW_LOG_INFO("D3D11 initialized on adapter [%u] %s (tearing=%s, gpuPrio=%d)",
                m_adapterIndex, m_adapterName.c_str(), m_tearingSupported ? "yes" : "no", m_gpuPriority);
    return true;
}

void Dx11Device::Shutdown() {
    m_context.Reset();
    m_device.Reset();
    m_factory.Reset();
    m_tearingSupported = false;
    m_gpuPriority = 0;
}

} // namespace asyncwarp
