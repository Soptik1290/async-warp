#include "capture/WgcCapture.h"
#include "core/Logger.h"
#include "core/Timer.h"
#include "core/WindowEnumerator.h"

#include <dwmapi.h>

// Include order is strict for C++/WinRT + D3D11/WGC interop
#include <Unknwn.h>
#include <inspectable.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <windows.graphics.directx.direct3d11.interop.h>
#include <Windows.Graphics.Capture.Interop.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <algorithm>
#include <atomic>
#include <mutex>

namespace asyncwarp {

using Microsoft::WRL::ComPtr;
namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;
namespace wgdd = winrt::Windows::Graphics::DirectX::Direct3D11;

struct WgcCapture::Impl {
    wgdd::IDirect3DDevice winrtDevice{ nullptr };
    wgc::GraphicsCaptureItem item{ nullptr };
    wgc::Direct3D11CaptureFramePool framePool{ nullptr };
    wgc::GraphicsCaptureSession session{ nullptr };
    winrt::event_token frameArrivedToken{};
    winrt::event_token closedToken{};

    std::mutex pendingMutex;
    wgc::Direct3D11CaptureFrame pendingFrame{ nullptr };
    int64_t pendingArrivalQpc = 0;
    int64_t pendingSysRel100ns = 0;

    HWND targetHwnd = nullptr;
    winrt::Windows::Graphics::SizeInt32 lastPoolSize{ 0, 0 };
    std::atomic<bool> active{ false };
    std::atomic<bool> targetClosed{ false };

    void OnFrameArrived(wgc::Direct3D11CaptureFramePool const& sender,
                        winrt::Windows::Foundation::IInspectable const&) {
        auto frame = sender.TryGetNextFrame();
        if (!frame) return;

        const int64_t nowQpc = QpcNow();
        int64_t sysRel100ns = 0;
        try {
            sysRel100ns = frame.SystemRelativeTime().count();
        } catch (...) {
            sysRel100ns = 0;
        }

        wgc::Direct3D11CaptureFrame stale{ nullptr };
        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            stale = std::move(pendingFrame);
            pendingFrame = std::move(frame);
            pendingArrivalQpc = nowQpc;
            pendingSysRel100ns = sysRel100ns;
        }
        if (stale) {
            stale.Close();
        }
    }

    void OnItemClosed(wgc::GraphicsCaptureItem const&,
                      winrt::Windows::Foundation::IInspectable const&) {
        targetClosed.store(true);
    }
};

WgcCapture::WgcCapture()
    : m_impl(std::make_unique<Impl>()) {
}

WgcCapture::~WgcCapture() {
    Stop();
}

bool WgcCapture::Start(ID3D11Device* device, HWND targetHwnd) {
    Stop();
    if (!device || !targetHwnd || !IsWindow(targetHwnd)) {
        AW_LOG_ERROR("WgcCapture::Start: invalid device or HWND");
        return false;
    }

    try {
        if (!wgc::GraphicsCaptureSession::IsSupported()) {
            AW_LOG_ERROR("Windows.Graphics.Capture is not supported on this OS.");
            return false;
        }

        ComPtr<IDXGIDevice> dxgiDevice;
        HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
        if (FAILED(hr)) {
            AW_LOG_ERROR("WgcCapture: QI IDXGIDevice failed (0x%08X)", hr);
            return false;
        }

        ComPtr<IInspectable> inspectableDevice;
        hr = CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), &inspectableDevice);
        if (FAILED(hr)) {
            AW_LOG_ERROR("WgcCapture: CreateDirect3D11DeviceFromDXGIDevice failed (0x%08X)", hr);
            return false;
        }
        winrt::Windows::Foundation::IInspectable insp{ nullptr };
        winrt::attach_abi(insp, inspectableDevice.Detach());
        m_impl->winrtDevice = insp.as<wgdd::IDirect3DDevice>();

        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        wgc::GraphicsCaptureItem item{ nullptr };
        hr = interop->CreateForWindow(
            targetHwnd,
            winrt::guid_of<wgc::IGraphicsCaptureItem>(),
            winrt::put_abi(item));
        if (FAILED(hr) || !item) {
            AW_LOG_ERROR("WgcCapture: CreateForWindow failed (0x%08X)", hr);
            Stop();
            return false;
        }

        auto size = item.Size();
        if (size.Width <= 0 || size.Height <= 0) {
            AW_LOG_ERROR("WgcCapture: target window has zero capture size (%dx%d); ensure target is visible on the active DWM desktop",
                         size.Width, size.Height);
            Stop();
            return false;
        }

        m_impl->targetHwnd = targetHwnd;
        m_impl->item = std::move(item);
        m_impl->lastPoolSize = size;
        m_impl->targetClosed.store(false);

        m_impl->closedToken = m_impl->item.Closed({ m_impl.get(), &Impl::OnItemClosed });

        m_impl->framePool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            m_impl->winrtDevice,
            wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            3,
            size);

        m_impl->frameArrivedToken = m_impl->framePool.FrameArrived({ m_impl.get(), &Impl::OnFrameArrived });
        m_impl->session = m_impl->framePool.CreateCaptureSession(m_impl->item);

        try {
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled")) {
                m_impl->session.IsCursorCaptureEnabled(false);
            }
        } catch (...) {
        }

        try {
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired")) {
                m_impl->session.IsBorderRequired(false);
            }
        } catch (...) {
        }

        m_impl->session.StartCapture();
        m_impl->active.store(true);
        AW_LOG_INFO("WGC capture started (%dx%d)", size.Width, size.Height);
        return true;
    } catch (const winrt::hresult_error& ex) {
        AW_LOG_ERROR("WgcCapture::Start WinRT error 0x%08X", static_cast<unsigned>(ex.code()));
        Stop();
        return false;
    } catch (...) {
        AW_LOG_ERROR("WgcCapture::Start unknown exception");
        Stop();
        return false;
    }
}

void WgcCapture::Stop() {
    m_impl->active.store(false);

    {
        std::lock_guard<std::mutex> lock(m_impl->pendingMutex);
        if (m_impl->pendingFrame) {
            try { m_impl->pendingFrame.Close(); } catch (...) {}
            m_impl->pendingFrame = nullptr;
        }
        m_impl->pendingArrivalQpc = 0;
        m_impl->pendingSysRel100ns = 0;
    }

    if (m_impl->framePool && m_impl->frameArrivedToken.value != 0) {
        try { m_impl->framePool.FrameArrived(m_impl->frameArrivedToken); } catch (...) {}
        m_impl->frameArrivedToken = {};
    }
    if (m_impl->item && m_impl->closedToken.value != 0) {
        try { m_impl->item.Closed(m_impl->closedToken); } catch (...) {}
        m_impl->closedToken = {};
    }

    if (m_impl->session) {
        try { m_impl->session.Close(); } catch (...) {}
        m_impl->session = nullptr;
    }
    if (m_impl->framePool) {
        try { m_impl->framePool.Close(); } catch (...) {}
        m_impl->framePool = nullptr;
    }
    m_impl->item = nullptr;
    m_impl->winrtDevice = nullptr;
    m_impl->targetHwnd = nullptr;
    m_impl->lastPoolSize = { 0, 0 };
}

bool WgcCapture::IsActive() const noexcept {
    return m_impl->active.load();
}

bool WgcCapture::IsTargetClosed() const noexcept {
    return m_impl->targetClosed.load();
}

bool WgcCapture::TryAcquireLatestFrame(
    ID3D11Device* device,
    ID3D11DeviceContext* ctx,
    ID3D11Texture2D** inOutDestTex,
    CapturedFrameInfo& outInfo) {

    if (!m_impl->active.load() || !device || !ctx || !inOutDestTex) {
        return false;
    }

    wgc::Direct3D11CaptureFrame frame{ nullptr };
    int64_t arrivalQpc = 0;
    int64_t sysRel100ns = 0;
    {
        std::lock_guard<std::mutex> lock(m_impl->pendingMutex);
        if (!m_impl->pendingFrame) {
            return false;
        }
        frame = std::move(m_impl->pendingFrame);
        arrivalQpc = m_impl->pendingArrivalQpc;
        sysRel100ns = m_impl->pendingSysRel100ns;
    }

    bool copied = false;
    try {
        auto contentSize = frame.ContentSize();
        if (contentSize.Width > 0 && contentSize.Height > 0) {
            if (contentSize.Width != m_impl->lastPoolSize.Width ||
                contentSize.Height != m_impl->lastPoolSize.Height) {
                m_impl->lastPoolSize = contentSize;
                m_impl->framePool.Recreate(
                    m_impl->winrtDevice,
                    wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                    3,
                    contentSize);
            }

            auto surface = frame.Surface();
            auto dxgiAccess = surface.as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            ComPtr<ID3D11Texture2D> srcTex;
            if (SUCCEEDED(dxgiAccess->GetInterface(IID_PPV_ARGS(&srcTex))) && srcTex) {
                D3D11_TEXTURE2D_DESC srcDesc{};
                srcTex->GetDesc(&srcDesc);

                const uint32_t rawW = (std::min)(srcDesc.Width, static_cast<uint32_t>(contentSize.Width));
                const uint32_t rawH = (std::min)(srcDesc.Height, static_cast<uint32_t>(contentSize.Height));

                uint32_t cropLeft = 0;
                uint32_t cropTop = 0;
                uint32_t copyW = rawW;
                uint32_t copyH = rawH;

                if (rawW > 0 && rawH > 0 && m_impl->targetHwnd && IsWindow(m_impl->targetHwnd)) {
                    RECT clientScreen{};
                    RECT winRect{};
                    RECT extRect{};
                    const bool hasClient = WindowEnumerator::GetWindowClientRectOnScreen(m_impl->targetHwnd, clientScreen);
                    const bool hasWin = (GetWindowRect(m_impl->targetHwnd, &winRect) != FALSE);
                    const bool hasExt = SUCCEEDED(DwmGetWindowAttribute(
                        m_impl->targetHwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &extRect, sizeof(extRect)));

                    if (hasClient && (hasExt || hasWin)) {
                        RECT originRect = hasExt ? extRect : winRect;
                        if (hasExt && hasWin) {
                            const int extW = extRect.right - extRect.left;
                            const int extH = extRect.bottom - extRect.top;
                            const int winW = winRect.right - winRect.left;
                            const int winH = winRect.bottom - winRect.top;
                            const int errExt = std::abs(extW - static_cast<int>(rawW)) + std::abs(extH - static_cast<int>(rawH));
                            const int errWin = std::abs(winW - static_cast<int>(rawW)) + std::abs(winH - static_cast<int>(rawH));
                            if (errWin < errExt) {
                                originRect = winRect;
                            }
                        }

                        const int offL = static_cast<int>(clientScreen.left - originRect.left);
                        const int offT = static_cast<int>(clientScreen.top - originRect.top);
                        const int cliW = static_cast<int>(clientScreen.right - clientScreen.left);
                        const int cliH = static_cast<int>(clientScreen.bottom - clientScreen.top);

                        if (offL >= 0 && offT >= 0 &&
                            offL < static_cast<int>(rawW) && offT < static_cast<int>(rawH) &&
                            cliW > 16 && cliH > 16) {
                            cropLeft = static_cast<uint32_t>(offL);
                            cropTop = static_cast<uint32_t>(offT);
                            copyW = (std::min)(static_cast<uint32_t>(cliW), rawW - cropLeft);
                            copyH = (std::min)(static_cast<uint32_t>(cliH), rawH - cropTop);
                        }
                    }
                }

                if (copyW > 0 && copyH > 0) {
                    bool needCreate = (*inOutDestTex == nullptr);
                    if (!needCreate) {
                        D3D11_TEXTURE2D_DESC dstDesc{};
                        (*inOutDestTex)->GetDesc(&dstDesc);
                        if (dstDesc.Width != copyW || dstDesc.Height != copyH ||
                            dstDesc.Format != srcDesc.Format) {
                            needCreate = true;
                        }
                    }

                    if (needCreate) {
                        if (*inOutDestTex) {
                            (*inOutDestTex)->Release();
                            *inOutDestTex = nullptr;
                        }
                        D3D11_TEXTURE2D_DESC newDesc{};
                        newDesc.Width = copyW;
                        newDesc.Height = copyH;
                        newDesc.MipLevels = 1;
                        newDesc.ArraySize = 1;
                        newDesc.Format = srcDesc.Format;
                        newDesc.SampleDesc.Count = 1;
                        newDesc.Usage = D3D11_USAGE_DEFAULT;
                        newDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                        if (FAILED(device->CreateTexture2D(&newDesc, nullptr, inOutDestTex))) {
                            *inOutDestTex = nullptr;
                        }
                    }

                    if (*inOutDestTex) {
                        D3D11_BOX box{};
                        box.left = cropLeft;
                        box.top = cropTop;
                        box.front = 0;
                        box.right = cropLeft + copyW;
                        box.bottom = cropTop + copyH;
                        box.back = 1;
                        ctx->CopySubresourceRegion(*inOutDestTex, 0, 0, 0, 0, srcTex.Get(), 0, &box);
                        outInfo.width = copyW;
                        outInfo.height = copyH;
                        outInfo.arrivalQpc = arrivalQpc;

                        int64_t sysQpc = arrivalQpc;
                        bool usedSysRel = false;
                        if (sysRel100ns > 0) {
                            const int64_t candidate = static_cast<int64_t>(
                                (static_cast<double>(sysRel100ns) / 10'000'000.0) * static_cast<double>(QpcFrequency()));
                            if (std::abs(QpcToMs(arrivalQpc - candidate)) < 250.0) {
                                sysQpc = candidate;
                                usedSysRel = true;
                            }
                        }
                        outInfo.systemRelativeQpc = sysQpc;
                        outInfo.usedSystemRelativeTime = usedSysRel;
                        copied = true;
                    }
                }
            }
        }
    } catch (const winrt::hresult_error& ex) {
        AW_LOG_WARN("WgcCapture frame acquire WinRT error 0x%08X", static_cast<unsigned>(ex.code()));
    } catch (...) {
        AW_LOG_WARN("WgcCapture frame acquire exception");
    }

    try { frame.Close(); } catch (...) {}
    return copied;
}

} // namespace asyncwarp
