// LatewarpInterop.hlsl
// Converts AsyncWarp D3D11 textures (FrameCurr, HudMask, AI Depth) into
// zero-copy D3D11<->D3D12 shared textures for NVIDIA Latewarp (Mode 4).

cbuffer LatewarpPrepCB : register(b0)
{
    float2 uvMin;
    float2 uvMax;
    uint   outWidth;
    uint   outHeight;
    int    depthValid;
    int    hudMaskEnabled;
    float  hudThreshold;
    float3 pad0;
};

Texture2D<float4>           gFrameCurr      : register(t0);
Texture2D<float>            gHudMask        : register(t1);
Texture2D<float>            gDepthTex       : register(t2);

RWTexture2D<unorm float4>   gOutColor       : register(u0); // R8G8B8A8_UNORM
RWTexture2D<float>          gOutDepth       : register(u1); // R32_FLOAT (reversed-Z: 1=near, 0=far)
RWTexture2D<unorm float>    gOutNoWarpMask  : register(u2); // R8_UNORM (1=pin UI/HUD)

SamplerState                gLinearClamp    : register(s0);

[numthreads(8, 8, 1)]
void CSPrepareLatewarpInputs(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= outWidth || tid.y >= outHeight)
        return;

    float2 uv01 = (float2(tid.xy) + 0.5) / float2(outWidth, outHeight);
    float2 srcUV = lerp(uvMin, uvMax, uv01);

    float4 col = gFrameCurr.SampleLevel(gLinearClamp, srcUV, 0);
    col.a = 1.0;
    gOutColor[tid.xy] = saturate(col);

    // DepthAnythingV2 outputs normalized inverse depth in [0.02, 1.0] (1=near, 0=far),
    // matching reversed-Z Latewarp.DepthInverted = 1 with Proj[3][2] = znear.
    float d = 0.15;
    if (depthValid != 0)
    {
        d = gDepthTex.SampleLevel(gLinearClamp, uv01, 0);
        if (!isfinite(d))
            d = 0.15;
    }
    gOutDepth[tid.xy] = clamp(d, 0.02, 1.0);

    float noWarp = 0.0;
    if (hudMaskEnabled != 0)
    {
        float m = gHudMask.SampleLevel(gLinearClamp, uv01, 0);
        noWarp = smoothstep(hudThreshold - 0.04, hudThreshold + 0.04, m);
    }
    gOutNoWarpMask[tid.xy] = saturate(noWarp);
}
