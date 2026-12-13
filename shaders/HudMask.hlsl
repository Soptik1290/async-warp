// HudMask.hlsl
// Pass C: Strict 3-condition HUD edge seed + separable bounded interior fill + 3x3 feathering

cbuffer HudMaskCB : register(b0)
{
    float2 uvMin;
    float2 uvMax;
    float2 frameTexelSize;   // 1/frameW, 1/frameH
    float  frameDeltaYaw;    // radians camera turned right between FramePrev -> FrameCurr
    float  frameDeltaPitch;  // radians camera pitched up between FramePrev -> FrameCurr
    float  tanHalfFovX;
    float  tanHalfFovY;
    uint   maskW;
    uint   maskH;
    float  motionActive;     // 1.0 when camera rotated > 0.35 deg
    float3 pad0;
};

Texture2D<float4>   gFrameCurr    : register(t0);
Texture2D<float4>   gFramePrev    : register(t1);
Texture2D<float>    gMaskPrev     : register(t2);
Texture2D<float2>   gHudTempIn    : register(t3);
Texture2D<float>    gFilledPrev   : register(t4);
SamplerState        gLinearClamp  : register(s0);

RWTexture2D<float>  gMaskOut      : register(u0);
RWTexture2D<float2> gHudTempOut   : register(u1);

static float2 ReprojectCurrToPrevUV(float2 uv01)
{
    float2 ndc = float2(uv01.x * 2.0 - 1.0, 1.0 - uv01.y * 2.0);
    float3 dir = normalize(float3(ndc.x * tanHalfFovX, ndc.y * tanHalfFovY, 1.0));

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

    // Condition 1: Camera must rotate > 0.35 deg
    if (motionActive < 0.5)
    {
        gMaskOut[dtid.xy] = saturate(prevPersistence * 0.992);
        return;
    }

    float3 currRGB = gFrameCurr.SampleLevel(gLinearClamp, sampleUV, 0).rgb;
    float3 prevSameRGB = gFramePrev.SampleLevel(gLinearClamp, sampleUV, 0).rgb;
    float staticDiff = length(currRGB - prevSameRGB);

    // Condition 2: Local spatial contrast / edge energy (flat walls decay to 0)
    float2 dxTex = float2(frameTexelSize.x * 1.5, 0.0);
    float2 dyTex = float2(0.0, frameTexelSize.y * 1.5);
    float3 cL = gFrameCurr.SampleLevel(gLinearClamp, sampleUV - dxTex, 0).rgb;
    float3 cR = gFrameCurr.SampleLevel(gLinearClamp, sampleUV + dxTex, 0).rgb;
    float3 cU = gFrameCurr.SampleLevel(gLinearClamp, sampleUV - dyTex, 0).rgb;
    float3 cD = gFrameCurr.SampleLevel(gLinearClamp, sampleUV + dyTex, 0).rgb;
    float localContrast = max(max(length(cL - currRGB), length(cR - currRGB)),
                              max(length(cU - currRGB), length(cD - currRGB)));

    if (localContrast < 0.055)
    {
        gMaskOut[dtid.xy] = saturate(prevPersistence - 0.25);
        return;
    }

    // Condition 3: Static screen UV matches while warped previous frame disagrees
    float2 prevWarped01 = ReprojectCurrToPrevUV(uv01);
    if (any(prevWarped01 < 0.01) || any(prevWarped01 > 0.99))
    {
        gMaskOut[dtid.xy] = saturate(prevPersistence * 0.90);
        return;
    }

    float2 prevWarpedSampleUV = lerp(uvMin, uvMax, prevWarped01);
    float3 prevWarpedRGB = gFramePrev.SampleLevel(gLinearClamp, prevWarpedSampleUV, 0).rgb;
    float warpedDiff = length(currRGB - prevWarpedRGB);

    float nextVal = prevPersistence;
    if (staticDiff < 0.035 && warpedDiff > max(staticDiff * 3.0, 0.09))
    {
        nextVal = saturate(prevPersistence + 0.20);
    }
    else if (staticDiff >= 0.035 || warpedDiff <= staticDiff * 1.5)
    {
        nextVal = saturate(prevPersistence - 0.32);
    }
    else
    {
        nextVal = saturate(prevPersistence - 0.12);
    }

    gMaskOut[dtid.xy] = nextVal;
}

// Separable Pass 1: Alpha-aware bounded horizontal enclosure scan for opaque & translucent HUD interiors
[numthreads(8, 8, 1)]
void CSHudFillH(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= maskW || dtid.y >= maskH)
        return;

    float seed = gMaskPrev.Load(int3(dtid.xy, 0));
    if (seed >= 0.55)
    {
        gHudTempOut[dtid.xy] = float2(seed, seed);
        return;
    }

    float2 uv01 = (float2(dtid.xy) + 0.5) / float2(maskW, maskH);
    float2 sampleUV = lerp(uvMin, uvMax, uv01);
    float3 currRGB = gFrameCurr.SampleLevel(gLinearClamp, sampleUV, 0).rgb;
    float3 prevRGB = gFramePrev.SampleLevel(gLinearClamp, sampleUV, 0).rgb;
    float staticDiff = length(currRGB - prevRGB);

    float2 prevWarped01 = ReprojectCurrToPrevUV(uv01);
    float warpedDiff = staticDiff;
    if (all(prevWarped01 >= 0.01) && all(prevWarped01 <= 0.99))
    {
        float3 prevW = gFramePrev.SampleLevel(gLinearClamp, lerp(uvMin, uvMax, prevWarped01), 0).rgb;
        warpedDiff = length(currRGB - prevW);
    }

    // Translucent HUD interior retains attenuated frame-to-frame difference (up to ~50% alpha over high-contrast scenery)
    const bool interiorCandidate = (staticDiff < 0.38) || (staticDiff < warpedDiff * 0.90);
    if (!interiorCandidate)
    {
        gHudTempOut[dtid.xy] = float2(seed, 0.0);
        return;
    }

    const int radius = 92; // up to ~368 full-res px wide HUD panels (HP bars, radar, FPS boxes)
    float maxL = 0.0;
    float maxR = 0.0;
    int x = (int)dtid.x;
    int y = (int)dtid.y;
    int maxX = (int)maskW - 1;

    for (int dx = 1; dx <= radius; dx += (dx < 24 ? 1 : 2))
    {
        if (x - dx >= 0)
            maxL = max(maxL, gMaskPrev.Load(int3(x - dx, y, 0)));
        if (x + dx <= maxX)
            maxR = max(maxR, gMaskPrev.Load(int3(x + dx, y, 0)));
    }

    float hEnclosed = (maxL >= 0.65 && maxR >= 0.65) ? min(maxL, maxR) : 0.0;

    // A crisp, static edge horizontally bridged between two confirmed HUD corners (e.g., horizontal
    // top/bottom border of a radar/health bar while panning horizontally) is a valid HUD border seed.
    float outSeed = seed;
    if (hEnclosed >= 0.65 && staticDiff < 0.035 && motionActive >= 0.5)
    {
        float2 dxTex = float2(frameTexelSize.x * 1.5, 0.0);
        float2 dyTex = float2(0.0, frameTexelSize.y * 1.5);
        float3 cL = gFrameCurr.SampleLevel(gLinearClamp, sampleUV - dxTex, 0).rgb;
        float3 cR = gFrameCurr.SampleLevel(gLinearClamp, sampleUV + dxTex, 0).rgb;
        float3 cU = gFrameCurr.SampleLevel(gLinearClamp, sampleUV - dyTex, 0).rgb;
        float3 cD = gFrameCurr.SampleLevel(gLinearClamp, sampleUV + dyTex, 0).rgb;
        float localContrast = max(max(length(cL - currRGB), length(cR - currRGB)),
                                  max(length(cU - currRGB), length(cD - currRGB)));
        if (localContrast >= 0.055)
        {
            outSeed = max(outSeed, hEnclosed);
        }
    }

    if (staticDiff >= 0.065 && staticDiff >= warpedDiff * 0.85)
    {
        // High-contrast moving pattern behind alpha panel: slightly softer confidence than opaque fill
        hEnclosed *= 0.90;
    }
    gHudTempOut[dtid.xy] = float2(outSeed, hEnclosed);
}

// Separable Pass 2: Alpha-aware vertical enclosure scan + temporal hysteresis
[numthreads(8, 8, 1)]
void CSHudFillV(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= maskW || dtid.y >= maskH)
        return;

    float2 sh = gHudTempIn.Load(int3(dtid.xy, 0));
    float seed = sh.x;
    float hEnclosed = sh.y;
    float prevFill = gFilledPrev.Load(int3(dtid.xy, 0));

    if (seed >= 0.55)
    {
        gMaskOut[dtid.xy] = seed;
        return;
    }

    if (motionActive < 0.5)
    {
        gMaskOut[dtid.xy] = max(seed, saturate(prevFill * 0.992));
        return;
    }

    if (hEnclosed < 0.55)
    {
        // Outside horizontal HUD enclosure -> decay rapidly to 0 so moving 3D walls never stick
        gMaskOut[dtid.xy] = max(seed, saturate(prevFill - 0.22));
        return;
    }

    const int radius = 72;
    float maxU = 0.0;
    float maxD = 0.0;
    int x = (int)dtid.x;
    int y = (int)dtid.y;
    int maxY = (int)maskH - 1;

    for (int dy = 1; dy <= radius; dy += (dy < 24 ? 1 : 2))
    {
        if (y - dy >= 0)
            maxU = max(maxU, gHudTempIn.Load(int3(x, y - dy, 0)).x);
        if (y + dy <= maxY)
            maxD = max(maxD, gHudTempIn.Load(int3(x, y + dy, 0)).x);
    }

    float vEnclosed = (maxU >= 0.65 && maxD >= 0.65) ? min(maxU, maxD) : 0.0;
    if (vEnclosed >= 0.65)
    {
        float targetFill = min(hEnclosed, vEnclosed);
        // Fast lock-on, smooth 6-8 frame hysteresis while enclosed so translucent HUD never flickers
        float nextFill = max(prevFill * 0.88 + targetFill * 0.25, min(prevFill + 0.30, targetFill));
        gMaskOut[dtid.xy] = max(seed, saturate(nextFill));
    }
    else
    {
        gMaskOut[dtid.xy] = max(seed, saturate(prevFill - 0.22));
    }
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

    // Tight 3x3 dilation + feathering
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            int2 p = clamp(center + int2(dx, dy), int2(0, 0), maxCoord);
            float v = gMaskPrev.Load(int3(p, 0));
            maxVal = max(maxVal, v);
            avgVal += v;
        }
    }

    avgVal /= 9.0;
    gMaskOut[dtid.xy] = saturate(lerp(avgVal, maxVal, 0.55));
}
