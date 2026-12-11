// AsyncWarpTestScene: Standalone configurable-FPS 3D test room with static HUD
// for deterministic benchmarking of AsyncWarp's 3DoF warp, optical flow auto-calibration,
// HUD persistence mask, menu auto-pause, and edge gap filling.

#include <Windows.h>
#include <DirectXMath.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

using namespace DirectX;
using Microsoft::WRL::ComPtr;

constexpr float kDegToRad = 0.017453292519943295f;

const char* kSceneHlsl = R"(
cbuffer SceneCB : register(b0)
{
    float4x4 worldViewProj;
    float4x4 worldMat;
    float4   tintColor;
    float    texScale;
    float3   pad0;
};

struct VSIn
{
    float3 pos : POSITION;
    float3 nrm : NORMAL;
    float2 uv  : TEXCOORD0;
};

struct VSOut
{
    float4 pos   : SV_Position;
    float3 worldNrm : NORMAL;
    float2 uv    : TEXCOORD0;
};

VSOut VSMain(VSIn i)
{
    VSOut o;
    o.pos = mul(float4(i.pos, 1.0), worldViewProj);
    o.worldNrm = mul(float4(i.nrm, 0.0), worldMat).xyz;
    o.uv = i.uv * texScale;
    return o;
}

float4 PSMain(VSOut i) : SV_Target
{
    float2 g = frac(i.uv);
    float checker = ((floor(i.uv.x) + floor(i.uv.y)) % 2.0 == 0.0) ? 1.0 : 0.72;
    float lineX = (g.x < 0.05 || g.x > 0.95) ? 1.0 : 0.0;
    float lineY = (g.y < 0.05 || g.y > 0.95) ? 1.0 : 0.0;
    float grid = max(lineX, lineY);

    float3 N = normalize(i.worldNrm);
    float3 L = normalize(float3(0.45, 0.82, -0.35));
    float ndl = saturate(dot(N, L)) * 0.65 + 0.35;

    float3 base = tintColor.rgb * checker * ndl;
    float3 col = lerp(base, float3(0.95, 0.97, 1.0), grid * 0.35);
    return float4(col, 1.0);
}
)";

struct Vertex {
    XMFLOAT3 pos;
    XMFLOAT3 nrm;
    XMFLOAT2 uv;
};

struct alignas(16) SceneCB {
    XMFLOAT4X4 worldViewProj;
    XMFLOAT4X4 worldMat;
    XMFLOAT4 tintColor;
    float texScale;
    float pad[3];
};

struct AppState {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain> swapChain;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11Texture2D> depthTex;
    ComPtr<ID3D11DepthStencilView> dsv;

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11Buffer> vb;
    ComPtr<ID3D11Buffer> ib;
    ComPtr<ID3D11Buffer> cb;
    UINT indexCount = 0;

    HWND hwnd = nullptr;
    uint32_t width = 1280;
    uint32_t height = 720;

    // Camera & input
    float camX = 0.0f;
    float camY = 1.7f;
    float camZ = -6.0f;
    float yawDeg = 0.0f;
    float pitchDeg = 0.0f;

    float horizontalFovDeg = 90.0f;
    float degPerCount = 0.050f;
    int targetFps = 30;
    bool autoPan = false;
    bool showSettings = true;
    bool cursorLocked = false;
    bool borderless = false;
    RECT savedWindowRect{};
    DWORD savedStyle = 0;

    float measuredFps = 30.0f;
    bool exitRequested = false;
};

int64_t QpcNow() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

int64_t QpcFreq() {
    static const int64_t f = []() {
        LARGE_INTEGER li{};
        QueryPerformanceFrequency(&li);
        return li.QuadPart > 0 ? li.QuadPart : 10'000'000LL;
    }();
    return f;
}

void SetCursorLock(AppState& app, bool lock) {
    if (app.cursorLocked == lock) return;
    app.cursorLocked = lock;
    if (lock) {
        RECT r{};
        GetClientRect(app.hwnd, &r);
        POINT center{ (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
        ClientToScreen(app.hwnd, &center);
        RECT tiny{ center.x - 2, center.y - 2, center.x + 2, center.y + 2 };
        ClipCursor(&tiny);
        while (ShowCursor(FALSE) >= 0) {}
    } else {
        ClipCursor(nullptr);
        while (ShowCursor(TRUE) < 0) {}
    }
}

void ToggleBorderless(AppState& app) {
    SetCursorLock(app, false);
    if (!app.borderless) {
        app.savedStyle = static_cast<DWORD>(GetWindowLongPtrW(app.hwnd, GWL_STYLE));
        GetWindowRect(app.hwnd, &app.savedWindowRect);
        HMONITOR mon = MonitorFromWindow(app.hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(mon, &mi);
        SetWindowLongPtrW(app.hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(app.hwnd, HWND_TOP,
                     mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        app.borderless = true;
    } else {
        SetWindowLongPtrW(app.hwnd, GWL_STYLE, app.savedStyle);
        SetWindowPos(app.hwnd, nullptr,
                     app.savedWindowRect.left, app.savedWindowRect.top,
                     app.savedWindowRect.right - app.savedWindowRect.left,
                     app.savedWindowRect.bottom - app.savedWindowRect.top,
                     SWP_FRAMECHANGED | SWP_NOZORDER | SWP_SHOWWINDOW);
        app.borderless = false;
    }
}

void CreateRenderTargets(AppState& app) {
    app.rtv.Reset();
    app.dsv.Reset();
    app.depthTex.Reset();

    ComPtr<ID3D11Texture2D> bb;
    if (SUCCEEDED(app.swapChain->GetBuffer(0, IID_PPV_ARGS(&bb)))) {
        D3D11_TEXTURE2D_DESC bbd{};
        bb->GetDesc(&bbd);
        app.width = bbd.Width;
        app.height = bbd.Height;
        app.device->CreateRenderTargetView(bb.Get(), nullptr, &app.rtv);

        D3D11_TEXTURE2D_DESC dd{};
        dd.Width = bbd.Width;
        dd.Height = bbd.Height;
        dd.MipLevels = 1;
        dd.ArraySize = 1;
        dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dd.SampleDesc.Count = 1;
        dd.Usage = D3D11_USAGE_DEFAULT;
        dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        if (SUCCEEDED(app.device->CreateTexture2D(&dd, nullptr, &app.depthTex))) {
            app.device->CreateDepthStencilView(app.depthTex.Get(), nullptr, &app.dsv);
        }
    }
}

bool InitD3D(AppState& app) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = app.width;
    sd.BufferDesc.Height = app.height;
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = app.hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL fl;
    if (FAILED(D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            nullptr, 0, D3D11_SDK_VERSION, &sd,
            &app.swapChain, &app.device, &fl, &app.context))) {
        return false;
    }
    CreateRenderTargets(app);

    ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    if (FAILED(D3DCompile(kSceneHlsl, std::strlen(kSceneHlsl), "Scene.hlsl", nullptr, nullptr,
                          "VSMain", "vs_5_0", 0, 0, &vsBlob, &errBlob))) return false;
    if (FAILED(D3DCompile(kSceneHlsl, std::strlen(kSceneHlsl), "Scene.hlsl", nullptr, nullptr,
                          "PSMain", "ps_5_0", 0, 0, &psBlob, &errBlob))) return false;

    app.device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &app.vs);
    app.device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &app.ps);

    const D3D11_INPUT_ELEMENT_DESC ilDesc[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    app.device->CreateInputLayout(ilDesc, 3, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &app.layout);

    // Unit cube [-0.5 .. +0.5]
    const Vertex verts[] = {
        // +Z front
        {{-0.5f,-0.5f, 0.5f},{0,0,1},{0,1}}, {{ 0.5f,-0.5f, 0.5f},{0,0,1},{1,1}},
        {{ 0.5f, 0.5f, 0.5f},{0,0,1},{1,0}}, {{-0.5f, 0.5f, 0.5f},{0,0,1},{0,0}},
        // -Z back
        {{ 0.5f,-0.5f,-0.5f},{0,0,-1},{0,1}}, {{-0.5f,-0.5f,-0.5f},{0,0,-1},{1,1}},
        {{-0.5f, 0.5f,-0.5f},{0,0,-1},{1,0}}, {{ 0.5f, 0.5f,-0.5f},{0,0,-1},{0,0}},
        // +X right
        {{ 0.5f,-0.5f, 0.5f},{1,0,0},{0,1}}, {{ 0.5f,-0.5f,-0.5f},{1,0,0},{1,1}},
        {{ 0.5f, 0.5f,-0.5f},{1,0,0},{1,0}}, {{ 0.5f, 0.5f, 0.5f},{1,0,0},{0,0}},
        // -X left
        {{-0.5f,-0.5f,-0.5f},{-1,0,0},{0,1}}, {{-0.5f,-0.5f, 0.5f},{-1,0,0},{1,1}},
        {{-0.5f, 0.5f, 0.5f},{-1,0,0},{1,0}}, {{-0.5f, 0.5f,-0.5f},{-1,0,0},{0,0}},
        // +Y top
        {{-0.5f, 0.5f, 0.5f},{0,1,0},{0,1}}, {{ 0.5f, 0.5f, 0.5f},{0,1,0},{1,1}},
        {{ 0.5f, 0.5f,-0.5f},{0,1,0},{1,0}}, {{-0.5f, 0.5f,-0.5f},{0,1,0},{0,0}},
        // -Y bottom
        {{-0.5f,-0.5f,-0.5f},{0,-1,0},{0,1}}, {{ 0.5f,-0.5f,-0.5f},{0,-1,0},{1,1}},
        {{ 0.5f,-0.5f, 0.5f},{0,-1,0},{1,0}}, {{-0.5f,-0.5f, 0.5f},{0,-1,0},{0,0}},
    };
    const uint16_t indices[] = {
         0,1,2, 0,2,3,       4,5,6, 4,6,7,
         8,9,10, 8,10,11,   12,13,14, 12,14,15,
        16,17,18, 16,18,19, 20,21,22, 20,22,23
    };
    app.indexCount = ARRAYSIZE(indices);

    D3D11_BUFFER_DESC vbd{};
    vbd.ByteWidth = sizeof(verts);
    vbd.Usage = D3D11_USAGE_IMMUTABLE;
    vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vsd{ verts, 0, 0 };
    app.device->CreateBuffer(&vbd, &vsd, &app.vb);

    D3D11_BUFFER_DESC ibd{};
    ibd.ByteWidth = sizeof(indices);
    ibd.Usage = D3D11_USAGE_IMMUTABLE;
    ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA isd{ indices, 0, 0 };
    app.device->CreateBuffer(&ibd, &isd, &app.ib);

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(SceneCB);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    app.device->CreateBuffer(&cbd, nullptr, &app.cb);

    return true;
}

void DrawBox(
    AppState& app,
    const XMMATRIX& viewProj,
    XMFLOAT3 pos,
    XMFLOAT3 scale,
    XMFLOAT4 color,
    float texScale,
    float rotY = 0.0f) {

    XMMATRIX world = XMMatrixScaling(scale.x, scale.y, scale.z) *
                     XMMatrixRotationY(rotY) *
                     XMMatrixTranslation(pos.x, pos.y, pos.z);
    XMMATRIX wvp = world * viewProj;

    SceneCB data{};
    XMStoreFloat4x4(&data.worldViewProj, XMMatrixTranspose(wvp));
    XMStoreFloat4x4(&data.worldMat, XMMatrixTranspose(world));
    data.tintColor = color;
    data.texScale = texScale;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(app.context->Map(app.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        std::memcpy(mapped.pData, &data, sizeof(data));
        app.context->Unmap(app.cb.Get(), 0);
    }
    app.context->DrawIndexed(app.indexCount, 0, 0);
}

void DrawStaticHud(const AppState& app, float timeSec) {
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const float w = static_cast<float>(app.width);
    const float h = static_cast<float>(app.height);
    const float cx = w * 0.5f;
    const float cy = h * 0.5f;

    // 1. Crisp static crosshair
    dl->AddLine(ImVec2(cx - 12, cy), ImVec2(cx - 4, cy), IM_COL32(0, 0, 0, 220), 3.0f);
    dl->AddLine(ImVec2(cx + 4, cy), ImVec2(cx + 12, cy), IM_COL32(0, 0, 0, 220), 3.0f);
    dl->AddLine(ImVec2(cx, cy - 12), ImVec2(cx, cy - 4), IM_COL32(0, 0, 0, 220), 3.0f);
    dl->AddLine(ImVec2(cx, cy + 4), ImVec2(cx, cy + 12), IM_COL32(0, 0, 0, 220), 3.0f);
    dl->AddLine(ImVec2(cx - 11, cy), ImVec2(cx - 5, cy), IM_COL32(255, 255, 255, 255), 1.5f);
    dl->AddLine(ImVec2(cx + 5, cy), ImVec2(cx + 11, cy), IM_COL32(255, 255, 255, 255), 1.5f);
    dl->AddLine(ImVec2(cx, cy - 11), ImVec2(cx, cy - 5), IM_COL32(255, 255, 255, 255), 1.5f);
    dl->AddLine(ImVec2(cx, cy + 5), ImVec2(cx, cy + 11), IM_COL32(255, 255, 255, 255), 1.5f);

    // 2. Top-left Radar / Minimap HUD
    dl->AddRectFilled(ImVec2(24, 24), ImVec2(174, 174), IM_COL32(15, 22, 32, 225), 6.0f);
    dl->AddRect(ImVec2(24, 24), ImVec2(174, 174), IM_COL32(80, 170, 255, 240), 6.0f, 0, 2.0f);
    dl->AddCircle(ImVec2(99, 99), 52.0f, IM_COL32(60, 110, 160, 180), 32, 1.5f);
    dl->AddCircleFilled(ImVec2(99, 99), 4.5f, IM_COL32(60, 240, 120, 255));
    const float rad = app.yawDeg * kDegToRad;
    dl->AddLine(ImVec2(99, 99), ImVec2(99 + std::sin(rad) * 32.0f, 99 - std::cos(rad) * 32.0f),
                IM_COL32(255, 220, 70, 255), 2.0f);
    dl->AddText(ImVec2(34, 30), IM_COL32(210, 230, 255, 255), "RADAR");

    // 3. Bottom-left Health / Armor HUD bars
    dl->AddRectFilled(ImVec2(24, h - 98), ImVec2(280, h - 24), IM_COL32(15, 20, 28, 225), 6.0f);
    dl->AddRect(ImVec2(24, h - 98), ImVec2(280, h - 24), IM_COL32(90, 100, 120, 220), 6.0f, 0, 1.5f);
    dl->AddText(ImVec2(36, h - 90), IM_COL32(235, 240, 245, 255), "HP  100");
    dl->AddRectFilled(ImVec2(105, h - 88), ImVec2(266, h - 74), IM_COL32(40, 220, 110, 255), 3.0f);
    dl->AddText(ImVec2(36, h - 56), IM_COL32(235, 240, 245, 255), "ARM  75");
    dl->AddRectFilled(ImVec2(105, h - 54), ImVec2(226, h - 40), IM_COL32(65, 165, 255, 255), 3.0f);

    // 4. Top-right FPS / Status badge
    char fpsStr[96];
    snprintf(fpsStr, sizeof(fpsStr), "GAME FPS: %.1f (Cap %d)", app.measuredFps, app.targetFps);
    dl->AddRectFilled(ImVec2(w - 255, 24), ImVec2(w - 24, 62), IM_COL32(15, 20, 28, 225), 6.0f);
    dl->AddRect(ImVec2(w - 255, 24), ImVec2(w - 24, 62), IM_COL32(255, 185, 50, 230), 6.0f, 0, 1.5f);
    dl->AddText(ImVec2(w - 242, 35), IM_COL32(255, 220, 90, 255), fpsStr);

    // Hint strip when unlocked
    if (!app.cursorLocked) {
        dl->AddText(ImVec2(cx - 175.0f, h - 36.0f), IM_COL32(235, 235, 240, 230),
                    "Click 3D viewport to lock mouse | ESC/TAB unlock | F1 Auto-Pan | F11 Borderless");
    }
    (void)timeSec;
}

LRESULT CALLBACK SceneWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<AppState*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
    if (app && !app->cursorLocked) {
        if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
            return TRUE;
    }

    switch (msg) {
    case WM_SIZE:
        if (app && app->device && wParam != SIZE_MINIMIZED) {
            app->rtv.Reset();
            app->dsv.Reset();
            app->depthTex.Reset();
            app->swapChain->ResizeBuffers(0, LOWORD(lParam), HIWORD(lParam), DXGI_FORMAT_UNKNOWN, 0);
            CreateRenderTargets(*app);
        }
        return 0;
    case WM_INPUT:
        if (app && app->cursorLocked) {
            alignas(8) uint8_t buf[128];
            UINT sz = sizeof(buf);
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, buf, &sz, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1)) {
                const auto* raw = reinterpret_cast<const RAWINPUT*>(buf);
                if (raw->header.dwType == RIM_TYPEMOUSE && !(raw->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                    app->yawDeg += static_cast<float>(raw->data.mouse.lLastX) * app->degPerCount;
                    app->pitchDeg = std::clamp(
                        app->pitchDeg - static_cast<float>(raw->data.mouse.lLastY) * app->degPerCount,
                        -85.0f, 85.0f);
                }
            }
        }
        return 0;
    case WM_LBUTTONDOWN:
        if (app && !app->cursorLocked) {
            if (!ImGui::GetIO().WantCaptureMouse) {
                SetCursorLock(*app, true);
            }
        }
        return 0;
    case WM_KEYDOWN:
        if (app) {
            if (wParam == VK_ESCAPE || wParam == VK_TAB) {
                SetCursorLock(*app, false);
            } else if (wParam == VK_F1) {
                app->autoPan = !app->autoPan;
            } else if (wParam == VK_F2) {
                app->showSettings = !app->showSettings;
            } else if (wParam == VK_F11) {
                ToggleBorderless(*app);
            }
        }
        return 0;
    case WM_KILLFOCUS:
        if (app) SetCursorLock(*app, false);
        return 0;
    case WM_DESTROY:
        if (app) {
            SetCursorLock(*app, false);
            app->exitRequested = true;
        }
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    timeBeginPeriod(1);

    AppState app{};

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--auto-pan") == 0) {
            app.autoPan = true;
        } else if (wcscmp(argv[i], L"--fps") == 0 && i + 1 < argc) {
            app.targetFps = std::clamp(_wtoi(argv[i + 1]), 10, 300);
        }
    }
    if (argv) LocalFree(argv);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = SceneWndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"AsyncWarp_TestScene";
    RegisterClassExW(&wc);

    RECT wr{ 0, 0, static_cast<LONG>(app.width), static_cast<LONG>(app.height) };
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
    app.hwnd = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"AsyncWarp Test Scene (30 FPS Synthetic Room)",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT,
        wr.right - wr.left, wr.bottom - wr.top,
        nullptr, nullptr, hInstance, nullptr);

    if (!app.hwnd) {
        timeEndPeriod(1);
        return 1;
    }
    SetWindowLongPtrW(app.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&app));

    if (!InitD3D(app)) {
        DestroyWindow(app.hwnd);
        timeEndPeriod(1);
        return 1;
    }

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01;
    rid.usUsage = 0x02;
    rid.dwFlags = 0;
    rid.hwndTarget = app.hwnd;
    RegisterRawInputDevices(&rid, 1, sizeof(rid));

    ShowWindow(app.hwnd, SW_SHOWDEFAULT);
    UpdateWindow(app.hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::StyleColorsDark();
    ImGui_ImplWin32_Init(app.hwnd);
    ImGui_ImplDX11_Init(app.device.Get(), app.context.Get());

    const int64_t startQpc = QpcNow();
    int64_t prevQpc = startQpc;
    int64_t fpsWinQpc = startQpc;
    uint32_t frameCounter = 0;

    MSG msg{};
    while (!app.exitRequested) {
        const int64_t frameStartQpc = QpcNow();
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) app.exitRequested = true;
        }
        if (app.exitRequested) break;

        const float dtSec = static_cast<float>(static_cast<double>(frameStartQpc - prevQpc) / static_cast<double>(QpcFreq()));
        prevQpc = frameStartQpc;
        const float timeSec = static_cast<float>(static_cast<double>(frameStartQpc - startQpc) / static_cast<double>(QpcFreq()));

        // Keep cursor centered while locked so raw input never hits edges
        if (app.cursorLocked) {
            RECT r{};
            GetClientRect(app.hwnd, &r);
            POINT center{ (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
            ClientToScreen(app.hwnd, &center);
            SetCursorPos(center.x, center.y);
        }

        // WASD camera movement + optional auto-pan
        if (app.autoPan) {
            app.yawDeg = std::sin(timeSec * 0.9f) * 35.0f;
            app.pitchDeg = std::sin(timeSec * 0.6f) * 8.0f;
        }

        const float yawR = app.yawDeg * kDegToRad;
        const float pitchR = app.pitchDeg * kDegToRad;
        const float cosP = std::cos(pitchR);
        XMVECTOR forward = XMVectorSet(std::sin(yawR) * cosP, std::sin(pitchR), std::cos(yawR) * cosP, 0.0f);
        XMVECTOR right = XMVectorSet(std::cos(yawR), 0.0f, -std::sin(yawR), 0.0f);
        XMVECTOR pos = XMVectorSet(app.camX, app.camY, app.camZ, 1.0f);

        if (GetForegroundWindow() == app.hwnd) {
            const float moveSpeed = 5.5f * dtSec;
            if (GetAsyncKeyState('W') & 0x8000) pos = XMVectorAdd(pos, XMVectorScale(forward, moveSpeed));
            if (GetAsyncKeyState('S') & 0x8000) pos = XMVectorSubtract(pos, XMVectorScale(forward, moveSpeed));
            if (GetAsyncKeyState('D') & 0x8000) pos = XMVectorAdd(pos, XMVectorScale(right, moveSpeed));
            if (GetAsyncKeyState('A') & 0x8000) pos = XMVectorSubtract(pos, XMVectorScale(right, moveSpeed));
            XMFLOAT3 p3{};
            XMStoreFloat3(&p3, pos);
            app.camX = std::clamp(p3.x, -12.0f, 12.0f);
            app.camZ = std::clamp(p3.z, -12.0f, 12.0f);
            pos = XMVectorSet(app.camX, app.camY, app.camZ, 1.0f);
        }

        const float aspect = static_cast<float>(app.width) / static_cast<float>((std::max)(1u, app.height));
        const float vFov = 2.0f * std::atan(std::tan(0.5f * app.horizontalFovDeg * kDegToRad) / (std::max)(aspect, 0.25f));
        XMMATRIX view = XMMatrixLookToLH(pos, forward, XMVectorSet(0, 1, 0, 0));
        XMMATRIX proj = XMMatrixPerspectiveFovLH(vFov, aspect, 0.1f, 200.0f);
        XMMATRIX viewProj = view * proj;

        const float clearCol[4] = { 0.08f, 0.11f, 0.17f, 1.0f };
        ID3D11RenderTargetView* rtv = app.rtv.Get();
        app.context->OMSetRenderTargets(1, &rtv, app.dsv.Get());
        app.context->ClearRenderTargetView(rtv, clearCol);
        app.context->ClearDepthStencilView(app.dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);

        D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(app.width), static_cast<float>(app.height), 0.0f, 1.0f };
        app.context->RSSetViewports(1, &vp);
        app.context->IASetInputLayout(app.layout.Get());
        UINT stride = sizeof(Vertex);
        UINT offset = 0;
        ID3D11Buffer* vbs[] = { app.vb.Get() };
        app.context->IASetVertexBuffers(0, 1, vbs, &stride, &offset);
        app.context->IASetIndexBuffer(app.ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        app.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        app.context->VSSetShader(app.vs.Get(), nullptr, 0);
        app.context->PSSetShader(app.ps.Get(), nullptr, 0);
        ID3D11Buffer* cbs[] = { app.cb.Get() };
        app.context->VSSetConstantBuffers(0, 1, cbs);
        app.context->PSSetConstantBuffers(0, 1, cbs);

        // Floor, ceiling & perimeter room walls
        DrawBox(app, viewProj, { 0, -0.25f, 0 }, { 32, 0.5f, 32 }, { 0.30f, 0.36f, 0.44f, 1 }, 16.0f);
        DrawBox(app, viewProj, { 0, 8.25f, 0 }, { 32, 0.5f, 32 }, { 0.18f, 0.22f, 0.28f, 1 }, 12.0f);
        DrawBox(app, viewProj, { 0, 4.0f, 16.0f }, { 32, 8.0f, 0.5f }, { 0.42f, 0.46f, 0.55f, 1 }, 8.0f);
        DrawBox(app, viewProj, { 0, 4.0f, -16.0f }, { 32, 8.0f, 0.5f }, { 0.42f, 0.46f, 0.55f, 1 }, 8.0f);
        DrawBox(app, viewProj, { 16.0f, 4.0f, 0 }, { 0.5f, 8.0f, 32 }, { 0.35f, 0.45f, 0.56f, 1 }, 8.0f);
        DrawBox(app, viewProj, { -16.0f, 4.0f, 0 }, { 0.5f, 8.0f, 32 }, { 0.35f, 0.45f, 0.56f, 1 }, 8.0f);

        // 8 Colored architectural pillars
        const XMFLOAT4 pillarCols[4] = {
            { 0.90f, 0.32f, 0.25f, 1 },
            { 0.25f, 0.78f, 0.45f, 1 },
            { 0.25f, 0.58f, 0.95f, 1 },
            { 0.92f, 0.74f, 0.22f, 1 }
        };
        for (int i = 0; i < 8; ++i) {
            const float ang = static_cast<float>(i) * (XM_2PI / 8.0f);
            const float rx = std::cos(ang) * 9.5f;
            const float rz = std::sin(ang) * 9.5f;
            DrawBox(app, viewProj, { rx, 4.0f, rz }, { 1.4f, 8.0f, 1.4f }, pillarCols[i % 4], 4.0f);
        }

        // Orbiting cubes for motion contrast
        for (int i = 0; i < 4; ++i) {
            const float a = timeSec * 1.1f + static_cast<float>(i) * XM_PIDIV2;
            const float ox = std::cos(a) * 4.5f;
            const float oz = std::sin(a) * 4.5f + 2.0f;
            const float oy = 2.1f + std::sin(timeSec * 2.0f + static_cast<float>(i)) * 0.6f;
            DrawBox(app, viewProj, { ox, oy, oz }, { 1.1f, 1.1f, 1.1f }, { 0.95f, 0.48f, 0.18f, 1 }, 2.0f, a);
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        DrawStaticHud(app, timeSec);

        if (app.showSettings && !app.cursorLocked) {
            ImGui::SetNextWindowPos(ImVec2(24.0f, 190.0f), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowSize(ImVec2(320.0f, 250.0f), ImGuiCond_FirstUseEver);
            if (ImGui::Begin("Test Scene Controls (F2 Hide)")) {
                ImGui::SliderInt("FPS Cap (0=Uncapped)", &app.targetFps, 0, 240);
                if (ImGui::Button("20 FPS")) app.targetFps = 20;
                ImGui::SameLine();
                if (ImGui::Button("30 FPS")) app.targetFps = 30;
                ImGui::SameLine();
                if (ImGui::Button("60 FPS")) app.targetFps = 60;
                ImGui::SameLine();
                if (ImGui::Button("120")) app.targetFps = 120;

                ImGui::SliderFloat("Horizontal FOV", &app.horizontalFovDeg, 60.0f, 120.0f, "%.1f deg");
                ImGui::SliderFloat("Sensitivity (deg/cnt)", &app.degPerCount, 0.005f, 0.150f, "%.4f");
                ImGui::Checkbox("Auto-Pan Camera (F1)", &app.autoPan);
                if (ImGui::Button("Lock Mouse & Play")) {
                    SetCursorLock(app, true);
                }
                ImGui::SameLine();
                if (ImGui::Button("Borderless (F11)")) {
                    ToggleBorderless(app);
                }
            }
            ImGui::End();
        }

        ImGui::Render();
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        app.swapChain->Present(0, 0);

        // Accurate hybrid Sleep + QPC spin-wait frame pacing (defaults to 30 FPS)
        if (app.targetFps > 0) {
            const double targetTicks = static_cast<double>(QpcFreq()) / static_cast<double>(app.targetFps);
            const int64_t deadline = frameStartQpc + static_cast<int64_t>(targetTicks);
            for (;;) {
                const int64_t now = QpcNow();
                if (now >= deadline) break;
                const double remMs = static_cast<double>(deadline - now) * 1000.0 / static_cast<double>(QpcFreq());
                if (remMs > 2.5) Sleep(1);
                else YieldProcessor();
            }
        }

        ++frameCounter;
        const int64_t nowQpc = QpcNow();
        const double winSec = static_cast<double>(nowQpc - fpsWinQpc) / static_cast<double>(QpcFreq());
        if (winSec >= 0.4) {
            app.measuredFps = static_cast<float>(static_cast<double>(frameCounter) / winSec);
            frameCounter = 0;
            fpsWinQpc = nowQpc;
        }
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    DestroyWindow(app.hwnd);
    timeEndPeriod(1);
    return 0;
}
