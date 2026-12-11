// HistoryRing.hlsl
// Pass D: Reflex 2-style 6-frame History Ring Buffer slice writer (zero generational resampling blur)

cbuffer HistoryRingCB : register(b0)
{
    float2 uvMin;
    float2 uvMax;
    uint   ringW;
    uint   ringH;
    uint   writeSlice;
    float  hudMaskEnabled;
};

Texture2D<float4>         gFrameCurr   : register(t0);
Texture2D<float>          gHudMask     : register(t1);
SamplerState              gLinearClamp : register(s0);

RWTexture2DArray<float4>  gHistoryRing : register(u0);

[numthreads(8, 8, 1)]
void CSWriteHistorySlice(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= ringW || dtid.y >= ringH)
        return;

    float2 uv01 = (float2(dtid.xy) + 0.5) / float2(ringW, ringH);
    float2 sampleUV = lerp(uvMin, uvMax, uv01);
    float3 rgb = gFrameCurr.SampleLevel(gLinearClamp, sampleUV, 0).rgb;

    float alpha = 1.0;
    if (hudMaskEnabled > 0.5)
    {
        float hud = gHudMask.SampleLevel(gLinearClamp, uv01, 0);
        // Strictly reject HUD pixels from history ring alpha so baked HUD never bleeds into gaps
        alpha = saturate(1.0 - smoothstep(0.25, 0.45, hud));
    }

    gHistoryRing[uint3(dtid.xy, writeSlice)] = float4(rgb, alpha);
}
