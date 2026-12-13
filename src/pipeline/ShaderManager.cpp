#include "pipeline/ShaderManager.h"
#include "core/Logger.h"
#include "core/Timer.h"
#include "core/WindowEnumerator.h"

#include <d3dcompiler.h>
#include <Windows.h>
#include <algorithm>
#include <vector>

namespace asyncwarp {

namespace {

constexpr const wchar_t* kShaderFiles[] = {
    L"Reproject.hlsl",
    L"OpticalFlow.hlsl",
    L"DenseResidualFlow.hlsl",
    L"HudMask.hlsl",
    L"HistoryRing.hlsl",
    L"InpaintPullPush.hlsl",
    L"LatewarpInterop.hlsl"
};

bool CompileShaderBlob(
    const std::wstring& path,
    const char* entry,
    const char* target,
    Microsoft::WRL::ComPtr<ID3DBlob>& outBlob,
    std::string& outError) {

    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
#if defined(_DEBUG)
    flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif

    Microsoft::WRL::ComPtr<ID3DBlob> errBlob;
    HRESULT hr = D3DCompileFromFile(
        path.c_str(),
        nullptr,
        D3D_COMPILE_STANDARD_FILE_INCLUDE,
        entry,
        target,
        flags,
        0,
        &outBlob,
        &errBlob);

    if (FAILED(hr)) {
        std::string msg = "Compile failed for " + WindowEnumerator::WideToUtf8(path) + " [" + entry + "]: ";
        if (errBlob && errBlob->GetBufferSize() > 0) {
            msg.append(static_cast<const char*>(errBlob->GetBufferPointer()), errBlob->GetBufferSize());
        } else {
            char buf[64];
            snprintf(buf, sizeof(buf), "HRESULT 0x%08X", static_cast<unsigned>(hr));
            msg += buf;
        }
        outError = msg;
        return false;
    }
    return true;
}

uint64_t FileWriteTime64(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
        return 0;
    }
    ULARGE_INTEGER ui{};
    ui.LowPart = data.ftLastWriteTime.dwLowDateTime;
    ui.HighPart = data.ftLastWriteTime.dwHighDateTime;
    return ui.QuadPart;
}

} // namespace

std::wstring ShaderManager::ResolveShadersDir() const {
    // 1. Prefer <exe_dir>/shaders
    wchar_t exePath[MAX_PATH]{};
    DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        std::wstring dir(exePath, len);
        size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            dir.resize(slash + 1);
            std::wstring candidate = dir + L"shaders";
            if (GetFileAttributesW((candidate + L"\\Reproject.hlsl").c_str()) != INVALID_FILE_ATTRIBUTES) {
                return candidate;
            }
        }
    }

    // 2. Fallback to current working directory / shaders
    if (GetFileAttributesW(L"shaders\\Reproject.hlsl") != INVALID_FILE_ATTRIBUTES) {
        return L"shaders";
    }

#ifdef ASYNCWARP_SOURCE_SHADERS_DIR
    // 3. Fallback to source shaders directory for live hot-reload during dev
    std::wstring srcDir = ASYNCWARP_SOURCE_SHADERS_DIR;
    if (GetFileAttributesW((srcDir + L"\\Reproject.hlsl").c_str()) != INVALID_FILE_ATTRIBUTES) {
        return srcDir;
    }
#endif

    return L"shaders";
}

uint64_t ShaderManager::GetMaxWriteTime() const {
    uint64_t maxT = 0;
    for (const wchar_t* name : kShaderFiles) {
        maxT = (std::max)(maxT, FileWriteTime64(m_shadersDir + L"\\" + name));
    }
    return maxT;
}

bool ShaderManager::Initialize(ID3D11Device* device) {
    m_device = device;
    if (!m_device) return false;

    m_shadersDir = ResolveShadersDir();
    m_lastCheckQpc = QpcNow();
    return ForceReloadAll();
}

void ShaderManager::Shutdown() {
    m_shaders = CompiledShaders{};
    m_device = nullptr;
}

bool ShaderManager::ForceReloadAll() {
    if (!m_device) return false;

    CompiledShaders next;
    std::string err;
    if (!CompileAll(next, err)) {
        m_lastError = err;
        AW_LOG_ERROR("%s", err.c_str());
        return false;
    }

    m_shaders = std::move(next);
    m_lastError.clear();
    m_lastMaxTimestamp = GetMaxWriteTime();
    ++m_reloadCount;
    AW_LOG_INFO("Compiled all HLSL shaders cleanly (reload #%u, dir=%s)",
                m_reloadCount, WindowEnumerator::WideToUtf8(m_shadersDir).c_str());
    return true;
}

bool ShaderManager::CheckHotReload() {
    if (!m_device) return false;
    const int64_t now = QpcNow();
    if (QpcToMs(now - m_lastCheckQpc) < 250.0) {
        return false;
    }
    m_lastCheckQpc = now;

    const uint64_t t = GetMaxWriteTime();
    if (t == 0 || t <= m_lastMaxTimestamp) {
        return false;
    }

    m_lastMaxTimestamp = t;
    return ForceReloadAll();
}

bool ShaderManager::CompileAll(CompiledShaders& outShaders, std::string& outError) {
    auto pReproj = m_shadersDir + L"\\Reproject.hlsl";
    auto pFlow = m_shadersDir + L"\\OpticalFlow.hlsl";
    auto pDenseFlow = m_shadersDir + L"\\DenseResidualFlow.hlsl";
    auto pHud = m_shadersDir + L"\\HudMask.hlsl";
    auto pRing = m_shadersDir + L"\\HistoryRing.hlsl";
    auto pInpaint = m_shadersDir + L"\\InpaintPullPush.hlsl";
    auto pLatewarp = m_shadersDir + L"\\LatewarpInterop.hlsl";

    Microsoft::WRL::ComPtr<ID3DBlob> blob;

    // 1. VSFullscreen
    if (!CompileShaderBlob(pReproj, "VSFullscreen", "vs_5_0", blob, outError)) return false;
    if (FAILED(m_device->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outShaders.vsFullscreen))) {
        outError = "CreateVertexShader(VSFullscreen) failed";
        return false;
    }

    // 2. PSReproject & PSCompositeFinal
    if (!CompileShaderBlob(pReproj, "PSReproject", "ps_5_0", blob, outError)) return false;
    if (FAILED(m_device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outShaders.psReproject))) {
        outError = "CreatePixelShader(PSReproject) failed";
        return false;
    }
    if (!CompileShaderBlob(pReproj, "PSCompositeFinal", "ps_5_0", blob, outError)) return false;
    if (FAILED(m_device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outShaders.psCompositeFinal))) {
        outError = "CreatePixelShader(PSCompositeFinal) failed";
        return false;
    }

    // 3. CSDownscaleLuma
    if (!CompileShaderBlob(pFlow, "CSDownscaleLuma", "cs_5_0", blob, outError)) return false;
    if (FAILED(m_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outShaders.csDownscaleLuma))) {
        outError = "CreateComputeShader(CSDownscaleLuma) failed";
        return false;
    }

    // 4. CSSparseBlockMatch
    if (!CompileShaderBlob(pFlow, "CSSparseBlockMatch", "cs_5_0", blob, outError)) return false;
    if (FAILED(m_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outShaders.csSparseBlockMatch))) {
        outError = "CreateComputeShader(CSSparseBlockMatch) failed";
        return false;
    }

    // 5. CSUpdateHudMask
    if (!CompileShaderBlob(pHud, "CSUpdateHudMask", "cs_5_0", blob, outError)) return false;
    if (FAILED(m_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outShaders.csUpdateHudMask))) {
        outError = "CreateComputeShader(CSUpdateHudMask) failed";
        return false;
    }

    // 6. CSHudFillH, CSHudFillV & CSDilateFeatherHudMask
    if (!CompileShaderBlob(pHud, "CSHudFillH", "cs_5_0", blob, outError)) return false;
    if (FAILED(m_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outShaders.csHudFillH))) {
        outError = "CreateComputeShader(CSHudFillH) failed";
        return false;
    }
    if (!CompileShaderBlob(pHud, "CSHudFillV", "cs_5_0", blob, outError)) return false;
    if (FAILED(m_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outShaders.csHudFillV))) {
        outError = "CreateComputeShader(CSHudFillV) failed";
        return false;
    }
    if (!CompileShaderBlob(pHud, "CSDilateFeatherHudMask", "cs_5_0", blob, outError)) return false;
    if (FAILED(m_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outShaders.csDilateFeatherHudMask))) {
        outError = "CreateComputeShader(CSDilateFeatherHudMask) failed";
        return false;
    }

    // 7. CSWriteHistorySlice (6-frame History Ring)
    if (!CompileShaderBlob(pRing, "CSWriteHistorySlice", "cs_5_0", blob, outError)) return false;
    if (FAILED(m_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outShaders.csWriteHistorySlice))) {
        outError = "CreateComputeShader(CSWriteHistorySlice) failed";
        return false;
    }

    // 8. CSPullDown & CSPushUp (5-level Pull-Push Inpainting)
    if (!CompileShaderBlob(pInpaint, "CSPullDown", "cs_5_0", blob, outError)) return false;
    if (FAILED(m_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outShaders.csPullDown))) {
        outError = "CreateComputeShader(CSPullDown) failed";
        return false;
    }
    if (!CompileShaderBlob(pInpaint, "CSPushUp", "cs_5_0", blob, outError)) return false;
    if (FAILED(m_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outShaders.csPushUp))) {
        outError = "CreateComputeShader(CSPushUp) failed";
        return false;
    }

    // 9. DenseResidualFlow shaders
    auto compileCS = [&](const char* entry, Microsoft::WRL::ComPtr<ID3D11ComputeShader>& dst) -> bool {
        if (!CompileShaderBlob(pDenseFlow, entry, "cs_5_0", blob, outError)) return false;
        if (FAILED(m_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &dst))) {
            outError = std::string("CreateComputeShader(") + entry + ") failed";
            return false;
        }
        return true;
    };
    if (!compileCS("CSWarpPrevRotation", outShaders.csWarpPrevRotation)) return false;
    if (!compileCS("CSDownsampleLuma2x", outShaders.csDownsampleLuma2x)) return false;
    if (!compileCS("CSDenseFlowMatch", outShaders.csDenseFlowMatch)) return false;
    if (!compileCS("CSFilterDenseFlow", outShaders.csFilterDenseFlow)) return false;
    if (!compileCS("CSSampleFlowGrid", outShaders.csSampleFlowGrid)) return false;
    if (!compileCS("CSDownscaleColorForDepth", outShaders.csDownscaleColorForDepth)) return false;

    // 10. NVIDIA Latewarp D3D11->D3D12 input preparation shader
    if (!CompileShaderBlob(pLatewarp, "CSPrepareLatewarpInputs", "cs_5_0", blob, outError)) return false;
    if (FAILED(m_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outShaders.csPrepareLatewarpInputs))) {
        outError = "CreateComputeShader(CSPrepareLatewarpInputs) failed";
        return false;
    }

    return true;
}

} // namespace asyncwarp
