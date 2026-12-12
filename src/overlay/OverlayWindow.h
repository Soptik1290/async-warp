#pragma once

#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <cstdint>

namespace asyncwarp {

class OverlayWindow {
public:
    OverlayWindow() = default;
    ~OverlayWindow();

    OverlayWindow(const OverlayWindow&) = delete;
    OverlayWindow& operator=(const OverlayWindow&) = delete;

    bool Create(
        ID3D11Device* device,
        IDXGIFactory2* factory,
        bool tearingSupported,
        const RECT& initialRect);

    void Destroy();

    // Repositions/resizes the overlay HWND and swapchain buffers if bounds changed
    bool UpdateBounds(const RECT& targetRect);

    // Waits on IDXGISwapChain2 frame latency waitable object while pumping overlay HWND messages
    bool WaitForNextFrame(uint32_t timeoutMs = 100);

    ID3D11RenderTargetView* GetBackBufferRTV() const noexcept { return m_rtv.Get(); }
    ID3D11Texture2D* GetBackBufferTexture() const noexcept { return m_backBuffer.Get(); }
    bool Present(bool allowTearing);

    HWND GetHwnd() const noexcept { return m_hwnd; }
    uint32_t Width() const noexcept { return m_width; }
    uint32_t Height() const noexcept { return m_height; }
    bool IsCreated() const noexcept { return m_hwnd != nullptr && m_swapChain != nullptr; }

private:
    bool CreateRenderTarget();
    bool ResizeSwapChain(uint32_t newW, uint32_t newH);
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    HWND m_hwnd = nullptr;
    RECT m_rect{};
    uint32_t m_width = 0;
    uint32_t m_height = 0;
    bool m_tearingSupported = false;

    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    Microsoft::WRL::ComPtr<IDXGISwapChain2> m_swapChain;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_backBuffer;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_rtv;
    HANDLE m_waitableObj = nullptr;
};

} // namespace asyncwarp
