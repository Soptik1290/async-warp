#pragma once

#include <d3d11.h>
#include <dxgi1_5.h>
#include <wrl/client.h>
#include <cstdint>
#include <string>
#include <vector>

namespace asyncwarp {

struct GpuAdapterInfo {
    uint32_t index = 0;
    std::string nameUtf8;
    uint64_t dedicatedVramMB = 0;
    LUID luid{};
    bool isSoftware = false;
};

class Dx11Device {
public:
    Dx11Device() = default;
    ~Dx11Device() { Shutdown(); }

    Dx11Device(const Dx11Device&) = delete;
    Dx11Device& operator=(const Dx11Device&) = delete;

    static std::vector<GpuAdapterInfo> EnumerateAdapters();

    bool Initialize(uint32_t adapterIndex);
    void Shutdown();

    ID3D11Device* Device() const noexcept { return m_device.Get(); }
    ID3D11DeviceContext* Context() const noexcept { return m_context.Get(); }
    IDXGIFactory2* Factory() const noexcept { return m_factory.Get(); }
    bool IsTearingSupported() const noexcept { return m_tearingSupported; }
    uint32_t AdapterIndex() const noexcept { return m_adapterIndex; }
    const std::string& AdapterName() const noexcept { return m_adapterName; }
    int GpuThreadPriority() const noexcept { return m_gpuPriority; }
    bool IsGpuPriorityElevated() const noexcept { return m_gpuPriority > 0; }

private:
    Microsoft::WRL::ComPtr<IDXGIFactory2> m_factory;
    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;
    bool m_tearingSupported = false;
    uint32_t m_adapterIndex = 0;
    std::string m_adapterName;
    int m_gpuPriority = 0;
};

} // namespace asyncwarp
