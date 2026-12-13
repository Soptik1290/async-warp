// DenseResidualFlow.hlsl
// Mode A / B: Rotation-compensated 3-level luma pyramid + coarse-to-fine dense residual optical flow

cbuffer DenseFlowCB : register(b0)
{
    float2 uvMin;
    float2 uvMax;
    float  frameDeltaYaw;
    float  frameDeltaPitch;
    float  tanHalfFovX;
    float  tanHalfFovY;
    uint   dstW;
    uint   dstH;
    uint   srcW;
    uint   srcH;
    float  hudThreshold;
    float  motionScale;
    float2 pad0;
};

Texture2D<float4>   gFrameCurr    : register(t0);
Texture2D<float4>   gFramePrev    : register(t1);
Texture2D<float>    gHudMask      : register(t2);
Texture2D<float>    gPrevPyr      : register(t3);
Texture2D<float>    gCurrPyr      : register(t4);
Texture2D<float>    gPrevL1       : register(t5);
Texture2D<float>    gCurrL1       : register(t6);
Texture2D<float>    gPrevL2       : register(t7);
Texture2D<float>    gCurrL2       : register(t8);
Texture2D<float4>   gRawDenseFlow : register(t9);
SamplerState        gLinearClamp  : register(s0);

RWTexture2D<float>  gOutPrevLuma  : register(u0);
RWTexture2D<float>  gOutCurrLuma  : register(u1);
RWTexture2D<float4> gOutFlow      : register(u2);
RWTexture2D<unorm float4> gOutColorBgra : register(u4);

struct DenseFlowGridSample
{
    float2 uv;
    float2 flowUv;
    float  confidence;
    float  pad;
};
RWStructuredBuffer<DenseFlowGridSample> gOutGrid : register(u3);

static float Luma709(float3 rgb)
{
    return dot(rgb, float3(0.2126, 0.7152, 0.0722));
}

static float3 RotateDir(float3 dir, float yaw, float pitch)
{
    float cp = cos(pitch);
    float sp = sin(pitch);
    float3 r1 = float3(
        dir.x,
        dir.y * cp + dir.z * sp,
       -dir.y * sp + dir.z * cp
    );

    float cy = cos(yaw);
    float sy = sin(yaw);
    return float3(
        r1.x * cy + r1.z * sy,
        r1.y,
       -r1.x * sy + r1.z * cy
    );
}

[numthreads(8, 8, 1)]
void CSWarpPrevRotation(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= dstW || dtid.y >= dstH)
        return;

    float2 uv01 = (float2(dtid.xy) + 0.5) / float2(dstW, dstH);
    float2 cell = (uvMax - uvMin) / float2(dstW, dstH);
    float2 baseUV = uvMin + uv01 * (uvMax - uvMin);

    // Supersampled Curr luma
    float2 q = cell * 0.25;
    float c0 = Luma709(gFrameCurr.SampleLevel(gLinearClamp, baseUV + float2(-q.x, -q.y), 0).rgb);
    float c1 = Luma709(gFrameCurr.SampleLevel(gLinearClamp, baseUV + float2( q.x, -q.y), 0).rgb);
    float c2 = Luma709(gFrameCurr.SampleLevel(gLinearClamp, baseUV + float2(-q.x,  q.y), 0).rgb);
    float c3 = Luma709(gFrameCurr.SampleLevel(gLinearClamp, baseUV + float2( q.x,  q.y), 0).rgb);
    gOutCurrLuma[dtid.xy] = 0.25 * (c0 + c1 + c2 + c3);

    // Rotation-compensated FramePrev luma in FrameCurr's camera orientation
    float2 ndc = float2(uv01.x * 2.0 - 1.0, 1.0 - uv01.y * 2.0);
    float3 dirCurr = normalize(float3(ndc.x * tanHalfFovX, ndc.y * tanHalfFovY, 1.0));
    float3 dirPrev = RotateDir(dirCurr, frameDeltaYaw, frameDeltaPitch);
    if (dirPrev.z <= 1e-4)
    {
        gOutPrevLuma[dtid.xy] = -1.0;
        return;
    }
    float2 ndcPrev = float2((dirPrev.x / dirPrev.z) / tanHalfFovX, (dirPrev.y / dirPrev.z) / tanHalfFovY);
    float2 prevUV01 = float2(ndcPrev.x * 0.5 + 0.5, 0.5 - ndcPrev.y * 0.5);
    float2 prevSampleUV = lerp(uvMin, uvMax, prevUV01);

    if (any(prevSampleUV < 0.002) || any(prevSampleUV > 0.998))
    {
        gOutPrevLuma[dtid.xy] = -1.0;
        return;
    }

    gOutPrevLuma[dtid.xy] = Luma709(gFramePrev.SampleLevel(gLinearClamp, prevSampleUV, 0).rgb);
}

[numthreads(8, 8, 1)]
void CSDownsampleLuma2x(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= dstW || dtid.y >= dstH)
        return;

    int2 base = int2(dtid.xy) * 2;
    int2 maxSrc = int2((int)srcW - 1, (int)srcH - 1);

    float sumP = 0.0;
    float cntP = 0.0;
    float sumC = 0.0;

    [unroll]
    for (int oy = 0; oy <= 1; ++oy)
    {
        [unroll]
        for (int ox = 0; ox <= 1; ++ox)
        {
            int2 p = clamp(base + int2(ox, oy), int2(0, 0), maxSrc);
            float lp = gPrevPyr.Load(int3(p, 0));
            float lc = gCurrPyr.Load(int3(p, 0));
            sumC += lc;
            if (lp >= 0.0)
            {
                sumP += lp;
                cntP += 1.0;
            }
        }
    }

    gOutCurrLuma[dtid.xy] = sumC * 0.25;
    gOutPrevLuma[dtid.xy] = (cntP > 0.0) ? (sumP / cntP) : -1.0;
}

static float PatchSAD(Texture2D<float> prevTex, Texture2D<float> currTex,
                      int2 currP, int2 prevP, int2 maxCoord, out float outVar)
{
    float sad = 0.0;
    float sumC = 0.0;
    float sumCSq = 0.0;
    float cnt = 0.0;

    [unroll]
    for (int oy = -1; oy <= 1; ++oy)
    {
        [unroll]
        for (int ox = -1; ox <= 1; ++ox)
        {
            int2 cp = clamp(currP + int2(ox, oy), int2(0, 0), maxCoord);
            int2 pp = clamp(prevP + int2(ox, oy), int2(0, 0), maxCoord);
            float c = currTex.Load(int3(cp, 0));
            float pr = prevTex.Load(int3(pp, 0));
            sumC += c;
            sumCSq += c * c;
            if (pr >= 0.0)
            {
                sad += abs(c - pr);
                cnt += 1.0;
            }
            else
            {
                sad += 0.35;
                cnt += 1.0;
            }
        }
    }

    float meanC = sumC / 9.0;
    outVar = max(0.0, sumCSq / 9.0 - meanC * meanC);
    return sad / max(cnt, 1.0);
}

static float PatchSADFast(Texture2D<float> prevTex, Texture2D<float> currTex,
                          int2 currP, int2 prevP, int2 maxCoord)
{
    float sad = 0.0;
    [unroll]
    for (int oy = -1; oy <= 1; ++oy)
    {
        [unroll]
        for (int ox = -1; ox <= 1; ++ox)
        {
            int2 cp = clamp(currP + int2(ox, oy), int2(0, 0), maxCoord);
            int2 pp = clamp(prevP + int2(ox, oy), int2(0, 0), maxCoord);
            float c = currTex.Load(int3(cp, 0));
            float pr = prevTex.Load(int3(pp, 0));
            sad += (pr >= 0.0) ? abs(c - pr) : 0.35;
        }
    }
    return sad / 9.0;
}

[numthreads(8, 8, 1)]
void CSDenseFlowMatch(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= dstW || dtid.y >= dstH)
        return;

    int2 p0 = int2(dtid.xy);
    int2 max0 = int2((int)dstW - 1, (int)dstH - 1);
    int2 p1 = p0 / 2;
    int2 max1 = max0 / 2;
    int2 p2 = p1 / 2;
    int2 max2 = max1 / 2;

    float prevL = gPrevPyr.Load(int3(p0, 0));
    if (prevL < 0.0)
    {
        gOutFlow[dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float l0Var = 0.0;
    float zeroSad0 = PatchSAD(gPrevPyr, gCurrPyr, p0, p0, max0, l0Var);

    // Level 2 (80x45): coarse search [-5..5] x [-3..3]
    int2 best2 = int2(0, 0);
    float bestSad2 = 1e9;
    for (int dy = -3; dy <= 3; ++dy)
    {
        for (int dx = -5; dx <= 5; ++dx)
        {
            float reg = 0.0012 * (abs((float)dx) + abs((float)dy));
            float s = PatchSADFast(gPrevL2, gCurrL2, p2, p2 + int2(dx, dy), max2) + reg;
            if (s < bestSad2)
            {
                bestSad2 = s;
                best2 = int2(dx, dy);
            }
        }
    }

    // Level 1 (160x90): refine [-2..2] x [-2..2] around 2 * best2
    int2 center1 = best2 * 2;
    int2 best1 = center1;
    float bestSad1 = 1e9;
    for (int dy = -2; dy <= 2; ++dy)
    {
        for (int dx = -2; dx <= 2; ++dx)
        {
            int2 cand = center1 + int2(dx, dy);
            float reg = 0.0006 * length(float2(cand));
            float s = PatchSADFast(gPrevL1, gCurrL1, p1, p1 + cand, max1) + reg;
            if (s < bestSad1)
            {
                bestSad1 = s;
                best1 = cand;
            }
        }
    }

    // Level 0 (320x180): refine [-2..2] x [-2..2] around 2 * best1
    int2 center0 = best1 * 2;
    int2 best0 = center0;
    float bestSad0 = 1e9;
    for (int dy = -2; dy <= 2; ++dy)
    {
        for (int dx = -2; dx <= 2; ++dx)
        {
            int2 cand = center0 + int2(dx, dy);
            float reg = 0.0004 * length(float2(cand));
            float s = PatchSADFast(gPrevPyr, gCurrPyr, p0, p0 + cand, max0) + reg;
            if (s < bestSad0)
            {
                bestSad0 = s;
                best0 = cand;
            }
        }
    }

    // Parabolic sub-pixel refinement at Level 0
    float sL = PatchSADFast(gPrevPyr, gCurrPyr, p0, p0 + best0 + int2(-1, 0), max0);
    float sR = PatchSADFast(gPrevPyr, gCurrPyr, p0, p0 + best0 + int2( 1, 0), max0);
    float sU = PatchSADFast(gPrevPyr, gCurrPyr, p0, p0 + best0 + int2( 0,-1), max0);
    float sD = PatchSADFast(gPrevPyr, gCurrPyr, p0, p0 + best0 + int2( 0, 1), max0);

    float denomX = 2.0 * (sL - 2.0 * bestSad0 + sR);
    float subX = (abs(denomX) > 1e-5) ? clamp((sL - sR) / denomX, -0.5, 0.5) : 0.0;
    float denomY = 2.0 * (sU - 2.0 * bestSad0 + sD);
    float subY = (abs(denomY) > 1e-5) ? clamp((sU - sD) / denomY, -0.5, 0.5) : 0.0;

    float2 flowPx = float2(best0) + float2(subX, subY);
    float2 flowUv = flowPx / float2(dstW, dstH);

    // Clamp max displacement magnitude (~25 px at 320w)
    float maxUv = 0.08;
    float lenUv = length(flowUv);
    if (lenUv > maxUv)
    {
        flowUv *= (maxUv / lenUv);
    }

    float matchQ = saturate(1.0 - bestSad0 * 6.5);
    float varW = (l0Var < 0.00018) ? 0.08 : saturate(l0Var * 120.0);
    float improved = (zeroSad0 > bestSad0) ? saturate((zeroSad0 - bestSad0) / max(zeroSad0, 0.02) * 2.0 + 0.35) : 0.45;
    float conf = matchQ * varW * improved;

    gOutFlow[dtid.xy] = float4(flowUv, conf, 0.0);
}

[numthreads(8, 8, 1)]
void CSFilterDenseFlow(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= dstW || dtid.y >= dstH)
        return;

    float2 uv01 = (float2(dtid.xy) + 0.5) / float2(dstW, dstH);
    float hud = gHudMask.SampleLevel(gLinearClamp, uv01, 0);
    if (hud > max(hudThreshold, 0.35))
    {
        gOutFlow[dtid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    int2 center = int2(dtid.xy);
    int2 maxC = int2((int)dstW - 1, (int)dstH - 1);
    float4 cVal = gRawDenseFlow.Load(int3(center, 0));

    // 7x7 confidence-weighted spatial diffusion so textured grid edges smoothly propagate
    // exact residual motion across flat uniform wall/pillar interiors without stair-step tears.
    float2 sumF = float2(0.0, 0.0);
    float sumW = 0.0;
    float sumConf = 0.0;

    for (int dy = -3; dy <= 3; ++dy)
    {
        for (int dx = -3; dx <= 3; ++dx)
        {
            int2 p = clamp(center + int2(dx, dy), int2(0, 0), maxC);
            float4 n = gRawDenseFlow.Load(int3(p, 0));
            float dist2 = (float)(dx * dx + dy * dy);
            float spatialW = exp(-dist2 * 0.16);
            float simW = (cVal.z > 0.25) ? exp(-dot(n.xy - cVal.xy, n.xy - cVal.xy) * 1400.0) : 1.0;
            float w = (0.015 + n.z * n.z * 6.0) * spatialW * simW;
            sumF += n.xy * w;
            sumConf += n.z * spatialW * simW;
            sumW += w;
        }
    }

    float2 filtered = (sumW > 1e-5) ? (sumF / sumW) : cVal.xy;
    float outConf = (sumW > 1e-5) ? saturate(max(cVal.z, (sumConf / max(sumW, 1e-4)) * 0.75)) : cVal.z;
    filtered = clamp(filtered, float2(-0.08, -0.08), float2(0.08, 0.08));
    gOutFlow[dtid.xy] = float4(filtered, outConf, 0.0);
}

[numthreads(1, 1, 1)]
void CSSampleFlowGrid(uint3 gid : SV_GroupID)
{
    const uint cols = 16;
    const uint rows = 9;
    if (gid.x >= cols || gid.y >= rows)
        return;

    float u = lerp(0.10, 0.90, (gid.x + 0.5) / (float)cols);
    float v = lerp(0.12, 0.88, (gid.y + 0.5) / (float)rows);
    int2 center = int2(
        clamp((int)round(u * (float)dstW), 2, (int)dstW - 3),
        clamp((int)round(v * (float)dstH), 2, (int)dstH - 3)
    );

    float2 sumF = float2(0.0, 0.0);
    float sumW = 0.0;
    for (int dy = -2; dy <= 2; ++dy)
    {
        for (int dx = -2; dx <= 2; ++dx)
        {
            float4 s = gRawDenseFlow.Load(int3(center + int2(dx, dy), 0));
            if (s.z >= 0.25)
            {
                sumF += s.xy * s.z;
                sumW += s.z;
            }
        }
    }

    uint idx = gid.y * cols + gid.x;
    DenseFlowGridSample outS;
    outS.uv = float2(u, v);
    outS.flowUv = (sumW > 0.1) ? (sumF / sumW) : float2(0.0, 0.0);
    outS.confidence = (sumW > 0.1) ? saturate(sumW / 12.0) : 0.0;
    outS.pad = 0.0;
    gOutGrid[idx] = outS;
}

// Downscale FrameCurr into 336x196 BGRA byte-ordered R8G8B8A8_UNORM buffer for async ONNX DepthEstimator
[numthreads(8, 8, 1)]
void CSDownscaleColorForDepth(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= dstW || dtid.y >= dstH)
        return;

    float2 uv01 = (float2(dtid.xy) + 0.5) / float2(dstW, dstH);
    float2 cell = (uvMax - uvMin) / float2(dstW, dstH);
    float2 baseUV = uvMin + uv01 * (uvMax - uvMin);
    float2 q = cell * 0.25;

    float3 c0 = gFrameCurr.SampleLevel(gLinearClamp, baseUV + float2(-q.x, -q.y), 0).rgb;
    float3 c1 = gFrameCurr.SampleLevel(gLinearClamp, baseUV + float2( q.x, -q.y), 0).rgb;
    float3 c2 = gFrameCurr.SampleLevel(gLinearClamp, baseUV + float2(-q.x,  q.y), 0).rgb;
    float3 c3 = gFrameCurr.SampleLevel(gLinearClamp, baseUV + float2( q.x,  q.y), 0).rgb;
    float3 avg = 0.25 * (c0 + c1 + c2 + c3);

    // Swap R/B into R8G8B8A8_UNORM so raw bytes read back on CPU in exact [B, G, R, A] order
    gOutColorBgra[dtid.xy] = float4(avg.b, avg.g, avg.r, 1.0);
}
