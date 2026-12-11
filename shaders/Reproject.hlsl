// Reproject.hlsl
// Pass A: Fullscreen 3DoF perspective ray reprojection, history/edge gap fill,
// HUD restoration, debug visualization modes, and zero-lag SDF crosshair.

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
    int    edgeFillMode;      // 0=Black, 1=ClampedEdge, 2=SoftBlurStretch, 3=DitheredBlend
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
};

struct BlockFlow
{
    float2 dispPx;
    float  confidence;
    float  blockVar;
};

Texture2D<float4>          gFrameCurr   : register(t0);
Texture2D<float>           gHudMask     : register(t1);
Texture2D<float4>          gHistoryCurr : register(t2);
StructuredBuffer<BlockFlow> gFlowBlocks : register(t3);
SamplerState               gLinearClamp : register(s0);

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSFullscreen(uint vid : SV_VertexID)
{
    VSOut o;
    float2 p = float2((vid << 1) & 2, vid & 2);
    o.uv = float2(p.x, 1.0 - p.y);
    o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);
    o.uv = float2(o.pos.x * 0.5 + 0.5, 0.5 - o.pos.y * 0.5);
    return o;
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

static void ComputeReprojectedRay(float2 uv01, out float2 outSampleUV, out float3 outRayOld, out bool outValid)
{
    if (warpMode == 2) // Off
    {
        outSampleUV = lerp(uvMin, uvMax, uv01);
        outRayOld = float3(0, 0, 1);
        outValid = true;
        return;
    }

    if (warpMode == 1) // 2D Planar Shift
    {
        float2 uvSpan = uvMax - uvMin;
        float shiftX = (deltaYaw / max(2.0 * tanHalfFovX, 0.1)) * uvSpan.x;
        float shiftY = (-deltaPitch / max(2.0 * tanHalfFovY, 0.1)) * uvSpan.y;
        float2 baseUV = lerp(uvMin, uvMax, uv01);
        outSampleUV = baseUV + float2(shiftX, shiftY);
        float2 ndc = float2(uv01.x * 2.0 - 1.0, 1.0 - uv01.y * 2.0);
        outRayOld = normalize(float3(ndc.x * tanHalfFovX + deltaYaw, ndc.y * tanHalfFovY + deltaPitch, 1.0));
        outValid = all(outSampleUV >= 0.0) && all(outSampleUV <= 1.0);
        return;
    }

    // 3DoF Perspective Ray Reprojection
    float2 ndc = float2(uv01.x * 2.0 - 1.0, 1.0 - uv01.y * 2.0);
    float3 dirNew = normalize(float3(ndc.x * tanHalfFovX, ndc.y * tanHalfFovY, 1.0));

    float cp = cos(deltaPitch);
    float sp = sin(deltaPitch);
    float3 r1 = float3(
        dirNew.x,
        dirNew.y * cp + dirNew.z * sp,
       -dirNew.y * sp + dirNew.z * cp
    );

    float cy = cos(deltaYaw);
    float sy = sin(deltaYaw);
    float3 r2 = float3(
        r1.x * cy + r1.z * sy,
        r1.y,
       -r1.x * sy + r1.z * cy
    );

    outRayOld = r2;
    if (r2.z <= 1e-4)
    {
        outSampleUV = float2(-1.0, -1.0);
        outValid = false;
        return;
    }

    float2 ndcOld = float2((r2.x / r2.z) / tanHalfFovX, (r2.y / r2.z) / tanHalfFovY);
    float2 uvOld01 = float2(ndcOld.x * 0.5 + 0.5, 0.5 - ndcOld.y * 0.5);
    outSampleUV = lerp(uvMin, uvMax, uvOld01);
    outValid = all(outSampleUV >= 0.0005) && all(outSampleUV <= 0.9995);
}

static float3 SampleEdgeFill(float2 sampleUV, float2 rawUV, float2 pixelPos)
{
    float2 clampedUV = clamp(sampleUV, float2(0.001, 0.001), float2(0.999, 0.999));

    if (edgeFillMode == 0) // Black
    {
        return float3(0.0, 0.0, 0.0);
    }
    if (edgeFillMode == 1) // Clamped Edge
    {
        return gFrameCurr.SampleLevel(gLinearClamp, clampedUV, 0).rgb;
    }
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
        // Gentle vignette at large OOB distances
        float fade = exp(-oobDist * 4.5);
        return blurred * lerp(0.55, 1.0, fade);
    }

    // 3: Dithered Blend between clamped warped edge and raw unwarped fallback
    float3 clampedCol = gFrameCurr.SampleLevel(gLinearClamp, clampedUV, 0).rgb;
    float3 rawCol = gFrameCurr.SampleLevel(gLinearClamp, rawUV, 0).rgb;
    float oob = saturate(length(sampleUV - clampedUV) * 14.0);
    float noise = InterleavedGradientNoise(pixelPos);
    float mask = step(noise, oob);
    return lerp(clampedCol, rawCol, mask * 0.75);
}

static float3 SampleSceneWarped(float2 uv01, float2 pixelPos)
{
    float2 rawUV = lerp(uvMin, uvMax, uv01);
    float2 sampleUV;
    float3 rayOld;
    bool inBounds;
    ComputeReprojectedRay(uv01, sampleUV, rayOld, inBounds);

    if (inBounds)
    {
        return gFrameCurr.SampleLevel(gLinearClamp, sampleUV, 0).rgb;
    }

    // Try Background History Cache first for out-of-bounds rays
    float3 fallback = SampleEdgeFill(sampleUV, rawUV, pixelPos);
    if (historyEnabled != 0 && rayOld.z > 1e-4)
    {
        float extTanX = tanHalfFovX * historyFovScale;
        float extTanY = tanHalfFovY * historyFovScale;
        float2 ndcExt = float2((rayOld.x / rayOld.z) / extTanX, (rayOld.y / rayOld.z) / extTanY);
        float2 histUV = float2(ndcExt.x * 0.5 + 0.5, 0.5 - ndcExt.y * 0.5);
        if (all(histUV >= 0.001) && all(histUV <= 0.999))
        {
            float4 hist = gHistoryCurr.SampleLevel(gLinearClamp, histUV, 0);
            return lerp(fallback, hist.rgb, saturate(hist.a));
        }
    }
    return fallback;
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
    // Dim background slightly so motion grid stands out
    float3 col = baseCol * 0.55;

    // Central 70% x 65% grid bounds matching OpticalFlow.hlsl
    float2 gridMin = float2(0.15, 0.18);
    float2 gridMax = float2(0.85, 0.82);

    if (uv01.x >= gridMin.x && uv01.x <= gridMax.x && uv01.y >= gridMin.y && uv01.y <= gridMax.y)
    {
        float2 local = (uv01 - gridMin) / (gridMax - gridMin);
        float2 cellF = local * float2(gridCols, gridRows);
        uint2 cellIdx = min(uint2(cellF), uint2(gridCols - 1, gridRows - 1));
        float2 inCell = frac(cellF);

        // Draw subtle grid lines
        float border = min(min(inCell.x, 1.0 - inCell.x), min(inCell.y, 1.0 - inCell.y));
        if (border < 0.03)
            col = lerp(col, float3(0.3, 0.55, 0.75), 0.45);

        BlockFlow bf = gFlowBlocks[cellIdx.y * gridCols + cellIdx.x];

        // Cell center and arrow vector in pixel space
        float2 cellCenterUV = gridMin + ((float2(cellIdx) + 0.5) / float2(gridCols, gridRows)) * (gridMax - gridMin);
        float2 centerPx = cellCenterUV * screenSize;
        float2 curPx = uv01 * screenSize;

        // Scale downscaled displacement (160x90) to screen pixels for clear visualization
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

float4 PSReproject(VSOut input) : SV_Target
{
    float2 uv01 = input.uv;
    float2 rawUV = lerp(uvMin, uvMax, uv01);
    float3 rawColor = gFrameCurr.SampleLevel(gLinearClamp, rawUV, 0).rgb;

    float3 outColor = rawColor;

    if (debugView == 4) // History Cache Debug View
    {
        float4 hist = gHistoryCurr.SampleLevel(gLinearClamp, uv01, 0);
        outColor = lerp(float3(0.06, 0.06, 0.09), hist.rgb, saturate(hist.a));
        // Draw green rectangle showing the primary FrameCurr FOV inside the extended cache
        float2 innerMin = 0.5 - 0.5 / historyFovScale;
        float2 innerMax = 0.5 + 0.5 / historyFovScale;
        float2 distMin = abs(uv01 - innerMin) * screenSize;
        float2 distMax = abs(uv01 - innerMax) * screenSize;
        bool onX = (distMin.x < 2.0 || distMax.x < 2.0) && (uv01.y >= innerMin.y && uv01.y <= innerMax.y);
        bool onY = (distMin.y < 2.0 || distMax.y < 2.0) && (uv01.x >= innerMin.x && uv01.x <= innerMax.x);
        if (onX || onY)
            outColor = float3(0.2, 1.0, 0.35);
        return float4(outColor, 1.0);
    }

    if (debugView == 2) // HUD Mask Heatmap
    {
        float maskVal = gHudMask.SampleLevel(gLinearClamp, uv01, 0);
        float3 heat = TurboHeatmap(maskVal);
        outColor = lerp(rawColor * 0.45, heat, 0.72);
        return float4(outColor, 1.0);
    }

    if (debugView == 3) // Optical Flow Grid
    {
        outColor = RenderOpticalFlowDebug(uv01, rawColor);
        return float4(outColor, 1.0);
    }

    // Standard warped result (used by FinalOutput and right side of ABSplitScreen)
    float3 warped = SampleSceneWarped(uv01, input.pos.xy);
    if (hudMaskEnabled != 0)
    {
        float maskVal = gHudMask.SampleLevel(gLinearClamp, uv01, 0);
        float hudAlpha = smoothstep(hudThreshold - 0.10, hudThreshold + 0.10, maskVal);
        warped = lerp(warped, rawColor, hudAlpha);
    }

    if (debugView == 1) // A/B Split Screen (Left: Raw, Right: Warped)
    {
        float splitPx = abSplitPosition * screenSize.x;
        float distLine = abs(input.pos.x - splitPx);
        outColor = (input.pos.x < splitPx) ? rawColor : warped;
        if (distLine < 1.5)
            outColor = float3(1.0, 0.85, 0.15);
    }
    else
    {
        outColor = warped;
    }

    outColor = DrawCrosshair(input.pos.xy, outColor);
    return float4(outColor, 1.0);
}
