// HistoryCache.hlsl
// Pass D: Persistent extended-FOV background panorama memory

cbuffer HistoryCB : register(b0)
{
    float2 uvMin;
    float2 uvMax;
    float  frameDeltaYaw;
    float  frameDeltaPitch;
    float  tanHalfFovX;
    float  tanHalfFovY;
    uint   histW;
    uint   histH;
    float  historyFovScale; // e.g. 1.35x tangent range
    float  historyDecay;    // e.g. 0.96 per new frame
    float  hudThreshold;
    float  hudMaskEnabled;
};

Texture2D<float4>   gFrameCurr   : register(t0);
Texture2D<float4>   gHistoryPrev : register(t1);
Texture2D<float>    gHudMask     : register(t2);
SamplerState        gLinearClamp : register(s0);

RWTexture2D<float4> gHistoryOut  : register(u0);

static float2 RotateCurrRayToPrevHistoryUV(float3 dirCurr)
{
    float cp = cos(frameDeltaPitch);
    float sp = sin(frameDeltaPitch);
    float3 r1 = float3(
        dirCurr.x,
        dirCurr.y * cp + dirCurr.z * sp,
       -dirCurr.y * sp + dirCurr.z * cp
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

    float extTanX = tanHalfFovX * historyFovScale;
    float extTanY = tanHalfFovY * historyFovScale;
    float2 ndcExt = float2((r2.x / r2.z) / extTanX, (r2.y / r2.z) / extTanY);
    return float2(ndcExt.x * 0.5 + 0.5, 0.5 - ndcExt.y * 0.5);
}

[numthreads(8, 8, 1)]
void CSUpdateHistoryCache(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= histW || dtid.y >= histH)
        return;

    float2 histUV = (float2(dtid.xy) + 0.5) / float2(histW, histH);
    float2 ndcExt = float2(histUV.x * 2.0 - 1.0, 1.0 - histUV.y * 2.0);

    float extTanX = tanHalfFovX * historyFovScale;
    float extTanY = tanHalfFovY * historyFovScale;
    float3 dirCurr = normalize(float3(ndcExt.x * extTanX, ndcExt.y * extTanY, 1.0));

    // Check if this extended-FOV ray falls inside the current FrameCurr viewport
    float2 ndcScreen = float2((dirCurr.x / dirCurr.z) / tanHalfFovX, (dirCurr.y / dirCurr.z) / tanHalfFovY);
    float2 uv01 = float2(ndcScreen.x * 0.5 + 0.5, 0.5 - ndcScreen.y * 0.5);
    float2 sampleUV = lerp(uvMin, uvMax, uv01);

    // Sample old history at rotated ray
    float4 prevHist = float4(0.0, 0.0, 0.0, 0.0);
    float2 prevHistUV = RotateCurrRayToPrevHistoryUV(dirCurr);
    if (all(prevHistUV >= 0.001) && all(prevHistUV <= 0.999))
    {
        prevHist = gHistoryPrev.SampleLevel(gLinearClamp, prevHistUV, 0);
        prevHist.a *= historyDecay;
    }

    // Margin away from screen edges so border clamping doesn't pollute history
    bool inFrame = all(sampleUV >= 0.002) && all(sampleUV <= 0.998);
    if (inFrame)
    {
        float hud = 0.0;
        if (hudMaskEnabled > 0.5 && all(uv01 >= 0.0) && all(uv01 <= 1.0))
        {
            hud = gHudMask.SampleLevel(gLinearClamp, uv01, 0);
        }

        // Exclude HUD strictly so static HUD never bleeds into the background panorama cache
        float strictHudCutoff = min(hudThreshold, 0.35);
        if (hudMaskEnabled < 0.5 || hud <= strictHudCutoff)
        {
            float3 currRGB = gFrameCurr.SampleLevel(gLinearClamp, sampleUV, 0).rgb;
            float4 res = float4(currRGB, 1.0);
            gHistoryOut[dtid.xy] = res;
            return;
        }
    }

    gHistoryOut[dtid.xy] = prevHist;
}
