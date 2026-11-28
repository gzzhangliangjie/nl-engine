// M-ASG2：GTAO 三段 compute（--gtao，nanite deferred 链专用）。
//
// 思路参照（抄思路不抄代码）：XeGTAO v1.30 / bevy ssao.wesl（VBAO 改）——
// 视空间重建 + horizon 位掩码切片 + s² 采样分布 + 深度差边缘感知空间降噪。
// 三处对照（2026-11-25 开工实读）：Carrot 无 AO 实现；UE Renderer/Private
// 该目录无 GTAO 文件；bevy ssao 模块为本体参照。
//
// 确定性口径：bevy 的时间抖动（frame_count + Hilbert LUT）不采用——bytes 基线
// 确定性要求，噪声改固定像素哈希 + R2 低差异序列（确定性等价物）。
//
// 深度源 = gtaoDepth_（t0Depth_ 瞬态 CopySource 拷贝，velocity prepass 先例）——
// 在 ECS forward 叠画**之后**拷贝，天然含全场景深度；ECS 叠画像素无法线
//（gtaoNormal_ 清零标记）→ 深度 3-tap 反投影回退（probe gather 同款思路，
// NDC 约定照 gbuffer_common.gbReconstructWorldPos 单源口径）。compose 乘进
// hdrSceneColor_（RMW，SSR csSSRCompose 同款）在 ECS 叠画之后、tonemap 之前。
//
// 半分辨率：AO 两张 R32_FLOAT ping-pong（typed UAV load 核心保证格式）。
// 法线 RT = R16G16B16A16F（matResolve MRT2 写：RG=八面体法线 B=rough A=metal；
// GTAO 本体只消费 RG——AO 与 rough/metal 无关）。
//
// 资源（SPIR-V 平移 b→256 t→0 s→128 u→384；本链独立布局，禁 [[vk::binding]]）：
//   csGtao:        b0 + t0(深度) + t1(法线) + u0(AO ping)
//   csGtaoDenoise: b0 + t0(深度) + t2(AO ping) + u0(AO pong)
//   csGtaoCompose: b0 + t2(AO pong) + u1(hdrSceneColor_ RMW)
// 每入口独立 BindingLayout（SSR 先例：布局只列该入口实际消费的资源；
// 同文件资源寄存器独占——t0 深度/t1 法线/t2 AO 读、u0 AO 写/u1 hdr）。

cbuffer GtaoConstants : register(b0)
{
    float4x4 g_view;        // 保留槽位（不再消费——fp.view 在 pulling/ecs 路径未填，
                            // 全零阵曾致 pC=NaN 全 skip，2026-11-25 实锤移除依赖）
    float4x4 g_invViewProj; // clip→world（gbReconstructWorldPos 同源约定）
    float4   g_cameraPos;   // xyz = 世界空间相机（params.eye，可靠）
    float4   g_size;        // x=fullW y=fullH z=halfW w=halfH
    float4   g_params;      // x=radius(世界) y=intensity z=thickness(=0.15*radius) w=proj00
    // 世界空间切片基（CPU 由 invViewProj 数值差分推导，与 fp.view 无关）：
    //   right = 屏幕 +x 世界方向；up = 视空间 +y 世界方向（= 屏幕 -y）；
    //   axis = 视轴（世界空间，指向远方）。切片/采样方向全部由这三个基构成。
    float4   g_right;
    float4   g_up;
    float4   g_axis;
};

Texture2D<float>  g_depth    : register(t0);   // gtaoDepth_（D32 拷贝，Load 读）
Texture2D<float4> g_normalRT : register(t1);   // gtaoNormal_（RGBA16F 八面体）
Texture2D<float>  g_aoIn     : register(t2);   // denoise 读 ping / compose 读 pong（R32F）
RWTexture2D<float>  g_aoOut  : register(u0);   // csGtao/denoise 写（R32F）
RWTexture2D<float4> g_hdr    : register(u1);   // compose：hdrSceneColor_ RMW

static const uint   kGtaoSlices      = 4u;    // SLICE_COUNT（XeGTAO 起步值）
static const uint   kGtaoSamplesSide = 6u;    // SAMPLES_PER_SLICE_SIDE（单侧）
static const float  kPi              = 3.14159265f;

// —— 八面体解码（编码端在 material.slang psMatResolveGtao::gbEncodeOcta）——
float3 gbDecodeOcta(float2 e)
{
    float2 f = e * 2.0f - 1.0f;
    float3 n = float3(f.x, f.y, 1.0f - abs(f.x) - abs(f.y));
    if (n.z < 0.0f)
        n.xy = (1.0f - abs(n.yx))
             * float2(f.x >= 0.0f ? 1.0f : -1.0f, f.y >= 0.0f ? 1.0f : -1.0f);
    return normalize(n);
}

float gtaoAcos(float x) { return acos(clamp(x, -1.0f, 1.0f)); }

// NDC 约定照 gbuffer_common.gbReconstructWorldPos（ndc=(2u-1, 1-2v)，列主序 mul）。
float3 gtaoReconstructWorldPos(uint2 fullPix, float deviceZ, float2 fullSize)
{
    float2 uv  = (float2(fullPix) + 0.5f) / fullSize;
    float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
    float4 h   = mul(g_invViewProj, float4(ndc, deviceZ, 1.0f));
    return h.xyz / h.w;
}

// 视空间重建：世界反投影 + g_view（帧内世界→视同源矩阵）。
float3 gtaoReconstructViewPos(uint2 fullPix, float deviceZ, float2 fullSize)
{
    const float3 wp = gtaoReconstructWorldPos(fullPix, deviceZ, fullSize);
    return mul(g_view, float4(wp, 1.0f)).xyz;
}

// —— horizon 位掩码（bevy ssao.wesl updateSectors/processSample 同构）——
uint gtaoUpdateSectors(float minHorizon, float maxHorizon,
                       float samplesPerSlice, uint bitmask)
{
    const uint start = uint(minHorizon * samplesPerSlice);
    const float spanF = (maxHorizon - minHorizon) * samplesPerSlice;
    const uint span = uint(ceil(spanF));
    bitmask |= (span >= 32u) ? 0xFFFFFFFFu : (((1u << span) - 1u) << start);
    return bitmask;
}

void gtaoProcessSample(float3 deltaPos, float3 viewVec, float dirSign,
                       float2 nBase, float samplesPerSlice, inout uint bitmask)
{
    const float3 deltaBack = deltaPos - viewVec * g_params.z;   // thickness
    float2 fb = float2(
        gtaoAcos(dot(normalize(deltaPos), viewVec)),
        gtaoAcos(dot(normalize(deltaBack), viewVec)));
    fb = saturate(dirSign * (-fb) * (1.0f / kPi) + nBase);
    fb = (dirSign < 0.0f) ? fb.xy : fb.yx;
    bitmask = gtaoUpdateSectors(fb.x, fb.y, samplesPerSlice, bitmask);
}

// 全场景深度 Load（越界/天空 = 1.0f 返回值由调用方处理）。
float gtaoLoadDepth(int2 fullPix, int2 fullSizeI)
{
    const int2 q = clamp(fullPix, int2(0, 0), fullSizeI - int2(1, 1));
    return g_depth.Load(int3(q, 0)).x;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void csGtao(uint3 tid : SV_DispatchThreadID)
{
    const uint2 halfPix = tid.xy;
    const uint2 fullPix = halfPix * 2u;
    const float2 fullSize = g_size.xy;
    if (fullPix.x >= uint(g_size.x) || fullPix.y >= uint(g_size.y))
        return;

    // ---- 中心深度/世界位置（世界空间 GTAO：视空间依赖全部移除——fp.view 在
    // pulling/ecs 路径未填（全零），pC 曾 NaN → NaN 保护全 skip → AO≡1.0，
    // 2026-11-25 procviz 全黑实锤；重建/视线/切片全部改世界空间口径）----
    const int2  fullSizeI = int2(fullSize);
    const float zC = g_depth.Load(int3(int2(fullPix), 0)).x;
    if (zC >= 1.0f) {   // 天空/远景空像素：无遮蔽
        g_aoOut[halfPix] = 1.0f;
        return;
    }
    const float3 pC = gtaoReconstructWorldPos(fullPix, zC, fullSize);

    // ---- 法线：RT 八面体优先（已是世界空间），零标记走深度 3-tap 回退 ----
    float3 n;
    const float4 gb = g_normalRT.Load(int3(int2(fullPix), 0));
    if (dot(gb.xy, gb.xy) > 1.0e-6f) {
        n = gbDecodeOcta(gb.xy);
    } else {
        // 3-tap：右/上邻域反投影 cross（probe_gather.gatherNormalFromDepth 同款思路）
        const float zr = gtaoLoadDepth(int2(fullPix) + int2(1, 0), fullSizeI);
        const float zu = gtaoLoadDepth(int2(fullPix) + int2(0, 1), fullSizeI);
        const float3 wR = gtaoReconstructWorldPos(uint2(clamp(int2(fullPix) + int2(1, 0), int2(0, 0), fullSizeI - int2(1, 1))), zr, fullSize);
        const float3 wU = gtaoReconstructWorldPos(uint2(clamp(int2(fullPix) + int2(0, 1), int2(0, 0), fullSizeI - int2(1, 1))), zu, fullSize);
        const float3 cn = cross(wR - pC, wU - pC);
        n = (dot(cn, cn) > 1.0e-12f) ? normalize(cn) : float3(0.0f, 0.0f, 1.0f);
    }

    // ---- 确定性噪声：固定像素哈希 + R2 序列（无 frame_count）----
    const uint hIdx = halfPix.x * 1973u + halfPix.y * 9277u
                    + (halfPix.x * halfPix.y) * 26699u;
    const float2 noise = fract(0.5f
        + float2(float(hIdx & 0xFFFFu), float((hIdx >> 16) & 0xFFFFu))
          * float2(0.754877666f, 0.569840291f));

    const float3 viewVec = normalize(g_cameraPos.xyz - pC);   // 指向相机（世界）
    const float radius = max(g_params.x, 1.0e-4f);
    // 采样尺度：世界半径 → 全分辨率 uv 偏移。视空间深度 = 沿视轴距离（世界）。
    const float zv = max(dot(pC - g_cameraPos.xyz, g_axis.xyz), 1.0e-4f);
    const float sampleScale = (0.5f * radius * g_params.w) / zv;
    const float sliceCount = float(kGtaoSlices);
    const float samplesPerSliceSide = float(kGtaoSamplesSide);

    uint occluded = 0u;
    for (uint s = 0u; s < kGtaoSlices; ++s) {
        const float slice = float(s) + noise.x;
        const float phi = (kPi / sliceCount) * slice;
        const float2 omega = float2(cos(phi), sin(phi));

        // 切片方向（世界）：屏幕平面 2D 旋转 → right/up 基组合
        //（bevy 视空间 (omega.x, omega.y, 0) 的世界等价——屏幕 uv 与视空间 xy
        // 同构，y 翻转由 up 基约定吸收）。
        const float3 direction = normalize(g_right.xyz * omega.x + g_up.xyz * omega.y);
        const float3 orthoDir = direction - (dot(direction, viewVec) * viewVec);
        const float3 axisV = cross(direction, viewVec);
        const float3 projN = n - axisV * dot(n, axisV);
        const float projLen = length(projN);

        const float signNorm = sign(dot(orthoDir, projN));
        const float cosNorm = saturate(dot(projN, viewVec) / max(projLen, 1.0e-6f));
        const float2 nBase = float2((1.5707963f - signNorm * gtaoAcos(cosNorm))
                                    * (1.0f / kPi));

        uint bitmask = 0u;
        const float2 sampleMul = float2(omega.x, -omega.y) * sampleScale;
        for (uint t = 0u; t < kGtaoSamplesSide; ++t) {
            float sn = (float(s) + float(t) * samplesPerSliceSide) * 0.6180339887f;
            sn = fract(noise.y + sn);
            float ss = (float(t) + sn) / samplesPerSliceSide;
            ss *= ss;   // XeGTAO s² 采样分布
            const float2 sample = ss * sampleMul;

            // 采样点：全分辨率 uv 偏移 → 深度 Load → 视空间重建
            const float2 upix = float2(fullPix) + 0.5f;
            const int2 q1 = int2(round((upix + sample * fullSize) - 0.5f));
            const int2 q2 = int2(round((upix - sample * fullSize) - 0.5f));
            const float z1 = gtaoLoadDepth(q1, fullSizeI);
            const float z2 = gtaoLoadDepth(q2, fullSizeI);
            const float3 p1 = (z1 >= 1.0f)
                ? pC + float3(1.0e4f, 1.0e4f, 1.0e4f)
                : gtaoReconstructWorldPos(uint2(q1), z1, fullSize);
            const float3 p2 = (z2 >= 1.0f)
                ? pC + float3(1.0e4f, 1.0e4f, 1.0e4f)
                : gtaoReconstructWorldPos(uint2(q2), z2, fullSize);

            // NaN 保护：近零采样对遮蔽无贡献（且 NaN 会使 dot 判 false 全跳），
            // 直接跳过。
            const float3 d1 = p1 - pC;
            const float3 d2 = p2 - pC;
            if (dot(d1, d1) > 1.0e-8f)
                gtaoProcessSample(d1, viewVec, -1.0f, nBase,
                                  samplesPerSliceSide * 2.0f, bitmask);
            if (dot(d2, d2) > 1.0e-8f)
                gtaoProcessSample(d2, viewVec, 1.0f, nBase,
                                  samplesPerSliceSide * 2.0f, bitmask);
        }
        occluded += countbits(bitmask);
    }

    float visibility = 1.0f - float(occluded)
                     / (sliceCount * 2.0f * samplesPerSliceSide);
    visibility = clamp(visibility, 0.03f, 1.0f);
    g_aoOut[halfPix] = visibility;
}

// ============================================================================
// 空间降噪（3×3 边缘感知双边滤波，bevy spatial_denoise 思路）：
// 权重 = AO 相似度 × 深度差门（全分辨率深度比对，斜面容差）。
// ============================================================================
[shader("compute")]
[numthreads(8, 8, 1)]
void csGtaoDenoise(uint3 tid : SV_DispatchThreadID)
{
    const uint2 p = tid.xy;
    const int2 halfSizeI = int2(g_size.zw);
    if (p.x >= uint(g_size.z) || p.y >= uint(g_size.w))
        return;

    const float2 fullSize = g_size.xy;
    const int2  fullSizeI = int2(fullSize);
    const float2 uScale = fullSize / g_size.zw;   // half→full 缩放

    const float c = g_aoIn.Load(int3(int2(p), 0)).x;
    const float zC = gtaoLoadDepth(int2(p) * int2(2, 2), fullSizeI);

    float acc = c;
    float wSum = 1.0f;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0)
                continue;
            const int2 q = clamp(int2(p) + int2(dx, dy), int2(0, 0), halfSizeI - int2(1, 1));
            const float an = g_aoIn.Load(int3(q, 0)).x;
            const float zN = gtaoLoadDepth(int2(q) * int2(2, 2), fullSizeI);
            // AO 相似度权重 + 深度差边缘门（斜面容差 = 中心深度比例尺）
            const float wAo = exp(-abs(an - c) * 12.0f);
            const float wZ  = exp(-abs(zN - zC) / (zC * 0.02f + 1.0e-4f));
            acc += an * wAo * wZ;
            wSum += wAo * wZ;
        }
    }
    g_aoOut[p] = acc / wSum;
}

// ============================================================================
// 合成：半分辨率 AO 双线性上采样 → intensity 调制 → RMW 乘进 hdrSceneColor_
//（u0 全替换，SSR csSSRCompose 同款；manual bilinear = 免 sampler 绑定项）。
// ============================================================================
[shader("compute")]
[numthreads(8, 8, 1)]
void csGtaoCompose(uint3 tid : SV_DispatchThreadID)
{
    const uint2 p = tid.xy;
    if (p.x >= uint(g_size.x) || p.y >= uint(g_size.y))
        return;

    const float2 fullSize = g_size.xy;
    const int2 halfSizeI = int2(g_size.zw);

    // manual bilinear：uv → 半分辨率栅格，四 tap Load 手工插值
    const float2 uv = (float2(p) + 0.5f) / fullSize;
    const float2 hp = uv * g_size.zw - 0.5f;
    const int2 i0 = int2(floor(hp));
    const float2 f = hp - float2(i0);
    const int2 ia = clamp(i0, int2(0, 0), halfSizeI - int2(1, 1));
    const int2 ib = clamp(i0 + int2(1, 0), int2(0, 0), halfSizeI - int2(1, 1));
    const int2 ic = clamp(i0 + int2(0, 1), int2(0, 0), halfSizeI - int2(1, 1));
    const int2 id = clamp(i0 + int2(1, 1), int2(0, 0), halfSizeI - int2(1, 1));
    const float a00 = g_aoIn.Load(int3(ia, 0)).x;
    const float a10 = g_aoIn.Load(int3(ib, 0)).x;
    const float a01 = g_aoIn.Load(int3(ic, 0)).x;
    const float a11 = g_aoIn.Load(int3(id, 0)).x;
    const float ao = lerp(lerp(a00, a10, f.x), lerp(a01, a11, f.x), f.y);

    // intensity 调制：aoApplied = 1 - (1 - ao) * intensity（intensity=1 纯 AO）
    const float aoApplied = 1.0f - (1.0f - ao) * g_params.y;

    float4 c = g_hdr.Load(int2(p));
    c.rgb *= aoApplied;
    c.a = 1.0f;
    g_hdr[int2(p)] = c;
}
