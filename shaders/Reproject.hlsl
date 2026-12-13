// Reproject.hlsl
// Pass A: Fullscreen 3DoF perspective ray reprojection, HUD ghost hole-out,
// 6-frame History Ring lookup, Pull-Push composite, debug views, and zero-lag SDF crosshair.

cbuffer ReprojectCB : register(b0)
{
    float2 uvMin;
    float2 uvMax;
    float2 screenSize;
    float  deltaYaw;          // radians camera rotated right since FrameCurr
    float  deltaPitch;        // radians camera rotated up since FrameCurr

    float  tanHalfFovX;
    float  tanHalfFovY;
    float  historyFovScale;
    float  abSplitPosition;

    int    warpMode;          // 0=Perspective3DoF, 1=Planar2D, 2=Off
    int    edgeFillMode;      // 0=Black, 1=ClampedEdge, 2=SoftBlurStretch, 3=DitheredBlend, 4=PullPushInpaint
    int    debugView;         // 0=Final, 1=ABSplit, 2=HudHeatmap, 3=OpticalFlowGrid, 4=HistoryCache
    int    historyEnabled;

    int    hudMaskEnabled;
    float  hudThreshold;
    int    crosshairEnabled;
    float  crosshairSize;

    uint   gridCols;          // 12
    uint   gridRows;          // 6
    uint   flowW;             // 160
    uint   flowH;             // 90

    float2 frameSize;         // FrameCurr dimensions (W, H)
    int    samplingMode;      // 0=CatmullRom5Tap, 1=Bilinear
    int    historySlotCount;  // up to 6

    float2 residualStrafeUV;  // optional residual translation UV offset during strafing
    int    pullPushPass;      // 0=Direct output, 1=Output float4(warped, validMask) for Pull-Push
    float  pad1;

    int    motionMode;        // 0=Pure3DoF, 1=DenseResidualFlow, 2=Async25DDepth
    float  extrapFactor;      // normalized frame extrapolation [0..1.25]
    float  disocclusionThresh;// depth jump threshold for hole detection
    int    depthValid;        // 1 when AI/synthetic depth texture is populated

    float3 predT;             // extrapolated camera translation (tx, ty, tz) in NDC-normalized units
    int    latewarpActive;    // 1 when gLatewarpOut (t8) already holds NVIDIA Latewarp output

    // Each slot: x = deltaYawFromCurrToSlot, y = deltaPitchFromCurrToSlot, z = sliceIndex, w = validFlag (>0.5)
    float4 historySlots[6];
    // Each slot: x = cumTx, y = cumTy, z = cumTz, w = cumFlowUvX
    float4 historyTrans[6];
    // Each slot: x = cumFlowUvY
    float4 historyExtra[6];
};

struct BlockFlow
{
    float2 dispPx;
    float  confidence;
    float  blockVar;
};

Texture2D<float4>           gFrameCurr    : register(t0);
Texture2D<float>            gHudMask      : register(t1);
Texture2DArray<float4>      gHistoryRing  : register(t2);
StructuredBuffer<BlockFlow> gFlowBlocks   : register(t3);
Texture2D<float4>           gWarpedTex    : register(t4);
Texture2D<float4>           gInpaintTex   : register(t5);
Texture2D<float4>           gDenseFlowTex : register(t6);
Texture2D<float>            gDepthTex     : register(t7);
Texture2D<float4>           gLatewarpOut  : register(t8);
SamplerState                gLinearClamp  : register(s0);

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSFullscreen(uint vid : SV_VertexID)
{
    VSOut o;
    float2 p = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);
    o.uv = float2(o.pos.x * 0.5 + 0.5, 0.5 - o.pos.y * 0.5);
    return o;
}

static float3 SampleCatmullRom5Tap(Texture2D<float4> tex, float2 uv, float2 texSize)
{
    float2 samplePos = uv * texSize;
    float2 texPos1 = floor(samplePos - 0.5) + 0.5;
    float2 f = samplePos - texPos1;

    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);

    float2 w12 = w1 + w2;
    float2 offset12 = w2 / max(abs(w12), 1e-5);

    float2 invSize = 1.0 / max(texSize, float2(1.0, 1.0));
    float2 texPos0 = clamp((texPos1 - 1.0) * invSize, 0.0005, 0.9995);
    float2 texPos3 = clamp((texPos1 + 2.0) * invSize, 0.0005, 0.9995);
    float2 texPos12 = clamp((texPos1 + offset12) * invSize, 0.0005, 0.9995);

    float wtT = w12.x * w0.y;
    float wtL = w0.x  * w12.y;
    float wtC = w12.x * w12.y;
    float wtR = w3.x  * w12.y;
    float wtB = w12.x * w3.y;

    float3 result = 0.0;
    result += tex.SampleLevel(gLinearClamp, float2(texPos12.x, texPos0.y),  0).rgb * wtT;
    result += tex.SampleLevel(gLinearClamp, float2(texPos0.x,  texPos12.y), 0).rgb * wtL;
    result += tex.SampleLevel(gLinearClamp, float2(texPos12.x, texPos12.y), 0).rgb * wtC;
    result += tex.SampleLevel(gLinearClamp, float2(texPos3.x,  texPos12.y), 0).rgb * wtR;
    result += tex.SampleLevel(gLinearClamp, float2(texPos12.x, texPos3.y),  0).rgb * wtB;

    float wSum = wtT + wtL + wtC + wtR + wtB;
    return saturate(result / max(wSum, 1e-5));
}

static float3 SampleFrameSharp(float2 uv)
{
    if (samplingMode == 0)
    {
        return SampleCatmullRom5Tap(gFrameCurr, uv, frameSize);
    }
    return gFrameCurr.SampleLevel(gLinearClamp, uv, 0).rgb;
}

static float InterleavedGradientNoise(float2 pixelPos)
{
    float3 magic = float3(0.06711056, 0.00583715, 52.9829189);
    return frac(magic.z * frac(dot(pixelPos, magic.xy)));
}

static float3 TurboHeatmap(float t)
{
    t = saturate(t);
    float3 c0 = float3(0.05, 0.08, 0.25);
    float3 c1 = float3(0.05, 0.65, 0.85);
    float3 c2 = float3(0.95, 0.85, 0.15);
    float3 c3 = float3(0.95, 0.15, 0.10);
    if (t < 0.33) return lerp(c0, c1, t / 0.33);
    if (t < 0.66) return lerp(c1, c2, (t - 0.33) / 0.33);
    return lerp(c2, c3, (t - 0.66) / 0.34);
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

static float2 ProjectRayToUV01(float3 ray)
{
    if (ray.z <= 1e-4)
        return float2(-1.0, -1.0);
    float2 ndcOld = float2((ray.x / ray.z) / tanHalfFovX, (ray.y / ray.z) / tanHalfFovY);
    return float2(ndcOld.x * 0.5 + 0.5, 0.5 - ndcOld.y * 0.5);
}

static void ComputeReprojectedRay(
    float2 uv01,
    out float2 outSampleUV,
    out float2 outUvOld01,
    out float3 outDirNew,
    out bool outInBounds,
    out bool outDisoccluded)
{
    outDisoccluded = false;
    if (warpMode == 2) // Off
    {
        outUvOld01 = uv01;
        outSampleUV = lerp(uvMin, uvMax, uv01);
        outDirNew = float3(0, 0, 1);
        outInBounds = true;
        return;
    }

    float2 ndc = float2(uv01.x * 2.0 - 1.0, 1.0 - uv01.y * 2.0);
    outDirNew = normalize(float3(ndc.x * tanHalfFovX, ndc.y * tanHalfFovY, 1.0));

    if (warpMode == 1) // 2D Planar Shift
    {
        float2 uvSpan = uvMax - uvMin;
        float shiftX = (deltaYaw / max(2.0 * tanHalfFovX, 0.1)) * uvSpan.x;
        float shiftY = (-deltaPitch / max(2.0 * tanHalfFovY, 0.1)) * uvSpan.y;
        outUvOld01 = uv01 + float2(shiftX, shiftY) + residualStrafeUV;
        outSampleUV = lerp(uvMin, uvMax, outUvOld01);
        outInBounds = all(outSampleUV >= 0.0005) && all(outSampleUV <= 0.9995);
        return;
    }

    // Step 1: 3DoF Perspective Ray Reprojection
    float3 r2 = RotateDir(outDirNew, deltaYaw, deltaPitch);
    if (r2.z <= 1e-4)
    {
        outUvOld01 = float2(-1.0, -1.0);
        outSampleUV = outUvOld01;
        outInBounds = false;
        return;
    }

    float2 uvRot01 = ProjectRayToUV01(r2);

    // Step 2: Optional translation-aware Mode A (Dense Residual Flow) or Mode B (10-step 2.5D AI Depth Warp)
    if (motionMode == 1 && extrapFactor > 0.001)
    {
        float2 cUv = clamp(uvRot01, 0.002, 0.998);
        float4 flow0 = gDenseFlowTex.SampleLevel(gLinearClamp, cUv, 0);
        float2 flowVec = flow0.xy * smoothstep(0.06, 0.32, flow0.z);
        outUvOld01 = uvRot01 + flowVec * extrapFactor;
    }
    else if (motionMode == 2 && depthValid != 0 && (abs(predT.x) + abs(predT.y) + abs(predT.z) > 1e-4))
    {
        // Near-to-far relief intersection search: captures foreground silhouette expansion cleanly
        // without scanline slits, and flags trailing disocclusion gaps for Pull-Push Inpainting.
        float2 ndcRot = float2((r2.x / r2.z) / tanHalfFovX, (r2.y / r2.z) / tanHalfFovY);
        float dBest = 0.15;
        float bestErr = 1e9;
        float dMinSeen = 1.0;
        float dMaxSeen = 0.0;
        bool foundForegroundHit = false;

        [unroll]
        for (int k = 0; k < 10; ++k)
        {
            float dCand = lerp(1.0, 0.04, (float)k / 9.0);
            float2 ndcCand = ndcRot + (predT.xy - ndcRot * predT.z) * dCand;
            float2 uvCand = float2(ndcCand.x * 0.5 + 0.5, 0.5 - ndcCand.y * 0.5);
            float dSample = clamp(gDepthTex.SampleLevel(gLinearClamp, clamp(uvCand, 0.002, 0.998), 0), 0.02, 1.0);
            dMinSeen = min(dMinSeen, dSample);
            dMaxSeen = max(dMaxSeen, dSample);
            float err = abs(dSample - dCand);
            if (!foundForegroundHit && (dSample >= dCand - 0.07 || err < max(disocclusionThresh * 0.85, 0.11)))
            {
                dBest = dSample;
                bestErr = err;
                foundForegroundHit = true;
            }
            else if (!foundForegroundHit && err < bestErr)
            {
                bestErr = err;
                dBest = dSample;
            }
        }

        // Fixed-point refinement around nearest consistent depth surface
        [unroll]
        for (int r = 0; r < 3; ++r)
        {
            float2 ndcRef = ndcRot + (predT.xy - ndcRot * predT.z) * dBest;
            float2 uvRef = float2(ndcRef.x * 0.5 + 0.5, 0.5 - ndcRef.y * 0.5);
            float dSample = clamp(gDepthTex.SampleLevel(gLinearClamp, clamp(uvRef, 0.002, 0.998), 0), 0.02, 1.0);
            bestErr = abs(dSample - dBest);
            dBest = lerp(dBest, dSample, 0.65);
        }

        float2 ndcEst = ndcRot + (predT.xy - ndcRot * predT.z) * dBest;
        float2 uvEst = float2(ndcEst.x * 0.5 + 0.5, 0.5 - ndcEst.y * 0.5);
        float2 finalDispPx = abs(uvEst - uv01) * screenSize;

        if (!foundForegroundHit && bestErr > disocclusionThresh &&
            (dMaxSeen - dMinSeen) > disocclusionThresh && (finalDispPx.x + finalDispPx.y) > 2.0)
        {
            outDisoccluded = true;
        }
        outUvOld01 = uvEst;
    }
    else
    {
        outUvOld01 = uvRot01 + residualStrafeUV;
    }

    outSampleUV = lerp(uvMin, uvMax, outUvOld01);
    outInBounds = all(outSampleUV >= 0.0005) && all(outSampleUV <= 0.9995);
}

static float SampleDilatedHudMask(float2 uv01)
{
    float2 off = 3.25 / max(screenSize, float2(1.0, 1.0));
    float m = gHudMask.SampleLevel(gLinearClamp, uv01, 0);
    m = max(m, gHudMask.SampleLevel(gLinearClamp, clamp(uv01 + float2(-off.x, 0.0), 0.0, 1.0), 0));
    m = max(m, gHudMask.SampleLevel(gLinearClamp, clamp(uv01 + float2( off.x, 0.0), 0.0, 1.0), 0));
    m = max(m, gHudMask.SampleLevel(gLinearClamp, clamp(uv01 + float2(0.0, -off.y), 0.0, 1.0), 0));
    m = max(m, gHudMask.SampleLevel(gLinearClamp, clamp(uv01 + float2(0.0,  off.y), 0.0, 1.0), 0));
    return m;
}

static float3 SampleEdgeFill(float2 sampleUV, float2 rawUV, float2 pixelPos)
{
    float2 clampedUV = clamp(sampleUV, float2(0.001, 0.001), float2(0.999, 0.999));

    if (edgeFillMode == 0) // Black
        return float3(0.0, 0.0, 0.0);

    if (edgeFillMode == 1) // Clamped Edge
        return gFrameCurr.SampleLevel(gLinearClamp, clampedUV, 0).rgb;

    if (edgeFillMode == 2) // Soft Blur Stretch
    {
        float oobDist = length(sampleUV - clampedUV);
        float blurRadius = clamp(oobDist * 0.35 + 0.004, 0.003, 0.035);
        float3 acc = float3(0.0, 0.0, 0.0);
        [unroll]
        for (int y = -1; y <= 1; ++y)
        {
            [unroll]
            for (int x = -1; x <= 1; ++x)
            {
                float2 off = float2(x, y) * blurRadius;
                acc += gFrameCurr.SampleLevel(gLinearClamp, clamp(clampedUV + off, 0.001, 0.999), 0).rgb;
            }
        }
        float3 blurred = acc / 9.0;
        float fade = exp(-oobDist * 4.5);
        return blurred * lerp(0.55, 1.0, fade);
    }

    // Dithered Blend fallback
    float3 clampedCol = gFrameCurr.SampleLevel(gLinearClamp, clampedUV, 0).rgb;
    float3 rawCol = gFrameCurr.SampleLevel(gLinearClamp, rawUV, 0).rgb;
    float oob = saturate(length(sampleUV - clampedUV) * 14.0);
    float noise = InterleavedGradientNoise(pixelPos);
    float mask = step(noise, oob);
    return lerp(clampedCol, rawCol, mask * 0.75);
}

static bool TrySampleHistoryRing(float3 dirNew, out float3 outRgb)
{
    outRgb = float3(0.0, 0.0, 0.0);
    if (historyEnabled == 0 || historySlotCount <= 0)
        return false;

    float2 flowAtRot = float2(0.0, 0.0);
    float depthAtRot = 0.5;
    if (motionMode == 1 && extrapFactor > 0.001)
    {
        float3 rBase = RotateDir(dirNew, deltaYaw, deltaPitch);
        float2 uBase = clamp(ProjectRayToUV01(rBase), 0.002, 0.998);
        float4 f = gDenseFlowTex.SampleLevel(gLinearClamp, uBase, 0);
        if (f.z > 0.18) flowAtRot = f.xy;
    }
    else if (motionMode == 2 && depthValid != 0)
    {
        float3 rBase = RotateDir(dirNew, deltaYaw, deltaPitch);
        float2 uBase = clamp(ProjectRayToUV01(rBase), 0.002, 0.998);
        depthAtRot = clamp(gDepthTex.SampleLevel(gLinearClamp, uBase, 0), 0.02, 1.0);
    }

    // Slots are ordered newest (0 = t-1) to oldest (5 = t-6) with 6DoF rotation + translation/flow
    [loop]
    for (int i = 0; i < historySlotCount; ++i)
    {
        float4 slot = historySlots[i];
        if (slot.w < 0.5)
            continue;

        float3 raySlot = RotateDir(dirNew, deltaYaw + slot.x, deltaPitch + slot.y);
        if (raySlot.z <= 1e-4)
            continue;

        float2 slotUV = ProjectRayToUV01(raySlot);
        if (motionMode == 2 && depthValid != 0)
        {
            float3 ndcSlot = float3((raySlot.x / raySlot.z) / tanHalfFovX,
                                    (raySlot.y / raySlot.z) / tanHalfFovY,
                                    1.0);
            float3 tTot = predT + historyTrans[i].xyz;
            float2 shiftedNdc = ndcSlot.xy + (tTot.xy - ndcSlot.xy * tTot.z) * depthAtRot;
            slotUV = float2(shiftedNdc.x * 0.5 + 0.5, 0.5 - shiftedNdc.y * 0.5);
        }
        else if (motionMode == 1)
        {
            float2 slotFlow = float2(historyTrans[i].w, historyExtra[i].x);
            slotUV = slotUV + flowAtRot * extrapFactor + slotFlow;
        }

        if (all(slotUV >= 0.002) && all(slotUV <= 0.998))
        {
            float4 s = gHistoryRing.SampleLevel(gLinearClamp, float3(slotUV, slot.z), 0);
            if (s.a > 0.65)
            {
                outRgb = s.rgb;
                return true;
            }
        }
    }
    return false;
}

static float4 SampleSceneWarpedWithValidity(float2 uv01, float2 pixelPos)
{
    float2 rawUV = lerp(uvMin, uvMax, uv01);
    float2 sampleUV;
    float2 uvOld01;
    float3 dirNew;
    bool inBounds;
    bool disoccluded;
    ComputeReprojectedRay(uv01, sampleUV, uvOld01, dirNew, inBounds, disoccluded);

    bool hudGhostHole = false;
    if (inBounds && hudMaskEnabled != 0 && warpMode != 2)
    {
        // Only reject baked-in HUD ghosting when warp moved noticeably (> ~1.5 px)
        float motionPx = length((uvOld01 - uv01) * screenSize);
        if (motionPx > 1.5)
        {
            float warpedHud = SampleDilatedHudMask(uvOld01);
            if (warpedHud > min(hudThreshold, 0.45))
            {
                hudGhostHole = true;
            }
        }
    }

    if (inBounds && !hudGhostHole && !disoccluded)
    {
        return float4(SampleFrameSharp(sampleUV), 1.0);
    }

    // Try 6DoF History Ring for screen OOB and static HUD-ghost cutouts.
    // Skip History Ring on foreground disocclusion shadows so previously-occluding pillars never stamp onto newly revealed walls!
    if (!disoccluded)
    {
        float3 ringRgb;
        if (TrySampleHistoryRing(dirNew, ringRgb))
        {
            return float4(ringRgb, 1.0);
        }
    }

    // Pull-Push Inpainting mode leaves uncovered regions as alpha=0 holes for GPU inpainting
    if (edgeFillMode == 4)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }

    return float4(SampleEdgeFill(sampleUV, rawUV, pixelPos), 1.0);
}

static float DistToSegment(float2 p, float2 a, float2 b)
{
    float2 pa = p - a;
    float2 ba = b - a;
    float denom = max(dot(ba, ba), 1e-6);
    float h = saturate(dot(pa, ba) / denom);
    return length(pa - ba * h);
}

static float3 RenderOpticalFlowDebug(float2 uv01, float3 baseCol)
{
    float3 col = baseCol * 0.55;
    float2 gridMin = float2(0.15, 0.18);
    float2 gridMax = float2(0.85, 0.82);

    if (uv01.x >= gridMin.x && uv01.x <= gridMax.x && uv01.y >= gridMin.y && uv01.y <= gridMax.y)
    {
        float2 local = (uv01 - gridMin) / (gridMax - gridMin);
        float2 cellF = local * float2(gridCols, gridRows);
        uint2 cellIdx = min(uint2(cellF), uint2(gridCols - 1, gridRows - 1));
        float2 inCell = frac(cellF);

        float border = min(min(inCell.x, 1.0 - inCell.x), min(inCell.y, 1.0 - inCell.y));
        if (border < 0.03)
            col = lerp(col, float3(0.3, 0.55, 0.75), 0.45);

        BlockFlow bf = gFlowBlocks[cellIdx.y * gridCols + cellIdx.x];

        float2 cellCenterUV = gridMin + ((float2(cellIdx) + 0.5) / float2(gridCols, gridRows)) * (gridMax - gridMin);
        float2 centerPx = cellCenterUV * screenSize;
        float2 curPx = uv01 * screenSize;

        float2 scaleToScreen = screenSize / float2(max(flowW, 1u), max(flowH, 1u));
        float2 tipPx = centerPx + bf.dispPx * scaleToScreen * 1.5;

        float dLine = DistToSegment(curPx, centerPx, tipPx);
        float dDot = length(curPx - centerPx);
        float3 arrowCol = lerp(float3(0.95, 0.25, 0.25), float3(0.2, 1.0, 0.45), saturate(bf.confidence * 2.0));

        if (dDot < 3.5)
            col = float3(1.0, 1.0, 1.0);
        if (dLine < 2.0)
            col = arrowCol;
    }

    return col;
}

static float3 RenderHistoryRingDebug(float2 uv01)
{
    // Extended-FOV panorama view combining FrameCurr + 6 ring slots
    float2 ndcExt = float2(uv01.x * 2.0 - 1.0, 1.0 - uv01.y * 2.0);
    float extTanX = tanHalfFovX * historyFovScale;
    float extTanY = tanHalfFovY * historyFovScale;
    float3 dirExt = normalize(float3(ndcExt.x * extTanX, ndcExt.y * extTanY, 1.0));

    float3 outColor = float3(0.05, 0.06, 0.09);
    float2 currUV01 = ProjectRayToUV01(dirExt);
    float2 currSample = lerp(uvMin, uvMax, currUV01);
    bool inCurr = all(currSample >= 0.002) && all(currSample <= 0.998);
    float hud = (hudMaskEnabled != 0 && inCurr) ? gHudMask.SampleLevel(gLinearClamp, currUV01, 0) : 0.0;

    if (inCurr && hud < 0.35)
    {
        outColor = gFrameCurr.SampleLevel(gLinearClamp, currSample, 0).rgb;
    }
    else
    {
        for (int i = 0; i < historySlotCount; ++i)
        {
            float4 slot = historySlots[i];
            if (slot.w < 0.5) continue;
            float3 raySlot = RotateDir(dirExt, slot.x, slot.y);
            float2 slotUV = ProjectRayToUV01(raySlot);
            if (all(slotUV >= 0.002) && all(slotUV <= 0.998))
            {
                float4 s = gHistoryRing.SampleLevel(gLinearClamp, float3(slotUV, slot.z), 0);
                if (s.a > 0.65)
                {
                    outColor = s.rgb;
                    break;
                }
            }
        }
    }

    float2 innerMin = 0.5 - 0.5 / historyFovScale;
    float2 innerMax = 0.5 + 0.5 / historyFovScale;
    float2 distMin = abs(uv01 - innerMin) * screenSize;
    float2 distMax = abs(uv01 - innerMax) * screenSize;
    bool onX = (distMin.x < 2.0 || distMax.x < 2.0) && (uv01.y >= innerMin.y && uv01.y <= innerMax.y);
    bool onY = (distMin.y < 2.0 || distMax.y < 2.0) && (uv01.x >= innerMin.x && uv01.x <= innerMax.x);
    if (onX || onY)
        outColor = float3(0.2, 1.0, 0.35);

    return outColor;
}

static float3 DrawCrosshair(float2 pixelPos, float3 col)
{
    if (crosshairEnabled == 0)
        return col;

    float2 center = screenSize * 0.5;
    float2 d = abs(pixelPos - center);
    float arm = crosshairSize;
    float gap = 2.0;

    bool inHoriz = (d.y < 1.1) && (d.x >= gap) && (d.x <= gap + arm);
    bool inVert  = (d.x < 1.1) && (d.y >= gap) && (d.y <= gap + arm);
    bool inDot   = (length(d) < 1.3);

    bool inOutlineH = (d.y < 2.1) && (d.x >= gap - 1.0) && (d.x <= gap + arm + 1.0);
    bool inOutlineV = (d.x < 2.1) && (d.y >= gap - 1.0) && (d.y <= gap + arm + 1.0);
    bool inOutlineD = (length(d) < 2.3);

    if (inHoriz || inVert || inDot)
        return float3(0.15, 1.0, 0.35);
    if (inOutlineH || inOutlineV || inOutlineD)
        return float3(0.0, 0.0, 0.0);

    return col;
}

static float3 FinalizeComposite(float2 uv01, float2 pixelPos, float3 warpedColor, float3 rawColor)
{
    if (hudMaskEnabled != 0)
    {
        float maskVal = gHudMask.SampleLevel(gLinearClamp, uv01, 0);
        float hudAlpha = smoothstep(hudThreshold - 0.12, hudThreshold + 0.08, maskVal);
        warpedColor = lerp(warpedColor, rawColor, hudAlpha);
    }

    float3 outColor = warpedColor;
    if (debugView == 1) // A/B Split Screen (Left: Raw, Right: Warped)
    {
        float splitPx = abSplitPosition * screenSize.x;
        float distLine = abs(pixelPos.x - splitPx);
        outColor = (pixelPos.x < splitPx) ? rawColor : warpedColor;
        if (distLine < 1.5)
            outColor = float3(1.0, 0.85, 0.15);
    }

    return DrawCrosshair(pixelPos, outColor);
}

float4 PSReproject(VSOut input) : SV_Target
{
    float2 uv01 = input.pos.xy / max(screenSize, float2(1.0, 1.0));
    float2 rawUV = lerp(uvMin, uvMax, uv01);
    float3 rawColor = gFrameCurr.SampleLevel(gLinearClamp, rawUV, 0).rgb;

    if (debugView == 4)
        return float4(RenderHistoryRingDebug(uv01), 1.0);

    if (debugView == 2)
    {
        float maskVal = gHudMask.SampleLevel(gLinearClamp, uv01, 0);
        return float4(lerp(rawColor * 0.45, TurboHeatmap(maskVal), 0.72), 1.0);
    }

    if (debugView == 3)
        return float4(RenderOpticalFlowDebug(uv01, rawColor), 1.0);

    if (debugView == 5)
    {
        float4 df = gDenseFlowTex.SampleLevel(gLinearClamp, uv01, 0);
        float mag = saturate(length(df.xy) * 28.0);
        float ang = atan2(df.y, df.x);
        float3 dirCol = float3(
            0.5 + 0.5 * cos(ang),
            0.5 + 0.5 * cos(ang - 2.094395),
            0.5 + 0.5 * cos(ang + 2.094395)
        );
        return float4(lerp(rawColor * 0.45, dirCol, mag * saturate(df.z * 1.5)), 1.0);
    }

    if (debugView == 6)
    {
        float dVal = gDepthTex.SampleLevel(gLinearClamp, uv01, 0);
        return float4(lerp(rawColor * 0.25, TurboHeatmap(dVal), (depthValid != 0) ? 0.85 : 0.15), 1.0);
    }

    if (latewarpActive != 0)
    {
        float3 lwColor = gLatewarpOut.SampleLevel(gLinearClamp, uv01, 0).rgb;
        return float4(FinalizeComposite(uv01, input.pos.xy, lwColor, rawColor), 1.0);
    }

    float4 warpedWithAlpha = SampleSceneWarpedWithValidity(uv01, input.pos.xy);
    if (pullPushPass != 0)
    {
        // Stage 1: write warped background + validity alpha to intermediate buffer for Pull-Push inpaint
        return warpedWithAlpha;
    }

    return float4(FinalizeComposite(uv01, input.pos.xy, warpedWithAlpha.rgb, rawColor), 1.0);
}

float4 PSCompositeFinal(VSOut input) : SV_Target
{
    float2 uv01 = input.pos.xy / max(screenSize, float2(1.0, 1.0));
    float2 rawUV = lerp(uvMin, uvMax, uv01);
    float3 rawColor = gFrameCurr.SampleLevel(gLinearClamp, rawUV, 0).rgb;

    float4 warped = gWarpedTex.SampleLevel(gLinearClamp, uv01, 0);
    float3 sceneRgb = warped.rgb;
    if (warped.a < 0.5)
    {
        float4 inpainted = gInpaintTex.SampleLevel(gLinearClamp, uv01, 0);
        sceneRgb = (inpainted.a > 0.05) ? inpainted.rgb : gFrameCurr.SampleLevel(gLinearClamp, rawUV, 0).rgb;
    }

    return float4(FinalizeComposite(uv01, input.pos.xy, sceneRgb, rawColor), 1.0);
}
