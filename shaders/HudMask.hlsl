// HudMask.hlsl
// Pass C: Temporal persistence HUD masking + 5x5 dilation & feathering

cbuffer HudMaskCB : register(b0)
{
    float2 uvMin;
    float2 uvMax;
    float  frameDeltaYaw;    // radians camera turned right between FramePrev -> FrameCurr
    float  frameDeltaPitch;  // radians camera pitched up between FramePrev -> FrameCurr
    float  tanHalfFovX;
    float  tanHalfFovY;
    uint   maskW;
    uint   maskH;
    float  motionActive;     // 1.0 when camera moved enough to separate static HUD from moving world
    float  pad0;
};

Texture2D<float4>   gFrameCurr    : register(t0);
Texture2D<float4>   gFramePrev    : register(t1);
Texture2D<float>    gMaskPrev     : register(t2);
SamplerState        gLinearClamp  : register(s0);

RWTexture2D<float>  gMaskOut      : register(u0);

static float2 ReprojectCurrToPrevUV(float2 uv01)
{
    float2 ndc = float2(uv01.x * 2.0 - 1.0, 1.0 - uv01.y * 2.0);
    float3 dir = normalize(float3(ndc.x * tanHalfFovX, ndc.y * tanHalfFovY, 1.0));

    // Rotate by (frameDeltaYaw, frameDeltaPitch) into FramePrev camera space
    float cp = cos(frameDeltaPitch);
    float sp = sin(frameDeltaPitch);
    float3 r1 = float3(
        dir.x,
        dir.y * cp + dir.z * sp,
       -dir.y * sp + dir.z * cp
    );

    float cy = cos(frameDeltaYaw);
    float sy = sin(frameDeltaYaw);
    float3 r2 = float3(
        r1.x * cy + r1.z * sy,
        r1.y,
       -r1.x * sy + r1.z * cy
    );

    if (r2.z <= 1e-4)
        return float2(-1.0, -1.0);

    float2 ndcOld = float2((r2.x / r2.z) / tanHalfFovX, (r2.y / r2.z) / tanHalfFovY);
    return float2(ndcOld.x * 0.5 + 0.5, 0.5 - ndcOld.y * 0.5);
}

[numthreads(8, 8, 1)]
void CSUpdateHudMask(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= maskW || dtid.y >= maskH)
        return;

    float2 uv01 = (float2(dtid.xy) + 0.5) / float2(maskW, maskH);
    float2 sampleUV = lerp(uvMin, uvMax, uv01);

    float prevPersistence = gMaskPrev.Load(int3(dtid.xy, 0));

    if (motionActive < 0.5)
    {
        // Camera nearly stationary: hold existing mask with negligible decay
        gMaskOut[dtid.xy] = saturate(prevPersistence * 0.995);
        return;
    }

    float3 currRGB = gFrameCurr.SampleLevel(gLinearClamp, sampleUV, 0).rgb;
    float3 prevSameRGB = gFramePrev.SampleLevel(gLinearClamp, sampleUV, 0).rgb;
    float staticDiff = length(currRGB - prevSameRGB);

    float2 prevWarped01 = ReprojectCurrToPrevUV(uv01);
    float warpedDiff = 0.0;
    if (all(prevWarped01 >= 0.0) && all(prevWarped01 <= 1.0))
    {
        float2 prevWarpedSampleUV = lerp(uvMin, uvMax, prevWarped01);
        float3 prevWarpedRGB = gFramePrev.SampleLevel(gLinearClamp, prevWarpedSampleUV, 0).rgb;
        warpedDiff = length(currRGB - prevWarpedRGB);
    }
    else
    {
        warpedDiff = 0.15;
    }

    float nextVal = prevPersistence;

    // A pixel is HUD if it remained identical at the SAME screen UV while the warped background actually differs
    if (staticDiff < 0.045 && warpedDiff > 0.065)
    {
        nextVal = saturate(prevPersistence + 0.16);
    }
    else if (staticDiff > 0.055)
    {
        // Screen-space pixel changed -> not static HUD
        nextVal = saturate(prevPersistence - 0.22);
    }
    else
    {
        // Uniform sky/wall (both staticDiff and warpedDiff are small): gently decay so flat regions aren't masked
        nextVal = saturate(prevPersistence - 0.025);
    }

    gMaskOut[dtid.xy] = nextVal;
}

[numthreads(8, 8, 1)]
void CSDilateFeatherHudMask(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= maskW || dtid.y >= maskH)
        return;

    float maxVal = 0.0;
    float avgVal = 0.0;
    int2 center = int2(dtid.xy);
    int2 maxCoord = int2((int)maskW - 1, (int)maskH - 1);

    // 5x5 max dilation (radius 2) to cover thin anti-aliased HUD edges + 3x3 feathering
    for (int dy = -2; dy <= 2; ++dy)
    {
        for (int dx = -2; dx <= 2; ++dx)
        {
            int2 p = clamp(center + int2(dx, dy), int2(0, 0), maxCoord);
            float v = gMaskPrev.Load(int3(p, 0));
            maxVal = max(maxVal, v);
            if (abs(dx) <= 1 && abs(dy) <= 1)
            {
                avgVal += v;
            }
        }
    }

    avgVal /= 9.0;
    gMaskOut[dtid.xy] = saturate(lerp(avgVal, maxVal, 0.7));
}
