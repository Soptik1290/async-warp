// InpaintPullPush.hlsl
// Reflex 2-style 5-level GPU Pull-Push inpainting pyramid for uncovered edge/HUD-hole pixels

cbuffer InpaintCB : register(b0)
{
    uint2 dstSize;
    uint2 srcSize;
};

Texture2D<float4>   gSrcTex      : register(t0);
Texture2D<float4>   gFineIn      : register(t1);
SamplerState        gLinearClamp : register(s0);

RWTexture2D<float4> gDstTex      : register(u0);

[numthreads(8, 8, 1)]
void CSPullDown(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= dstSize.x || dtid.y >= dstSize.y)
        return;

    int2 base = int2(dtid.xy) * 2;
    int2 maxSrc = int2((int)srcSize.x - 1, (int)srcSize.y - 1);

    float3 sumRgb = float3(0.0, 0.0, 0.0);
    float count = 0.0;

    [unroll]
    for (int oy = 0; oy <= 1; ++oy)
    {
        [unroll]
        for (int ox = 0; ox <= 1; ++ox)
        {
            int2 p = clamp(base + int2(ox, oy), int2(0, 0), maxSrc);
            float4 s = gSrcTex.Load(int3(p, 0));
            if (s.a > 0.5)
            {
                sumRgb += s.rgb;
                count += 1.0;
            }
        }
    }

    if (count > 0.0)
    {
        gDstTex[dtid.xy] = float4(sumRgb / count, 1.0);
    }
    else
    {
        gDstTex[dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
    }
}

[numthreads(8, 8, 1)]
void CSPushUp(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= dstSize.x || dtid.y >= dstSize.y)
        return;

    float4 fine = gFineIn.Load(int3(dtid.xy, 0));
    if (fine.a > 0.5)
    {
        gDstTex[dtid.xy] = fine;
        return;
    }

    float2 uv = (float2(dtid.xy) + 0.5) / float2(dstSize);
    float4 coarse = gSrcTex.SampleLevel(gLinearClamp, uv, 0);
    if (coarse.a > 0.01)
    {
        // Un-premultiply by coarse.a so invalid (0,0,0,0) neighbors never darken inpainted pixels
        gDstTex[dtid.xy] = float4(saturate(coarse.rgb / coarse.a), 1.0);
    }
    else
    {
        gDstTex[dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
    }
}
