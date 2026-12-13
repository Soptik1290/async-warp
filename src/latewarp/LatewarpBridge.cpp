#include "latewarp/LatewarpBridge.h"
#include "core/Logger.h"
#include "core/WindowEnumerator.h"

#include <dxgi1_4.h>
#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <vector>

// Exact NVIDIA NGX C++ ABI definitions verified against nvsdk_ngx_defs.h,
// nvsdk_ngx_params.h, nvsdk_ngx.h, driver _nvngx.dll, and nvngx_latewarp.dll.
// Zero link-time dependency on proprietary NVIDIA .lib files.

enum NVSDK_NGX_Version : unsigned int {
    NVSDK_NGX_Version_API = 0x0000015u
};

enum NVSDK_NGX_Result : unsigned int {
    NVSDK_NGX_Result_Success = 0x1u,
    NVSDK_NGX_Result_Fail = 0xBAD00000u
};

static inline bool NgxSucceeded(NVSDK_NGX_Result r) noexcept {
    return (static_cast<uint32_t>(r) & 0xFFF00000u) != 0xBAD00000u;
}

enum NVSDK_NGX_Feature : int {
    NVSDK_NGX_Feature_Reserved15 = 15 // Latewarp / Frame Warp
};

enum NVSDK_NGX_EngineType : int {
    NVSDK_NGX_ENGINE_TYPE_CUSTOM = 0
};

enum NVSDK_NGX_Application_Identifier_Type : int {
    NVSDK_NGX_Application_Identifier_Type_Application_Id = 0,
    NVSDK_NGX_Application_Identifier_Type_Project_Id = 1
};

enum NVSDK_NGX_Logging_Level : int {
    NVSDK_NGX_LOGGING_LEVEL_OFF = 0,
    NVSDK_NGX_LOGGING_LEVEL_ON = 1,
    NVSDK_NGX_LOGGING_LEVEL_VERBOSE = 2
};

struct NVSDK_NGX_FeatureCommonInfo_Internal;
using PFN_NVSDK_NGX_AppLogCallback = void(__cdecl*)(const char*, int, int);
using PFN_NVSDK_NGX_ProgressCallback = void(__cdecl*)(float, bool&);

struct NVSDK_NGX_PathListInfo {
    const wchar_t* const* Path = nullptr;
    unsigned int Length = 0;
};

struct NVSDK_NGX_LoggingInfo {
    PFN_NVSDK_NGX_AppLogCallback LoggingCallback = nullptr;
    NVSDK_NGX_Logging_Level MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
    bool DisableOtherLoggingSinks = false;
};

struct NVSDK_NGX_FeatureCommonInfo {
    NVSDK_NGX_PathListInfo PathListInfo{};
    NVSDK_NGX_FeatureCommonInfo_Internal* InternalData = nullptr;
    NVSDK_NGX_LoggingInfo LoggingInfo{};
};
static_assert(sizeof(NVSDK_NGX_FeatureCommonInfo) == 40, "Unexpected NVSDK_NGX_FeatureCommonInfo layout");

struct NVSDK_NGX_ProjectIdDescription {
    const char* ProjectId = nullptr;
    NVSDK_NGX_EngineType EngineType = NVSDK_NGX_ENGINE_TYPE_CUSTOM;
    const char* EngineVersion = nullptr;
};

struct NVSDK_NGX_Application_Identifier {
    NVSDK_NGX_Application_Identifier_Type IdentifierType = NVSDK_NGX_Application_Identifier_Type_Application_Id;
    union {
        NVSDK_NGX_ProjectIdDescription ProjectDesc;
        unsigned long long ApplicationId;
    } v{};
};

struct NVSDK_NGX_FeatureDiscoveryInfo {
    NVSDK_NGX_Version SDKVersion = NVSDK_NGX_Version_API;
    NVSDK_NGX_Feature FeatureID = NVSDK_NGX_Feature_Reserved15;
    NVSDK_NGX_Application_Identifier Identifier{};
    const wchar_t* ApplicationDataPath = nullptr;
    const NVSDK_NGX_FeatureCommonInfo* FeatureInfo = nullptr;
};

struct NVSDK_NGX_FeatureRequirement {
    int FeatureSupported = -1;
    unsigned int MinHWArchitecture = 0;
    char MinOSVersion[255]{};
};

struct NVSDK_NGX_Handle {
    unsigned int Id = 0;
};

// Verbatim virtual method declaration order from NVIDIA nvsdk_ngx_params.h.
// Compiled by MSVC to match the identical vtable layout inside driver _nvngx.dll.
struct NVSDK_NGX_Parameter {
    virtual void Set(const char* InName, unsigned long long InValue) = 0;
    virtual void Set(const char* InName, float InValue) = 0;
    virtual void Set(const char* InName, double InValue) = 0;
    virtual void Set(const char* InName, unsigned int InValue) = 0;
    virtual void Set(const char* InName, int InValue) = 0;
    virtual void Set(const char* InName, ID3D11Resource* InValue) = 0;
    virtual void Set(const char* InName, ID3D12Resource* InValue) = 0;
    virtual void Set(const char* InName, void* InValue) = 0;

    virtual NVSDK_NGX_Result Get(const char* InName, unsigned long long* OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char* InName, float* OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char* InName, double* OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char* InName, unsigned int* OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char* InName, int* OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char* InName, ID3D11Resource** OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char* InName, ID3D12Resource** OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char* InName, void** OutValue) const = 0;

    virtual void Reset() = 0;
};

namespace asyncwarp {

namespace {

constexpr unsigned long long kNgxAppId = 231313132ull;
constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;

struct alignas(16) LatewarpPrepCBData {
    float uvMin[2];
    float uvMax[2];
    uint32_t outWidth;
    uint32_t outHeight;
    int32_t depthValid;
    int32_t hudMaskEnabled;
    float hudThreshold;
    float pad0[3];
};

std::filesystem::path GetExecutableDir() {
    wchar_t exePath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return std::filesystem::current_path();
    }
    return std::filesystem::path(exePath).parent_path();
}

std::wstring FindSystemNgxCorePath() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(
            HKEY_LOCAL_MACHINE,
            L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore",
            0,
            KEY_READ,
            &hKey) == ERROR_SUCCESS) {
        wchar_t buf[MAX_PATH]{};
        DWORD bytes = sizeof(buf);
        DWORD type = 0;
        if (RegQueryValueExW(hKey, L"NGXPath", nullptr, &type, reinterpret_cast<BYTE*>(buf), &bytes) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ)) {
            RegCloseKey(hKey);
            wchar_t expanded[MAX_PATH]{};
            ExpandEnvironmentStringsW(buf, expanded, MAX_PATH);
            std::filesystem::path p = std::filesystem::path(expanded) / L"_nvngx.dll";
            if (std::filesystem::is_regular_file(p)) {
                return p.wstring();
            }
        } else {
            RegCloseKey(hKey);
        }
    }

    wchar_t sysDir[MAX_PATH]{};
    if (GetSystemDirectoryW(sysDir, MAX_PATH) > 0) {
        std::filesystem::path p = std::filesystem::path(sysDir) / L"_nvngx.dll";
        if (std::filesystem::is_regular_file(p)) {
            return p.wstring();
        }
    }
    return L"_nvngx.dll";
}

std::string QueryFileVersionString(const std::filesystem::path& filePath) {
    DWORD handle = 0;
    const DWORD size = GetFileVersionInfoSizeW(filePath.c_str(), &handle);
    if (size == 0) return "";
    std::vector<uint8_t> data(size);
    if (!GetFileVersionInfoW(filePath.c_str(), 0, size, data.data())) return "";
    VS_FIXEDFILEINFO* info = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &len) || !info) return "";
    char buf[64]{};
    std::snprintf(
        buf,
        sizeof(buf),
        "%u.%u.%u.%u",
        HIWORD(info->dwFileVersionMS),
        LOWORD(info->dwFileVersionMS),
        HIWORD(info->dwFileVersionLS),
        LOWORD(info->dwFileVersionLS));
    return std::string(buf);
}

void TransitionResource(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource* res,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept {
    if (!cmdList || !res || before == after) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    cmdList->ResourceBarrier(1, &b);
}

} // namespace

struct LatewarpBridge::NgxApi {
    HMODULE ngxModule = nullptr;

    using PFN_InitExt = NVSDK_NGX_Result(__cdecl*)(
        unsigned long long,
        const wchar_t*,
        ID3D12Device*,
        NVSDK_NGX_Version,
        const NVSDK_NGX_FeatureCommonInfo*);
    using PFN_Shutdown1 = NVSDK_NGX_Result(__cdecl*)(ID3D12Device*, unsigned int*);
    using PFN_GetFeatureReqs = NVSDK_NGX_Result(__cdecl*)(
        IDXGIAdapter*,
        const NVSDK_NGX_FeatureDiscoveryInfo*,
        NVSDK_NGX_FeatureRequirement*);
    using PFN_AllocateParams = NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Parameter**);
    using PFN_DestroyParams = NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Parameter*);
    using PFN_CreateFeature = NVSDK_NGX_Result(__cdecl*)(
        ID3D12GraphicsCommandList*,
        NVSDK_NGX_Feature,
        NVSDK_NGX_Parameter*,
        NVSDK_NGX_Handle**);
    using PFN_EvaluateFeature = NVSDK_NGX_Result(__cdecl*)(
        ID3D12GraphicsCommandList*,
        const NVSDK_NGX_Handle*,
        const NVSDK_NGX_Parameter*,
        PFN_NVSDK_NGX_ProgressCallback);
    using PFN_ReleaseFeature = NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Handle*);

    PFN_InitExt initExt = nullptr;
    PFN_Shutdown1 shutdown1 = nullptr;
    PFN_GetFeatureReqs getFeatureReqs = nullptr;
    PFN_AllocateParams allocateParams = nullptr;
    PFN_DestroyParams destroyParams = nullptr;
    PFN_CreateFeature createFeature = nullptr;
    PFN_EvaluateFeature evaluateFeature = nullptr;
    PFN_ReleaseFeature releaseFeature = nullptr;

    bool Load() {
        const std::wstring corePath = FindSystemNgxCorePath();
        ngxModule = LoadLibraryW(corePath.c_str());
        if (!ngxModule) {
            return false;
        }
        initExt = reinterpret_cast<PFN_InitExt>(GetProcAddress(ngxModule, "NVSDK_NGX_D3D12_Init_Ext"));
        shutdown1 = reinterpret_cast<PFN_Shutdown1>(GetProcAddress(ngxModule, "NVSDK_NGX_D3D12_Shutdown1"));
        getFeatureReqs = reinterpret_cast<PFN_GetFeatureReqs>(GetProcAddress(ngxModule, "NVSDK_NGX_D3D12_GetFeatureRequirements"));
        allocateParams = reinterpret_cast<PFN_AllocateParams>(GetProcAddress(ngxModule, "NVSDK_NGX_D3D12_AllocateParameters"));
        destroyParams = reinterpret_cast<PFN_DestroyParams>(GetProcAddress(ngxModule, "NVSDK_NGX_D3D12_DestroyParameters"));
        createFeature = reinterpret_cast<PFN_CreateFeature>(GetProcAddress(ngxModule, "NVSDK_NGX_D3D12_CreateFeature"));
        evaluateFeature = reinterpret_cast<PFN_EvaluateFeature>(GetProcAddress(ngxModule, "NVSDK_NGX_D3D12_EvaluateFeature"));
        releaseFeature = reinterpret_cast<PFN_ReleaseFeature>(GetProcAddress(ngxModule, "NVSDK_NGX_D3D12_ReleaseFeature"));
        return initExt && shutdown1 && getFeatureReqs && allocateParams && destroyParams &&
               createFeature && evaluateFeature && releaseFeature;
    }

    void Unload() {
        if (ngxModule) {
            FreeLibrary(ngxModule);
            ngxModule = nullptr;
        }
        initExt = nullptr;
        shutdown1 = nullptr;
        getFeatureReqs = nullptr;
        allocateParams = nullptr;
        destroyParams = nullptr;
        createFeature = nullptr;
        evaluateFeature = nullptr;
        releaseFeature = nullptr;
    }
};

LatewarpBridge::~LatewarpBridge() {
    Shutdown();
}

bool LatewarpBridge::ProbeDllAvailability() {
    const std::filesystem::path exeDir = GetExecutableDir();
    std::filesystem::path dllPath = exeDir / L"nvngx_latewarp.dll";
    if (!std::filesystem::is_regular_file(dllPath)) {
        const std::filesystem::path cwdCandidate = std::filesystem::current_path() / L"nvngx_latewarp.dll";
        if (std::filesystem::is_regular_file(cwdCandidate)) {
            dllPath = cwdCandidate;
        }
    }

    m_dllPresent = std::filesystem::is_regular_file(dllPath);
    if (!m_dllPresent) {
        m_dllVersion.clear();
        m_status = "Place nvngx_latewarp.dll next to AsyncWarp.exe";
        return false;
    }
    m_dllVersion = QueryFileVersionString(dllPath);
    if (!m_initialized) {
        m_status = m_dllVersion.empty() ? "BYO DLL detected" : ("BYO DLL v" + m_dllVersion + " (standby)");
    }
    return true;
}

bool LatewarpBridge::Initialize(ID3D11Device* d3d11Device) {
    Shutdown();

    if (!d3d11Device) {
        m_status = "No D3D11 device";
        return false;
    }

    if (!ProbeDllAvailability()) {
        AW_LOG_INFO("LatewarpBridge: %s", m_status.c_str());
        return false;
    }
    const std::filesystem::path exeDir = GetExecutableDir();
    std::filesystem::path dllPath = exeDir / L"nvngx_latewarp.dll";
    if (!std::filesystem::is_regular_file(dllPath)) {
        dllPath = std::filesystem::current_path() / L"nvngx_latewarp.dll";
    }

    if (!CreateD3D12DeviceForD3D11Adapter(d3d11Device)) {
        return false;
    }

    m_ngx = new NgxApi();
    if (!m_ngx->Load()) {
        m_status = "NVIDIA NGX Core (_nvngx.dll) not found or incomplete";
        AW_LOG_WARN("LatewarpBridge: %s", m_status.c_str());
        Shutdown();
        return false;
    }

    const std::filesystem::path featureDir = std::filesystem::absolute(dllPath.parent_path());
    const std::filesystem::path logDir = exeDir / L"ngx_logs";
    std::error_code ec;
    std::filesystem::create_directories(logDir, ec);
    const std::filesystem::path effectiveLogDir = ec ? (std::filesystem::temp_directory_path() / L"AsyncWarp_ngx_logs") : logDir;
    std::filesystem::create_directories(effectiveLogDir, ec);

    const wchar_t* searchPaths[] = { featureDir.c_str() };
    NVSDK_NGX_FeatureCommonInfo common{};
    common.PathListInfo.Path = searchPaths;
    common.PathListInfo.Length = 1;
    common.InternalData = nullptr;
    common.LoggingInfo.LoggingCallback = nullptr;
    common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
    common.LoggingInfo.DisableOtherLoggingSinks = true;

    const NVSDK_NGX_Result initRes = m_ngx->initExt(
        kNgxAppId,
        effectiveLogDir.c_str(),
        m_d12Device.Get(),
        NVSDK_NGX_Version_API,
        &common);
    if (!NgxSucceeded(initRes)) {
        char buf[96]{};
        std::snprintf(buf, sizeof(buf), "NGX D3D12 Init failed (0x%08X)", static_cast<unsigned>(initRes));
        m_status = buf;
        AW_LOG_WARN("LatewarpBridge: %s", m_status.c_str());
        Shutdown();
        return false;
    }
    m_initialized = true;

    // Verify adapter + feature requirements via IDXGIAdapter matched by LUID
    Microsoft::WRL::ComPtr<IDXGIFactory4> factory4;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter1;
    const LUID luid = m_d12Device->GetAdapterLuid();
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory4))) ||
        FAILED(factory4->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter1)))) {
        m_status = "DXGI adapter lookup failed";
        Shutdown();
        return false;
    }

    NVSDK_NGX_FeatureDiscoveryInfo disc{};
    disc.SDKVersion = NVSDK_NGX_Version_API;
    disc.FeatureID = NVSDK_NGX_Feature_Reserved15;
    disc.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Application_Id;
    disc.Identifier.v.ApplicationId = kNgxAppId;
    disc.ApplicationDataPath = effectiveLogDir.c_str();
    disc.FeatureInfo = &common;

    NVSDK_NGX_FeatureRequirement req{};
    const NVSDK_NGX_Result reqRes = m_ngx->getFeatureReqs(adapter1.Get(), &disc, &req);
    if (!NgxSucceeded(reqRes) || req.FeatureSupported != 0) {
        char buf[128]{};
        std::snprintf(
            buf,
            sizeof(buf),
            "Latewarp unsupported on selected GPU/driver (res=0x%08X, flags=%d)",
            static_cast<unsigned>(reqRes),
            req.FeatureSupported);
        m_status = buf;
        AW_LOG_WARN("LatewarpBridge: %s", m_status.c_str());
        Shutdown();
        return false;
    }

    const NVSDK_NGX_Result allocRes = m_ngx->allocateParams(&m_ngxParams);
    if (!NgxSucceeded(allocRes) || !m_ngxParams) {
        char buf[96]{};
        std::snprintf(buf, sizeof(buf), "NGX AllocateParameters failed (0x%08X)", static_cast<unsigned>(allocRes));
        m_status = buf;
        AW_LOG_WARN("LatewarpBridge: %s", m_status.c_str());
        Shutdown();
        return false;
    }

    m_supported = true;
    m_needInitialRegister = true;
    m_lastUploadedDepthSeq = UINT64_MAX;
    m_status = m_dllVersion.empty() ? "Ready" : ("Ready (v" + m_dllVersion + ")");
    AW_LOG_INFO("LatewarpBridge: Initialized cleanly (%s)", m_status.c_str());
    return true;
}

bool LatewarpBridge::CreateD3D12DeviceForD3D11Adapter(ID3D11Device* d3d11Device) {
    if (FAILED(d3d11Device->QueryInterface(IID_PPV_ARGS(&m_d11Device5)))) {
        m_status = "ID3D11Device5 unavailable (Windows 10+ required)";
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    d3d11Device->GetImmediateContext(&ctx);
    if (!ctx || FAILED(ctx.As(&m_d11Context4))) {
        m_status = "ID3D11DeviceContext4 unavailable";
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
    Microsoft::WRL::ComPtr<IDXGIAdapter> dxgiAdapter;
    DXGI_ADAPTER_DESC adapterDesc{};
    if (FAILED(d3d11Device->QueryInterface(IID_PPV_ARGS(&dxgiDev))) ||
        FAILED(dxgiDev->GetAdapter(&dxgiAdapter)) ||
        FAILED(dxgiAdapter->GetDesc(&adapterDesc))) {
        m_status = "Failed to query D3D11 DXGI adapter";
        return false;
    }

    if (adapterDesc.VendorId != 0x10DEu) {
        m_status = "NVIDIA RTX GPU required for Mode 4 (detected non-NVIDIA adapter)";
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIFactory4> factory4;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> matchedAdapter;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory4))) ||
        FAILED(factory4->EnumAdapterByLuid(adapterDesc.AdapterLuid, IID_PPV_ARGS(&matchedAdapter)))) {
        m_status = "Failed to enumerate matching DXGI adapter for D3D12";
        return false;
    }

    if (FAILED(D3D12CreateDevice(matchedAdapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&m_d12Device)))) {
        m_status = "D3D12CreateDevice failed";
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    if (FAILED(m_d12Device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&m_d12Queue)))) {
        qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        if (FAILED(m_d12Device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&m_d12Queue)))) {
            m_status = "CreateCommandQueue failed";
            return false;
        }
    }

    for (uint32_t i = 0; i < kQueryRingSize; ++i) {
        if (FAILED(m_d12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_cmdAllocs[i])))) {
            m_status = "CreateCommandAllocator failed";
            return false;
        }
    }
    if (FAILED(m_d12Device->CreateCommandList(
            0,
            D3D12_COMMAND_LIST_TYPE_DIRECT,
            m_cmdAllocs[0].Get(),
            nullptr,
            IID_PPV_ARGS(&m_cmdList)))) {
        m_status = "CreateCommandList failed";
        return false;
    }
    m_cmdList->Close();

    // Cross-API shared fences
    if (FAILED(m_d12Device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&m_d11ToD12Fence12))) ||
        FAILED(m_d12Device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&m_d12ToD11Fence12))) ||
        FAILED(m_d12Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_drainFence)))) {
        m_status = "CreateFence failed";
        return false;
    }
    m_drainEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    HANDLE hF1 = nullptr;
    HANDLE hF2 = nullptr;
    if (FAILED(m_d12Device->CreateSharedHandle(m_d11ToD12Fence12.Get(), nullptr, GENERIC_ALL, nullptr, &hF1)) || !hF1) {
        m_status = "CreateSharedHandle (fence11to12) failed";
        return false;
    }
    const HRESULT hrOpenF1 = m_d11Device5->OpenSharedFence(hF1, IID_PPV_ARGS(&m_d11ToD12Fence11));
    CloseHandle(hF1);
    if (FAILED(hrOpenF1)) {
        m_status = "OpenSharedFence (fence11to12) failed";
        return false;
    }

    if (FAILED(m_d12Device->CreateSharedHandle(m_d12ToD11Fence12.Get(), nullptr, GENERIC_ALL, nullptr, &hF2)) || !hF2) {
        m_status = "CreateSharedHandle (fence12to11) failed";
        return false;
    }
    const HRESULT hrOpenF2 = m_d11Device5->OpenSharedFence(hF2, IID_PPV_ARGS(&m_d12ToD11Fence11));
    CloseHandle(hF2);
    if (FAILED(hrOpenF2)) {
        m_status = "OpenSharedFence (fence12to11) failed";
        return false;
    }

    // Timestamp query resources
    uint64_t freq = 0;
    if (SUCCEEDED(m_d12Queue->GetTimestampFrequency(&freq)) && freq > 0) {
        m_timestampFreqHz = static_cast<double>(freq);
    }
    D3D12_QUERY_HEAP_DESC qhDesc{};
    qhDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qhDesc.Count = kQueryRingSize * 2;
    m_d12Device->CreateQueryHeap(&qhDesc, IID_PPV_ARGS(&m_tsQueryHeap));

    D3D12_HEAP_PROPERTIES rbHeap{};
    rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rbDesc{};
    rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbDesc.Width = kQueryRingSize * 2 * sizeof(uint64_t);
    rbDesc.Height = 1;
    rbDesc.DepthOrArraySize = 1;
    rbDesc.MipLevels = 1;
    rbDesc.SampleDesc.Count = 1;
    rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    m_d12Device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_tsReadbackBuf));

    // Descriptor heaps (2 UAV slots) for one-time zero clears of MV and UIColorAlpha
    D3D12_DESCRIPTOR_HEAP_DESC cpuHd{};
    cpuHd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    cpuHd.NumDescriptors = 2;
    cpuHd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    m_d12Device->CreateDescriptorHeap(&cpuHd, IID_PPV_ARGS(&m_clearCpuHeap));

    D3D12_DESCRIPTOR_HEAP_DESC gpuHd = cpuHd;
    gpuHd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    m_d12Device->CreateDescriptorHeap(&gpuHd, IID_PPV_ARGS(&m_clearGpuHeap));

    return true;
}

bool LatewarpBridge::CreateSharedTexturePair(
    const char* debugName,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    D3D12_RESOURCE_STATES initialState,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outD12,
    Microsoft::WRL::ComPtr<ID3D11Texture2D>& outD11) {

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;

    HRESULT hr = m_d11Device5->CreateTexture2D(&desc, nullptr, &outD11);
    if (FAILED(hr) || !outD11) {
        AW_LOG_ERROR("LatewarpBridge: %s D3D11 CreateTexture2D(fmt=%d, %ux%u) failed 0x%08X", debugName, static_cast<int>(format), width, height, static_cast<unsigned>(hr));
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIResource1> dxgiRes1;
    hr = outD11.As(&dxgiRes1);
    if (FAILED(hr) || !dxgiRes1) {
        AW_LOG_ERROR("LatewarpBridge: %s Query IDXGIResource1 failed 0x%08X", debugName, static_cast<unsigned>(hr));
        return false;
    }

    HANDLE hTex = nullptr;
    hr = dxgiRes1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &hTex);
    if (FAILED(hr) || !hTex) {
        AW_LOG_ERROR("LatewarpBridge: %s D3D11 CreateSharedHandle failed 0x%08X", debugName, static_cast<unsigned>(hr));
        return false;
    }

    hr = m_d12Device->OpenSharedHandle(hTex, IID_PPV_ARGS(&outD12));
    CloseHandle(hTex);
    if (FAILED(hr) || !outD12) {
        AW_LOG_ERROR("LatewarpBridge: %s D3D12 OpenSharedHandle(fmt=%d) failed 0x%08X", debugName, static_cast<int>(format), static_cast<unsigned>(hr));
        return false;
    }
    (void)initialState;
    return true;
}

void LatewarpBridge::DrainGpu() {
    if (!m_d12Queue || !m_drainFence) return;
    const uint64_t target = ++m_drainValue;
    if (SUCCEEDED(m_d12Queue->Signal(m_drainFence.Get(), target))) {
        if (m_drainFence->GetCompletedValue() < target && m_drainEvent) {
            m_drainFence->SetEventOnCompletion(target, m_drainEvent);
            WaitForSingleObject(m_drainEvent, 2000);
        }
    }
}

void LatewarpBridge::ReleaseResources() {
    DrainGpu();
    if (m_ngxFeature && m_ngx && m_ngx->releaseFeature) {
        m_ngx->releaseFeature(m_ngxFeature);
        m_ngxFeature = nullptr;
    }
    m_featureW = 0;
    m_featureH = 0;

    for (uint32_t i = 0; i < kOutputRingSize; ++i) {
        m_d11OutputSRVs[i].Reset();
        m_d11OutputTexs[i].Reset();
        m_d12Outputs[i].Reset();
    }
    m_activeOutIdx = 0;

    m_d11NoWarpMaskUAV.Reset();
    m_d11NoWarpMaskTex.Reset();
    m_d12NoWarpMask.Reset();

    m_d11DepthUAV.Reset();
    m_d11DepthTex.Reset();
    m_d12Depth.Reset();

    m_d11ColorUAV.Reset();
    m_d11ColorTex.Reset();
    m_d12Color.Reset();

    m_d12MotionVectors.Reset();
    m_d12UiColorAlpha.Reset();
    m_zeroBuffersCleared = false;
    m_needInitialRegister = true;
    m_lastUploadedDepthSeq = UINT64_MAX;
    m_width = 0;
    m_height = 0;
}

void LatewarpBridge::Shutdown() {
    ReleaseResources();

    if (m_ngxParams && m_ngx && m_ngx->destroyParams) {
        m_ngx->destroyParams(m_ngxParams);
        m_ngxParams = nullptr;
    }
    if (m_initialized && m_ngx && m_ngx->shutdown1 && m_d12Device) {
        unsigned int remainingUsers = 0;
        m_ngx->shutdown1(m_d12Device.Get(), &remainingUsers);
        m_initialized = false;
    }
    if (m_ngx) {
        m_ngx->Unload();
        delete m_ngx;
        m_ngx = nullptr;
    }

    if (m_drainEvent) {
        CloseHandle(m_drainEvent);
        m_drainEvent = nullptr;
    }

    m_clearGpuHeap.Reset();
    m_clearCpuHeap.Reset();
    m_tsReadbackBuf.Reset();
    m_tsQueryHeap.Reset();
    m_drainFence.Reset();
    m_d12ToD11Fence11.Reset();
    m_d12ToD11Fence12.Reset();
    m_d11ToD12Fence11.Reset();
    m_d11ToD12Fence12.Reset();
    m_cmdList.Reset();
    for (auto& a : m_cmdAllocs) a.Reset();
    m_d12Queue.Reset();
    m_d12Device.Reset();
    m_d11Context4.Reset();
    m_d11Device5.Reset();

    m_supported = false;
    m_lastGpuMs = 0.0f;
}

bool LatewarpBridge::EnsureResources(uint32_t width, uint32_t height) {
    if (!IsReady() || width == 0 || height == 0) return false;
    if (m_width == width && m_height == height && m_d12Outputs[0] && m_d11OutputSRVs[0]) {
        return true;
    }

    ReleaseResources();

    if (!CreateSharedTexturePair("Color", width, height, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COMMON, m_d12Color, m_d11ColorTex) ||
        !CreateSharedTexturePair("Depth", width, height, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_COMMON, m_d12Depth, m_d11DepthTex) ||
        !CreateSharedTexturePair("NoWarpMask", width, height, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_STATE_COMMON, m_d12NoWarpMask, m_d11NoWarpMaskTex) ||
        !CreateSharedTexturePair("Output0", width, height, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COMMON, m_d12Outputs[0], m_d11OutputTexs[0]) ||
        !CreateSharedTexturePair("Output1", width, height, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COMMON, m_d12Outputs[1], m_d11OutputTexs[1])) {
        m_status = "Failed creating D3D11<->D3D12 shared textures";
        ReleaseResources();
        return false;
    }

    if (FAILED(m_d11Device5->CreateUnorderedAccessView(m_d11ColorTex.Get(), nullptr, &m_d11ColorUAV)) ||
        FAILED(m_d11Device5->CreateUnorderedAccessView(m_d11DepthTex.Get(), nullptr, &m_d11DepthUAV)) ||
        FAILED(m_d11Device5->CreateUnorderedAccessView(m_d11NoWarpMaskTex.Get(), nullptr, &m_d11NoWarpMaskUAV)) ||
        FAILED(m_d11Device5->CreateShaderResourceView(m_d11OutputTexs[0].Get(), nullptr, &m_d11OutputSRVs[0])) ||
        FAILED(m_d11Device5->CreateShaderResourceView(m_d11OutputTexs[1].Get(), nullptr, &m_d11OutputSRVs[1]))) {
        m_status = "Failed creating D3D11 shared resource views";
        ReleaseResources();
        return false;
    }

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC mvDesc{};
    mvDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    mvDesc.Width = width;
    mvDesc.Height = height;
    mvDesc.DepthOrArraySize = 1;
    mvDesc.MipLevels = 1;
    mvDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
    mvDesc.SampleDesc.Count = 1;
    mvDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    D3D12_RESOURCE_DESC uiDesc = mvDesc;
    uiDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;

    if (FAILED(m_d12Device->CreateCommittedResource(
            &heap,
            D3D12_HEAP_FLAG_NONE,
            &mvDesc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            nullptr,
            IID_PPV_ARGS(&m_d12MotionVectors))) ||
        FAILED(m_d12Device->CreateCommittedResource(
            &heap,
            D3D12_HEAP_FLAG_NONE,
            &uiDesc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            nullptr,
            IID_PPV_ARGS(&m_d12UiColorAlpha)))) {
        m_status = "Failed allocating D3D12 MotionVectors / UI buffers";
        ReleaseResources();
        return false;
    }

    m_width = width;
    m_height = height;
    m_zeroBuffersCleared = false;
    m_needInitialRegister = true;
    m_lastUploadedDepthSeq = UINT64_MAX;
    return true;
}

static void BuildWorldToViewForPose(
    double yawRad,
    double pitchRad,
    double posX,
    double posY,
    double posZ,
    std::array<float, 16>& outView) noexcept {

    const double clampedPitch = std::clamp(pitchRad, -1.48, 1.48);
    const double cy = std::cos(yawRad);
    const double sy = std::sin(yawRad);
    const double cp = std::cos(clampedPitch);
    const double sp = std::sin(clampedPitch);

    // Yawed horizontal basis
    const double rx = cy, ry = 0.0, rz = -sy;
    const double fx0 = sy, fz0 = cy;

    // Pitched around right axis
    const double ux = -sp * fx0, uy = cp, uz = -sp * fz0;
    const double fx = cp * fx0, fy = sp, fz = cp * fz0;

    const double dotPR = posX * rx + posY * ry + posZ * rz;
    const double dotPU = posX * ux + posY * uy + posZ * uz;
    const double dotPF = posX * fx + posY * fy + posZ * fz;

    outView = {
        static_cast<float>(rx),     static_cast<float>(ux),     static_cast<float>(fx),     0.0f,
        static_cast<float>(ry),     static_cast<float>(uy),     static_cast<float>(fy),     0.0f,
        static_cast<float>(rz),     static_cast<float>(uz),     static_cast<float>(fz),     0.0f,
        static_cast<float>(-dotPR), static_cast<float>(-dotPU), static_cast<float>(-dotPF), 1.0f
    };
}

void LatewarpBridge::BuildCameraMatrices(
    float gameYawRad,
    float gamePitchRad,
    const Translation3D& gamePos,
    float deltaYawRad,
    float deltaPitchRad,
    const Translation3D& predT,
    float horizontalFovDeg,
    uint32_t width,
    uint32_t height,
    std::array<float, 16>& outSourceView,
    std::array<float, 16>& outTargetView,
    std::array<float, 16>& outProj) noexcept {

    const float clampedFov = std::clamp(horizontalFovDeg, 40.0f, 140.0f);
    const float tanHalfFovX = std::max(std::tan(0.5f * clampedFov * kDegToRad), 0.1f);
    const float aspect = static_cast<float>((std::max)(1u, width)) / static_cast<float>((std::max)(1u, height));
    const float tanHalfFovY = tanHalfFovX / std::max(aspect, 0.25f);

    // Reversed-Z infinite-far LH row-vector projection (v_view * outProj):
    // ndc.z = znear / z_view (1.0 at znear -> 0.0 at infinity), matching DepthInverted = 1.
    outProj = {
        1.0f / tanHalfFovX, 0.0f,               0.0f,       0.0f,
        0.0f,               1.0f / tanHalfFovY, 0.0f,       0.0f,
        0.0f,               0.0f,               0.0f,       1.0f,
        0.0f,               0.0f,               kNearPlane, 0.0f
    };

    const double sx = static_cast<double>(gamePos.tx) * static_cast<double>(kNearPlane * tanHalfFovX);
    const double sy = static_cast<double>(gamePos.ty) * static_cast<double>(kNearPlane * tanHalfFovY);
    const double sz = -static_cast<double>(gamePos.tz) * static_cast<double>(kNearPlane);

    // Source rendered frame world-to-view (continuous cumulative game camera pose across frames)
    BuildWorldToViewForPose(
        static_cast<double>(gameYawRad),
        static_cast<double>(gamePitchRad),
        sx, sy, sz,
        outSourceView);

    // Rotate predicted view-local translation predT by current game camera orientation into world space
    const double cy = std::cos(static_cast<double>(gameYawRad));
    const double syaw = std::sin(static_cast<double>(gameYawRad));
    const double cp = std::cos(static_cast<double>(gamePitchRad));
    const double sp = std::sin(static_cast<double>(gamePitchRad));
    const double localDx = static_cast<double>(predT.tx) * static_cast<double>(kNearPlane * tanHalfFovX);
    const double localDy = static_cast<double>(predT.ty) * static_cast<double>(kNearPlane * tanHalfFovY);
    const double localDz = -static_cast<double>(predT.tz) * static_cast<double>(kNearPlane);

    const double rx = cy, ry = 0.0, rz = -syaw;
    const double fx0 = syaw, fz0 = cy;
    const double ux = -sp * fx0, uy = cp, uz = -sp * fz0;
    const double fx = cp * fx0, fy = sp, fz = cp * fz0;

    const double wx = sx + localDx * rx + localDy * ux + localDz * fx;
    const double wy = sy + localDx * ry + localDy * uy + localDz * fy;
    const double wz = sz + localDx * rz + localDy * uz + localDz * fz;

    BuildWorldToViewForPose(
        static_cast<double>(gameYawRad) + static_cast<double>(deltaYawRad),
        static_cast<double>(gamePitchRad) + static_cast<double>(deltaPitchRad),
        wx, wy, wz,
        outTargetView);
}

bool LatewarpBridge::Evaluate(
    ID3D11DeviceContext* d3d11Ctx,
    ID3D11ComputeShader* prepareCS,
    ID3D11Buffer* prepCB,
    ID3D11SamplerState* linearClampSampler,
    ID3D11ShaderResourceView* frameCurrSRV,
    ID3D11ShaderResourceView* hudMaskSRV,
    ID3D11ShaderResourceView* depthSRV,
    const float uvMin[2],
    const float uvMax[2],
    bool depthValid,
    bool hudMaskEnabled,
    float hudThreshold,
    bool isNewRenderedFrame,
    uint64_t depthSeq,
    float gameYawRad,
    float gamePitchRad,
    const Translation3D& gamePos,
    float deltaYawRad,
    float deltaPitchRad,
    const Translation3D& predT,
    float horizontalFovDeg,
    bool& outRanThisCall) {

    outRanThisCall = false;
    if (!IsReady() || !d3d11Ctx || !prepareCS || !prepCB || !frameCurrSRV) {
        return false;
    }

    if (!m_d12Outputs[0] || !m_d11OutputSRVs[0]) {
        return false;
    }

    const uint32_t outIdx = m_queryCursor % kOutputRingSize;
    ID3D12Resource* d12OutRes = m_d12Outputs[outIdx].Get();

    const bool hudCfgChanged = (hudMaskEnabled != m_lastHudMaskEnabled) ||
                               (std::abs(hudThreshold - m_lastHudThreshold) > 1e-4f);
    const bool needInputPrep = isNewRenderedFrame || m_needInitialRegister ||
                               (depthSeq != m_lastUploadedDepthSeq) || hudCfgChanged;

    bool waitedD11 = false;
    if (needInputPrep) {
        // Ensure any in-flight D3D12 Latewarp pass finishes reading previous inputs before D3D11 overwrites them
        if (m_fenceVal12To11 > 0) {
            m_d11Context4->Wait(m_d12ToD11Fence11.Get(), m_fenceVal12To11);
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(d3d11Ctx->Map(prepCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* cb = static_cast<LatewarpPrepCBData*>(mapped.pData);
            cb->uvMin[0] = uvMin[0];
            cb->uvMin[1] = uvMin[1];
            cb->uvMax[0] = uvMax[0];
            cb->uvMax[1] = uvMax[1];
            cb->outWidth = m_width;
            cb->outHeight = m_height;
            cb->depthValid = (depthValid && depthSRV) ? 1 : 0;
            cb->hudMaskEnabled = (hudMaskEnabled && hudMaskSRV) ? 1 : 0;
            cb->hudThreshold = hudThreshold;
            d3d11Ctx->Unmap(prepCB, 0);
        }

        ID3D11ShaderResourceView* srvs[3] = { frameCurrSRV, hudMaskSRV, depthSRV };
        ID3D11UnorderedAccessView* uavs[3] = {
            m_d11ColorUAV.Get(),
            m_d11DepthUAV.Get(),
            m_d11NoWarpMaskUAV.Get()
        };
        ID3D11SamplerState* samplers[1] = { linearClampSampler };

        d3d11Ctx->CSSetShader(prepareCS, nullptr, 0);
        d3d11Ctx->CSSetConstantBuffers(0, 1, &prepCB);
        d3d11Ctx->CSSetShaderResources(0, 3, srvs);
        d3d11Ctx->CSSetSamplers(0, 1, samplers);
        d3d11Ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
        d3d11Ctx->Dispatch((m_width + 7u) / 8u, (m_height + 7u) / 8u, 1);

        ID3D11ShaderResourceView* nullSrvs[3] = {};
        ID3D11UnorderedAccessView* nullUavs[3] = {};
        d3d11Ctx->CSSetShaderResources(0, 3, nullSrvs);
        d3d11Ctx->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);

        // CRITICAL: flush D3D11 Signal before D3D12 Queue Wait so the kernel submits the signal cleanly
        m_d11Context4->Signal(m_d11ToD12Fence11.Get(), ++m_fenceVal11To12);
        d3d11Ctx->Flush();
        waitedD11 = true;

        m_lastUploadedDepthSeq = depthSeq;
        m_lastHudMaskEnabled = hudMaskEnabled;
        m_lastHudThreshold = hudThreshold;
    }

    const uint32_t slot = m_queryCursor % kQueryRingSize;
    ++m_queryCursor;

    // Wait only if reusing a ring allocator still executing on D3D12; harvest its completed timestamp
    if (m_queryFenceVals[slot] > 0) {
        if (m_d12ToD11Fence12->GetCompletedValue() < m_queryFenceVals[slot] && m_drainEvent) {
            m_d12ToD11Fence12->SetEventOnCompletion(m_queryFenceVals[slot], m_drainEvent);
            WaitForSingleObject(m_drainEvent, 100);
        }
        if (m_tsReadbackBuf && m_timestampFreqHz > 0.0) {
            D3D12_RANGE range{ slot * 2 * sizeof(uint64_t), (slot * 2 + 2) * sizeof(uint64_t) };
            void* ptr = nullptr;
            if (SUCCEEDED(m_tsReadbackBuf->Map(0, &range, &ptr)) && ptr) {
                const auto* ts = reinterpret_cast<const uint64_t*>(ptr) + (slot * 2);
                if (ts[1] > ts[0]) {
                    m_lastGpuMs = static_cast<float>(
                        static_cast<double>(ts[1] - ts[0]) * 1000.0 / m_timestampFreqHz);
                }
                const D3D12_RANGE emptyRange{ 0, 0 };
                m_tsReadbackBuf->Unmap(0, &emptyRange);
            }
        }
    }

    m_cmdAllocs[slot]->Reset();
    m_cmdList->Reset(m_cmdAllocs[slot].Get(), nullptr);

    // One-time clear of pure-D3D12 MotionVectors & UIColorAlpha before first Create/Evaluate
    if (!m_zeroBuffersCleared && m_clearCpuHeap && m_clearGpuHeap) {
        const UINT inc = m_d12Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto cpu0 = m_clearCpuHeap->GetCPUDescriptorHandleForHeapStart();
        auto cpu1 = cpu0;
        cpu1.ptr += inc;
        auto gpu0 = m_clearGpuHeap->GetGPUDescriptorHandleForHeapStart();
        auto gpu1 = gpu0;
        gpu1.ptr += inc;

        D3D12_UNORDERED_ACCESS_VIEW_DESC uavMv{};
        uavMv.Format = DXGI_FORMAT_R16G16_FLOAT;
        uavMv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        m_d12Device->CreateUnorderedAccessView(m_d12MotionVectors.Get(), nullptr, &uavMv, cpu0);

        D3D12_UNORDERED_ACCESS_VIEW_DESC uavUi{};
        uavUi.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        uavUi.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        m_d12Device->CreateUnorderedAccessView(m_d12UiColorAlpha.Get(), nullptr, &uavUi, cpu1);

        ID3D12DescriptorHeap* heaps[] = { m_clearGpuHeap.Get() };
        m_cmdList->SetDescriptorHeaps(1, heaps);
        const float zeros[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        m_cmdList->ClearUnorderedAccessViewFloat(gpu0, cpu0, m_d12MotionVectors.Get(), zeros, 0, nullptr);
        m_cmdList->ClearUnorderedAccessViewFloat(gpu1, cpu1, m_d12UiColorAlpha.Get(), zeros, 0, nullptr);

        TransitionResource(m_cmdList.Get(), m_d12MotionVectors.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        TransitionResource(m_cmdList.Get(), m_d12UiColorAlpha.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        m_zeroBuffersCleared = true;
    }

    TransitionResource(m_cmdList.Get(), m_d12Color.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    TransitionResource(m_cmdList.Get(), m_d12Depth.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    TransitionResource(m_cmdList.Get(), m_d12NoWarpMask.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    TransitionResource(m_cmdList.Get(), d12OutRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    auto* p = m_ngxParams;
    bool createdFeatureNow = false;
    if (!m_ngxFeature || m_featureW != m_width || m_featureH != m_height) {
        if (m_ngxFeature) {
            m_ngx->releaseFeature(m_ngxFeature);
            m_ngxFeature = nullptr;
        }
        p->Set("Latewarp.Output.Width", m_width);
        p->Set("Latewarp.Output.Height", m_height);
        const NVSDK_NGX_Result cr = m_ngx->createFeature(m_cmdList.Get(), NVSDK_NGX_Feature_Reserved15, p, &m_ngxFeature);
        if (!NgxSucceeded(cr) || !m_ngxFeature) {
            char buf[96]{};
            std::snprintf(buf, sizeof(buf), "Latewarp CreateFeature failed (0x%08X)", static_cast<unsigned>(cr));
            m_status = buf;
            AW_LOG_ERROR("LatewarpBridge: %s", m_status.c_str());
            m_cmdList->Close();
            return false;
        }
        m_featureW = m_width;
        m_featureH = m_height;
        createdFeatureNow = true;
    }

    if (m_tsQueryHeap) {
        m_cmdList->EndQuery(m_tsQueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
    }

    std::array<float, 16> sourceView{};
    std::array<float, 16> targetView{};
    std::array<float, 16> proj{};
    BuildCameraMatrices(gameYawRad, gamePitchRad, gamePos, deltaYawRad, deltaPitchRad, predT, horizontalFovDeg, m_width, m_height, sourceView, targetView, proj);

    p->Set("Latewarp.Backbuffer", static_cast<ID3D12Resource*>(m_d12Color.Get()));
    p->Set("Latewarp.HudlessColor", static_cast<ID3D12Resource*>(m_d12Color.Get()));
    p->Set("Latewarp.UIColorAlpha", static_cast<ID3D12Resource*>(m_d12UiColorAlpha.Get()));
    p->Set("Depth", static_cast<ID3D12Resource*>(m_d12Depth.Get()));
    p->Set("MotionVectors", static_cast<ID3D12Resource*>(m_d12MotionVectors.Get()));
    p->Set("Output", static_cast<ID3D12Resource*>(d12OutRes));
    p->Set("Latewarp.NoWarpMask", hudMaskEnabled
        ? static_cast<ID3D12Resource*>(m_d12NoWarpMask.Get())
        : static_cast<ID3D12Resource*>(nullptr));

    auto setFullSubrect = [&](const char* prefix) {
        const std::string base = prefix;
        p->Set((base + ".Subrect.Base.X").c_str(), 0u);
        p->Set((base + ".Subrect.Base.Y").c_str(), 0u);
        p->Set((base + ".Subrect.Width").c_str(), m_width);
        p->Set((base + ".Subrect.Height").c_str(), m_height);
    };
    setFullSubrect("Latewarp.Backbuffer");
    setFullSubrect("Latewarp.HudlessColor");
    setFullSubrect("Latewarp.UIColorAlpha");
    setFullSubrect("Latewarp.Output");
    setFullSubrect("Latewarp.Depth");
    setFullSubrect("Latewarp.MV");
    if (hudMaskEnabled) {
        setFullSubrect("Latewarp.NoWarpMask");
    }

    p->Set("Latewarp.WorldToViewMatrix", static_cast<void*>(targetView.data()));
    p->Set("Latewarp.ViewToClipMatrix", static_cast<void*>(proj.data()));
    p->Set("Latewarp.PrevRenderedWorldToViewMatrix", static_cast<void*>(sourceView.data()));
    p->Set("Latewarp.PrevRenderedViewToClipMatrix", static_cast<void*>(proj.data()));
    p->Set("Latewarp.DepthInverted", 1u);
    p->Set("Latewarp.EvalFlags", 0u);
    p->Set("Latewarp.UsePremultiplyUIAlpha", 0u);

    const bool registerNow = isNewRenderedFrame || m_needInitialRegister || createdFeatureNow;
    if (registerNow) {
        p->Set("Latewarp.IsRenderedFrame", 1u);
        p->Set("Latewarp.FrameID", ++m_frameId);
        const NVSDK_NGX_Result regRes = m_ngx->evaluateFeature(m_cmdList.Get(), m_ngxFeature, p, nullptr);
        if (!NgxSucceeded(regRes)) {
            char buf[96]{};
            std::snprintf(buf, sizeof(buf), "Latewarp Evaluate(reg) failed (0x%08X)", static_cast<unsigned>(regRes));
            m_status = buf;
            AW_LOG_ERROR("LatewarpBridge: %s", m_status.c_str());
            m_cmdList->Close();
            return false;
        }
        D3D12_RESOURCE_BARRIER uavB{};
        uavB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavB.UAV.pResource = d12OutRes;
        m_cmdList->ResourceBarrier(1, &uavB);
        m_needInitialRegister = false;
    }

    p->Set("Latewarp.IsRenderedFrame", 0u);
    p->Set("Latewarp.FrameID", ++m_frameId);
    const NVSDK_NGX_Result evalRes = m_ngx->evaluateFeature(m_cmdList.Get(), m_ngxFeature, p, nullptr);
    if (!NgxSucceeded(evalRes)) {
        char buf[96]{};
        std::snprintf(buf, sizeof(buf), "Latewarp Evaluate(warp) failed (0x%08X)", static_cast<unsigned>(evalRes));
        m_status = buf;
        AW_LOG_ERROR("LatewarpBridge: %s", m_status.c_str());
        m_cmdList->Close();
        return false;
    }

    if (m_tsQueryHeap && m_tsReadbackBuf) {
        m_cmdList->EndQuery(m_tsQueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
        m_cmdList->ResolveQueryData(
            m_tsQueryHeap.Get(),
            D3D12_QUERY_TYPE_TIMESTAMP,
            slot * 2,
            2,
            m_tsReadbackBuf.Get(),
            slot * 2 * sizeof(uint64_t));
    }

    TransitionResource(m_cmdList.Get(), m_d12Color.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    TransitionResource(m_cmdList.Get(), m_d12Depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    TransitionResource(m_cmdList.Get(), m_d12NoWarpMask.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    TransitionResource(m_cmdList.Get(), d12OutRes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);

    if (FAILED(m_cmdList->Close())) {
        return false;
    }

    if (waitedD11) {
        m_d12Queue->Wait(m_d11ToD12Fence12.Get(), m_fenceVal11To12);
    }

    ID3D12CommandList* lists[] = { m_cmdList.Get() };
    m_d12Queue->ExecuteCommandLists(1, lists);

    const uint64_t sigVal = ++m_fenceVal12To11;
    m_d12Queue->Signal(m_d12ToD11Fence12.Get(), sigVal);
    m_queryFenceVals[slot] = sigVal;
    m_activeOutIdx = outIdx;

    // GPU-side D3D11 wait (zero CPU stall) before PSReproject reads OutputSRV()
    m_d11Context4->Wait(m_d12ToD11Fence11.Get(), sigVal);

    outRanThisCall = true;
    return true;
}

} // namespace asyncwarp
