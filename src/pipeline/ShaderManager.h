#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>
#include <string>

namespace asyncwarp {

struct CompiledShaders {
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vsFullscreen;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> psReproject;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> psCompositeFinal;

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csDownscaleLuma;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csSparseBlockMatch;

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csWarpPrevRotation;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csDownsampleLuma2x;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csDenseFlowMatch;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csFilterDenseFlow;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csSampleFlowGrid;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csDownscaleColorForDepth;

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csUpdateHudMask;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csHudFillH;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csHudFillV;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csDilateFeatherHudMask;

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csWriteHistorySlice;

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csPullDown;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csPushUp;

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csPrepareLatewarpInputs;
};

class ShaderManager {
public:
    bool Initialize(ID3D11Device* device);
    void Shutdown();

    // Polls shader timestamps periodically; recompiles and swaps atomically on change
    bool CheckHotReload();
    bool ForceReloadAll();

    const CompiledShaders& Shaders() const noexcept { return m_shaders; }
    const std::wstring& ShadersDir() const noexcept { return m_shadersDir; }
    const std::string& LastError() const noexcept { return m_lastError; }
    uint32_t ReloadCount() const noexcept { return m_reloadCount; }

private:
    std::wstring ResolveShadersDir() const;
    bool CompileAll(CompiledShaders& outShaders, std::string& outError);
    uint64_t GetMaxWriteTime() const;

    ID3D11Device* m_device = nullptr;
    std::wstring m_shadersDir;
    CompiledShaders m_shaders;
    uint64_t m_lastMaxTimestamp = 0;
    int64_t m_lastCheckQpc = 0;
    uint32_t m_reloadCount = 0;
    std::string m_lastError;
};

} // namespace asyncwarp
