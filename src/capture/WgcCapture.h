#pragma once

#include <Windows.h>
#include <d3d11.h>
#include <cstdint>
#include <memory>

namespace asyncwarp {

struct CapturedFrameInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    int64_t arrivalQpc = 0;
    int64_t systemRelativeQpc = 0;
    bool usedSystemRelativeTime = false;
};

class WgcCapture {
public:
    WgcCapture();
    ~WgcCapture();

    WgcCapture(const WgcCapture&) = delete;
    WgcCapture& operator=(const WgcCapture&) = delete;

    bool Start(ID3D11Device* device, HWND targetHwnd);
    void Stop();

    bool IsActive() const noexcept;
    bool IsTargetClosed() const noexcept;

    // Copies the latest pending WGC frame into outTex (created/reallocated on device if size changes).
    // Returns true if a new frame was acquired.
    bool TryAcquireLatestFrame(
        ID3D11Device* device,
        ID3D11DeviceContext* ctx,
        ID3D11Texture2D** inOutDestTex,
        CapturedFrameInfo& outInfo);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace asyncwarp
