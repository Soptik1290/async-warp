// OpticalFlow.hlsl
// Pass B: Downscale FrameCurr to 160x90 luma + 12x6 sparse coarse-to-fine block matching

cbuffer OpticalFlowCB : register(b0)
{
    float2 uvMin;
    float2 uvMax;
    uint   flowW;       // 160
    uint   flowH;       // 90
    uint   gridCols;    // 12
    uint   gridRows;    // 6
};

Texture2D<float4>   gFrameCurr : register(t0);
Texture2D<float>    gLumaPrev  : register(t1);
Texture2D<float>    gLumaCurr  : register(t2);
SamplerState        gLinearClamp : register(s0);

RWTexture2D<float>  gOutLuma   : register(u0);

struct BlockFlow
{
    float2 dispPx;      // LumaCurr(p + dispPx) ~= LumaPrev(p)
    float  confidence;  // [0..1]
    float  blockVar;    // texture variance of block
};

RWStructuredBuffer<BlockFlow> gOutBlocks : register(u1);

static float Luma709(float3 rgb)
{
    return dot(rgb, float3(0.2126, 0.7152, 0.0722));
}

[numthreads(8, 8, 1)]
void CSDownscaleLuma(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= flowW || dtid.y >= flowH)
        return;

    float2 cellSize = (uvMax - uvMin) / float2(flowW, flowH);
    float2 baseUV = uvMin + (float2(dtid.xy) + 0.5) * cellSize;

    // 4-tap supersampled box filter inside the downscaled texel
    float2 q = cellSize * 0.25;
    float l0 = Luma709(gFrameCurr.SampleLevel(gLinearClamp, baseUV + float2(-q.x, -q.y), 0).rgb);
    float l1 = Luma709(gFrameCurr.SampleLevel(gLinearClamp, baseUV + float2( q.x, -q.y), 0).rgb);
    float l2 = Luma709(gFrameCurr.SampleLevel(gLinearClamp, baseUV + float2(-q.x,  q.y), 0).rgb);
    float l3 = Luma709(gFrameCurr.SampleLevel(gLinearClamp, baseUV + float2( q.x,  q.y), 0).rgb);

    gOutLuma[dtid.xy] = 0.25 * (l0 + l1 + l2 + l3);
}

static float ComputeBlockSAD(int2 origin, int2 disp, out float outVar)
{
    const int blockSize = 8;
    float sad = 0.0;
    float sum = 0.0;
    float sumSq = 0.0;

    [unroll]
    for (int by = 0; by < blockSize; ++by)
    {
        [unroll]
        for (int bx = 0; bx < blockSize; ++bx)
        {
            int2 p = origin + int2(bx, by);
            int2 q = clamp(p + disp, int2(0, 0), int2((int)flowW - 1, (int)flowH - 1));
            float a = gLumaPrev.Load(int3(p, 0));
            float b = gLumaCurr.Load(int3(q, 0));
            sad += abs(a - b);
            sum += a;
            sumSq += a * a;
        }
    }

    float mean = sum / 64.0;
    outVar = max(0.0, sumSq / 64.0 - mean * mean);
    return sad / 64.0;
}

static float ComputeBlockSADFast(int2 origin, int2 disp)
{
    const int blockSize = 8;
    float sad = 0.0;

    [unroll]
    for (int by = 0; by < blockSize; ++by)
    {
        [unroll]
        for (int bx = 0; bx < blockSize; ++bx)
        {
            int2 p = origin + int2(bx, by);
            int2 q = clamp(p + disp, int2(0, 0), int2((int)flowW - 1, (int)flowH - 1));
            float a = gLumaPrev.Load(int3(p, 0));
            float b = gLumaCurr.Load(int3(q, 0));
            sad += abs(a - b);
        }
    }
    return sad / 64.0;
}

[numthreads(1, 1, 1)]
void CSSparseBlockMatch(uint3 gid : SV_GroupID)
{
    uint col = gid.x;
    uint row = gid.y;
    if (col >= gridCols || row >= gridRows)
        return;

    // Cover central 70% horizontal x 65% vertical region to avoid corner/edge HUDs
    float u = lerp(0.15, 0.85, (col + 0.5) / (float)gridCols);
    float v = lerp(0.18, 0.82, (row + 0.5) / (float)gridRows);
    int2 origin = int2(
        clamp((int)round(u * (float)flowW) - 4, 24, (int)flowW - 32),
        clamp((int)round(v * (float)flowH) - 4, 16, (int)flowH - 24)
    );

    float blockVar = 0.0;
    float sadZero = ComputeBlockSAD(origin, int2(0, 0), blockVar);

    // Reject flat / low-texture blocks
    uint idx = row * gridCols + col;
    if (blockVar < 0.0008)
    {
        BlockFlow emptyRes;
        emptyRes.dispPx = float2(0.0, 0.0);
        emptyRes.confidence = 0.0;
        emptyRes.blockVar = blockVar;
        gOutBlocks[idx] = emptyRes;
        return;
    }

    // Coarse search: [-24..24] x [-16..16] step 2
    int2 bestCoarse = int2(0, 0);
    float bestSad = 1e9;

    for (int dy = -16; dy <= 16; dy += 2)
    {
        for (int dx = -24; dx <= 24; dx += 2)
        {
            float s = ComputeBlockSADFast(origin, int2(dx, dy));
            if (s < bestSad)
            {
                bestSad = s;
                bestCoarse = int2(dx, dy);
            }
        }
    }

    // Fine search around bestCoarse: [-2..2] step 1
    int2 bestFine = bestCoarse;
    float bestFineSad = bestSad;
    for (int fy = -2; fy <= 2; ++fy)
    {
        for (int fx = -2; fx <= 2; ++fx)
        {
            int2 cand = bestCoarse + int2(fx, fy);
            float s = ComputeBlockSADFast(origin, cand);
            if (s < bestFineSad)
            {
                bestFineSad = s;
                bestFine = cand;
            }
        }
    }

    // Second-best non-adjacent SAD match for Lowe's ratio test (rejects periodic grid aliasing)
    float secondBestSad = 1e9;
    for (int sy = -16; sy <= 16; sy += 2)
    {
        for (int sx = -24; sx <= 24; sx += 2)
        {
            if (max(abs(sx - bestFine.x), abs(sy - bestFine.y)) <= 4)
                continue;
            float s = ComputeBlockSADFast(origin, int2(sx, sy));
            if (s < secondBestSad)
            {
                secondBestSad = s;
            }
        }
    }

    float ratio = bestFineSad / max(secondBestSad, 1e-5);
    float ratioPass = (ratio <= 0.80) ? saturate((0.80 - ratio) / 0.35) : 0.0;

    // Sub-pixel 1D parabolic refinement
    float sL = ComputeBlockSADFast(origin, bestFine + int2(-1, 0));
    float sR = ComputeBlockSADFast(origin, bestFine + int2( 1, 0));
    float sU = ComputeBlockSADFast(origin, bestFine + int2( 0,-1));
    float sD = ComputeBlockSADFast(origin, bestFine + int2( 0, 1));

    float denomX = 2.0 * (sL - 2.0 * bestFineSad + sR);
    float subX = (abs(denomX) > 1e-5) ? clamp((sL - sR) / denomX, -0.5, 0.5) : 0.0;
    float denomY = 2.0 * (sU - 2.0 * bestFineSad + sD);
    float subY = (abs(denomY) > 1e-5) ? clamp((sU - sD) / denomY, -0.5, 0.5) : 0.0;

    // Confidence combines match quality, texture variance, and Lowe's uniqueness ratio
    float matchQuality = saturate(1.0 - bestFineSad * 7.0);
    float varBoost = saturate(blockVar * 80.0);
    float moveDistinct = (length(float2(bestFine)) > 0.5) ? saturate((sadZero - bestFineSad) / (sadZero + 0.01) * 1.5) : 0.5;
    float conf = matchQuality * varBoost * max(moveDistinct, 0.35) * ratioPass;

    BlockFlow res;
    res.dispPx = float2(bestFine) + float2(subX, subY);
    res.confidence = conf;
    res.blockVar = blockVar;
    gOutBlocks[idx] = res;
}
