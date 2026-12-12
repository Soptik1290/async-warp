#include "overlay/OverlayWindow.h"
#include "core/Logger.h"

#include <algorithm>

namespace asyncwarp {

namespace {
constexpr wchar_t kOverlayClassName[] = L"AsyncWarp_OverlayWindow";
} // namespace

OverlayWindow::~OverlayWindow() {
    Destroy();
}

bool OverlayWindow::Create(
    ID3D11Device* device,
    IDXGIFactory2* factory,
    bool tearingSupported,
    const RECT& initialRect) {

    Destroy();
    if (!device || !factory) return false;

    m_device = device;
    m_tearingSupported = tearingSupported;
    m_rect = initialRect;
    m_width = static_cast<uint32_t>((std::max)(1L, initialRect.right - initialRect.left));
    m_height = static_cast<uint32_t>((std::max)(1L, initialRect.bottom - initialRect.top));

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &OverlayWindow::WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kOverlayClassName;
    RegisterClassExW(&wc);

    // WS_EX_LAYERED + WS_EX_TRANSPARENT is required on Windows for cross-process click-through.
    // Using SetLayeredWindowAttributes(..., 255, LWA_ALPHA) keeps the overlay 100% opaque while
    // preserving Flip-Model presentation and WDA_EXCLUDEFROMCAPTURE.
    const DWORD exStyle = WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    const DWORD style = WS_POPUP;

    m_hwnd = CreateWindowExW(
        exStyle,
        kOverlayClassName,
        L"AsyncWarp Overlay",
        style,
        m_rect.left,
        m_rect.top,
        static_cast<int>(m_width),
        static_cast<int>(m_height),
        nullptr,
        nullptr,
        hInst,
        this
    );

    if (!m_hwnd) {
        AW_LOG_ERROR("OverlayWindow: CreateWindowExW failed (%lu)", GetLastError());
        Destroy();
        return false;
    }

    if (!SetLayeredWindowAttributes(m_hwnd, 0, 255, LWA_ALPHA)) {
        AW_LOG_WARN("SetLayeredWindowAttributes(LWA_ALPHA, 255) failed (%lu)", GetLastError());
    }

    // Prevent capture feedback loop: WGC captures underlying game without seeing overlay
    if (!SetWindowDisplayAffinity(m_hwnd, WDA_EXCLUDEFROMCAPTURE)) {
        AW_LOG_WARN("SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) failed (%lu)", GetLastError());
    }

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = m_width;
    scDesc.Height = m_height;
    scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scDesc.Stereo = FALSE;
    scDesc.SampleDesc.Count = 1;
    scDesc.SampleDesc.Quality = 0;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2;
    scDesc.Scaling = DXGI_SCALING_STRETCH;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    scDesc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                   (m_tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);

    Microsoft::WRL::ComPtr<IDXGISwapChain1> sc1;
    HRESULT hr = factory->CreateSwapChainForHwnd(
        m_device.Get(),
        m_hwnd,
        &scDesc,
        nullptr,
        nullptr,
        &sc1);

    if (FAILED(hr) && m_tearingSupported) {
        AW_LOG_WARN("OverlayWindow: CreateSwapChainForHwnd with ALLOW_TEARING failed (0x%08X); falling back without tearing", hr);
        m_tearingSupported = false;
        scDesc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        hr = factory->CreateSwapChainForHwnd(
            m_device.Get(),
            m_hwnd,
            &scDesc,
            nullptr,
            nullptr,
            &sc1);
    }

    if (FAILED(hr)) {
        AW_LOG_ERROR("OverlayWindow: CreateSwapChainForHwnd failed (0x%08X)", hr);
        Destroy();
        return false;
    }

    factory->MakeWindowAssociation(m_hwnd, DXGI_MWA_NO_ALT_ENTER);

    hr = sc1.As(&m_swapChain);
    if (FAILED(hr)) {
        AW_LOG_ERROR("OverlayWindow: QueryInterface IDXGISwapChain2 failed (0x%08X)", hr);
        Destroy();
        return false;
    }

    m_swapChain->SetMaximumFrameLatency(1);
    m_waitableObj = m_swapChain->GetFrameLatencyWaitableObject();

    if (!CreateRenderTarget()) {
        Destroy();
        return false;
    }

    ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(m_hwnd, HWND_TOPMOST, m_rect.left, m_rect.top,
                 static_cast<int>(m_width), static_cast<int>(m_height),
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);

    AW_LOG_INFO("OverlayWindow created (%ux%u, tearing=%s)", m_width, m_height,
                m_tearingSupported ? "yes" : "no");
    return true;
}

void OverlayWindow::Destroy() {
    m_rtv.Reset();
    m_backBuffer.Reset();
    if (m_waitableObj) {
        CloseHandle(m_waitableObj);
        m_waitableObj = nullptr;
    }
    m_swapChain.Reset();
    m_device.Reset();
    if (m_hwnd) {
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
    m_width = 0;
    m_height = 0;
}

bool OverlayWindow::UpdateBounds(const RECT& targetRect) {
    if (!m_hwnd || !m_swapChain) return false;

    const uint32_t newW = static_cast<uint32_t>((std::max)(1L, targetRect.right - targetRect.left));
    const uint32_t newH = static_cast<uint32_t>((std::max)(1L, targetRect.bottom - targetRect.top));

    if (targetRect.left != m_rect.left || targetRect.top != m_rect.top ||
        newW != m_width || newH != m_height) {
        m_rect = targetRect;
        SetWindowPos(
            m_hwnd,
            nullptr,
            targetRect.left,
            targetRect.top,
            static_cast<int>(newW),
            static_cast<int>(newH),
            SWP_NOACTIVATE | SWP_NOZORDER);

        if (newW != m_width || newH != m_height) {
            return ResizeSwapChain(newW, newH);
        }
    }
    return true;
}

bool OverlayWindow::ResizeSwapChain(uint32_t newW, uint32_t newH) {
    if (!m_swapChain) return false;
    m_rtv.Reset();
    m_backBuffer.Reset();

    const UINT flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                       (m_tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    HRESULT hr = m_swapChain->ResizeBuffers(2, newW, newH, DXGI_FORMAT_B8G8R8A8_UNORM, flags);
    if (FAILED(hr)) {
        AW_LOG_ERROR("OverlayWindow: ResizeBuffers(%u, %u) failed (0x%08X)", newW, newH, hr);
        return false;
    }

    m_width = newW;
    m_height = newH;
    return CreateRenderTarget();
}

bool OverlayWindow::CreateRenderTarget() {
    m_backBuffer.Reset();
    HRESULT hr = m_swapChain->GetBuffer(0, IID_PPV_ARGS(&m_backBuffer));
    if (FAILED(hr)) {
        AW_LOG_ERROR("OverlayWindow: GetBuffer(0) failed (0x%08X)", hr);
        return false;
    }
    hr = m_device->CreateRenderTargetView(m_backBuffer.Get(), nullptr, &m_rtv);
    if (FAILED(hr)) {
        AW_LOG_ERROR("OverlayWindow: CreateRenderTargetView failed (0x%08X)", hr);
        m_backBuffer.Reset();
        return false;
    }
    return true;
}

bool OverlayWindow::WaitForNextFrame(uint32_t timeoutMs) {
    // Pump any window messages on this thread without blocking
    MSG msg{};
    while (PeekMessageW(&msg, m_hwnd, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (!m_waitableObj) return true;

    DWORD res = MsgWaitForMultipleObjectsEx(
        1,
        &m_waitableObj,
        timeoutMs,
        QS_ALLINPUT,
        MWMO_INPUTAVAILABLE);

    while (PeekMessageW(&msg, m_hwnd, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    return (res == WAIT_OBJECT_0 || res == WAIT_TIMEOUT);
}

bool OverlayWindow::Present(bool allowTearing) {
    if (!m_swapChain) return false;

    HRESULT hr = S_OK;
    if (allowTearing && m_tearingSupported) {
        hr = m_swapChain->Present(0, DXGI_PRESENT_ALLOW_TEARING);
        if (FAILED(hr) && hr != DXGI_ERROR_DEVICE_REMOVED && hr != DXGI_ERROR_DEVICE_RESET) {
            AW_LOG_WARN("OverlayWindow: Present(ALLOW_TEARING) failed (0x%08X); falling back to VSync", hr);
            m_tearingSupported = false;
            hr = m_swapChain->Present(1, 0);
        }
    } else {
        hr = m_swapChain->Present(1, 0);
    }

    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        AW_LOG_ERROR("OverlayWindow: Present device lost (0x%08X)", hr);
        return false;
    }
    return SUCCEEDED(hr);
}

LRESULT CALLBACK OverlayWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATEANDEAT;
    case WM_ERASEBKGND:
        return 1;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

} // namespace asyncwarp
