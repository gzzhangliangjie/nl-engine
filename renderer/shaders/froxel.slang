// M-GIV0：froxel 体积雾三段 compute（--froxel-density > 0 开启，缺省关 = 基线
// bytes 零扰动）。GI/体积轨（gi-vol）第一个里程碑。
//
// 思路参照（抄思路不抄码）：UE VolumetricFog.cpp / VolumetricFogVoxelization.cpp /
// VolumetricRenderTarget.cpp（视锥 froxel 网格 + 逐格散射注入 + Z 方向积分 +
// 全屏 resolve 按深度采样）；bevy volumetric_fog.wesl 定为简化路线的对照（bevy
// 是体积 AABB 逐像素 raymarch，无 froxel 网格——不取）。Carrot 无体积雾参考
//（只有解析距离雾 fogColor/fogDistance，2026-11-27 实读确认，不硬凑）。
//
// 拍板口径（docs/gi-vol/GIV0-OPTIONS.md §3，2026-11-27）：
//   判定 1 = A：XY 每格 16px + Z=64 指数分布（UE 对齐）；
//   判定 2 = A：无时域重投影（froxel 散射注入为解析 Beer-Lambert，确定性无噪，
//               闪烁实测出现再立项）；
//   判定 3 = 固定编排：三 compute 直调（scene.draw 内部链，GTAO 先例），
//               不进 RenderGraph；
//   判定 4 = α：串联介质——解析高度雾五点接线一行不改，froxel resolve 作为
//               第二独立介质 RMW 串接在 hdrSceneColor_（tonemap 前）：
//               col_out = col_in × T_froxel + S_froxel。两套密度参数独立调。
//
// 光注入（M-GIV0 范围）：环境 + 键方向灯（无影，均匀场）。
// M-GIV1（体积光柱）：csFroxeFillShadow 第四入口——键方向灯注入乘 shadow
// visibility（经典 shadowMap 数组 b2/t7 直绑，判定 1=A 单灯 / 2=B 4-tap 手工
// bilinear 各自比较取平均 / 4=A 独立 PSO+布局，--froxel-shadow 缺省 0 走原
// csFroxeFill = M-GIV0 bytes/状态零扰动）。拍板口径 docs/gi-vol/GIV1-OPTIONS.md §5。
//
// Z 分布：t(u) = near · exp(u · ln(far/near))，u ∈ [0,1] 均分 GD 切片（UE
// GridZParams 指数式同构）。切片 i 覆盖视深度 [t(i/GD), t((i+1)/GD)]。
//
// 资源（SPIR-V 平移 b→256 t→0 s→128 u→384；本链独立布局，禁 [[vk::binding]]）：
//   csFroxeFill:      b0 + u0(填充 3D RGBA16F：rgb=注入散射 J, a=消光 σ_e)
//   csFroxeFillShadow:b0 + b1(ShadowConstants 320B) + t3(shadowMap R32F 数组)
//                     + u0(填充 3D 同上)
//   csFroxeIntegrate: b0 + t1(填充 3D) + u1(积分 3D RGBA16F：rgb=累计散射, a=透射率 T)
//   csFroxeResolve:   b0 + t0(深度 D32 拷贝) + t2(积分 3D) + u2(hdrSceneColor_ RMW)
// 每入口独立 BindingLayout（SSR/GTAO 先例：布局只列该入口实际消费的资源；
// 同文件资源寄存器独占）。
//
// 确定性口径：无 jitter、无随机采样——全解析闭式，同输入同 bytes（GTAO 文件
// 头同款要求；M-GIV0 无时域链的拍板根因之一）。阴影采样同款：固定 4 tap、
// 固定 bias（b2 y 分量），无抖动。

cbuffer FroxeConstants : register(b0)
{
    float4x4 g_invViewProj; // clip→world（gbReconstructWorldPos 同源约定）
    float4   g_eye;         // xyz = 世界空间相机（params.eye，可靠）
    float4   g_size;        // x=fullW y=fullH z=GW w=GH（froxel 网格 XY）
    float4   g_zParams;     // x=near y=far z=ln(far/near) w=GD 切片数
    float4   g_fog;         // x=density(1/m) y=height(衰减尺度 m) z=baseY w=phaseG
    float4   g_light;       // xyz = 指向光源方向（direct.slang g_lightDirW 同款）, w=强度
    float4   g_lightCol;    // rgb = 灯色, w = 环境系数
    float4   g_ambient;     // rgb = 环境色, w = 未用
    float4   g_shadow;      // M-GIV1：x=阴影注入开关(0/1) y=shadow 槽位 z/w 未用
                           //（CB 176→192B；旧入口不引用此字段，slang 消除后其
                           // blob 内 cbuffer 仍 176B——缓冲区按 192B 建，双 blob 共用）
};

// M-GIV1：b1 直绑 psScene 同款 ShadowConstantsCB（320B，scene.hpp 静态断言逐字节
// 对应；M-E1b.4）。场景 draw 每帧无条件写（enabled=0 也写零版），shadow pass 先于
// 主 pass → drawFroxe（tonemap 出口）时点同帧有效。
cbuffer ShadowConstants : register(b1)
{
    float4x4 g_shadowVP[4];      // 4 个正交 lightViewProj（列主序，D3D z∈[0,1]）
    float4   g_shadowParams[4];  // x=enabled y=depthBias z=mapSize w=hwPcf（本链恒手工比较，不读 w）
};

Texture2D<float>    g_depth   : register(t0);  // froxeDepth_（D32 拷贝，Load 读）
Texture3D<float4>   g_fillTex : register(t1);  // integrate 读填充纹理
Texture3D<float4>   g_intTex  : register(t2);  // resolve 读积分纹理
Texture2DArray<float> g_shadowMap : register(t3); // M-GIV1：R32F 1024²×4 阴影图数组（clear=1 最远）
RWTexture3D<float4> g_fillUav : register(u0);  // csFroxeFill 写
RWTexture3D<float4> g_intUav  : register(u1);  // csFroxeIntegrate 写
RWTexture2D<float4> g_hdr     : register(u2);  // resolve：hdrSceneColor_ RMW
SamplerState        g_sampler : register(s0);  // resolve 积分纹理三次线性

static const float kFroxeCellPx = 16.0f;   // 判定 1：XY 每格 16px（UE 对齐）

// 视锥轴（指向远方）：invViewProj 数值差分推导（CPU gtao 切片基同款思路，
// 与 fp.view 无关——fp.view 在 pulling/ecs 路径未填）。
float3 froxeAxisDir()
{
    float4 p0 = mul(g_invViewProj, float4(0.0f, 0.0f, 0.0f, 1.0f));
    float4 p1 = mul(g_invViewProj, float4(0.0f, 0.0f, 1.0f, 1.0f));
    float3 d = p1.xyz / p1.w - p0.xyz / p0.w;
    return normalize(d);
}

// NDC (x,y) 反投影出射线方向（任意 z——方向与 z 无关，取 0.5 中面）。
float3 froxeRayDir(float2 ndc)
{
    float4 p = mul(g_invViewProj, float4(ndc, 0.5f, 1.0f));
    return normalize(p.xyz / p.w - g_eye.xyz);
}

// 切片指数深度（视轴距离）：u ∈ [0,1] → near·exp(u·ln(far/near))。
float froxeSliceDepth(float u)
{
    return g_zParams.x * exp(u * g_zParams.z);
}

// HG 相位（判定 2 依赖解析无噪；g 由 --froxel-phase 控制，0=各向同性）。
float froxePhaseHG(float cosTheta)
{
    const float g = clamp(g_fog.w, -0.99f, 0.99f);
    const float g2 = g * g;
    const float denom = 1.0f + g2 - 2.0f * g * cosTheta;
    return (1.0f - g2) / (4.0f * 3.14159265f * denom * sqrt(max(denom, 1.0e-6f)));
}

// ---- M-GIV1：键方向灯 shadow visibility（判定 2=B：4 tap 手工 bilinear 各自
// 比较取平均；Load 实现零采样器依赖，双后端同构）。影锥外/深度出界 → 照亮（§2
// 物理口径）。worldPos → 槽位 viewProj（列主序，D3D z∈[0,1]）→ uv/depth →
// mapSize 邻域 4 texel 各自比较（zd-bias <= stored）→ bilinear 权重平均。
float froxeShadowVis(float3 worldPos)
{
    const float  slotF = g_shadow.y;
    const uint   slot  = (slotF < 0.5f) ? 0u : ((slotF < 1.5f) ? 1u
                       : ((slotF < 2.5f) ? 2u : 3u));
    const float4 lp    = mul(g_shadowVP[slot], float4(worldPos, 1.0f));
    const float3 ndc   = lp.xyz / lp.w;
    const float2 uv    = ndc.xy * 0.5f + 0.5f;
    const float  zd    = ndc.z;
    // 出界 = 不采（照亮）。深度 [0,1] 出界同口径。
    if (uv.x < 0.0f || uv.x > 1.0f || uv.y < 0.0f || uv.y > 1.0f ||
        zd < 0.0f || zd > 1.0f)
        return 1.0f;

    const float  size  = g_shadowParams[slot].z;
    const float  bias  = g_shadowParams[slot].y;
    const float2 tex   = uv * size;
    const float2 t0    = tex - 0.5f;
    const int2   base  = int2(floor(t0));
    const float2 fr    = frac(t0);
    const int2   szm1  = int2(int(size) - 1, int(size) - 1);

    float sum = 0.0f;
    [unroll]
    for (int dy = 0; dy < 2; ++dy) {
        [unroll]
        for (int dx = 0; dx < 2; ++dx) {
            const float w = (dx != 0 ? fr.x : 1.0f - fr.x)
                          * (dy != 0 ? fr.y : 1.0f - fr.y);
            const int2 c = int2(clamp(base.x + dx, 0, szm1.x),
                                clamp(base.y + dy, 0, szm1.y));
            const float stored = g_shadowMap.Load(int4(c, int(slot), 0)).x;
            sum += w * ((zd - bias <= stored) ? 1.0f : 0.0f);
        }
    }
    return sum;
}

// ---- 入口 1 共用主体：逐 froxel 散射注入（UE VolumetricFogVoxelization 思路
// 的解析版）。shadowOn=false = M-GIV0 原口径（均匀场）；true = 直射项乘
// shadow visibility（环境项不受阴影，§2 物理口径）。
void froxeFillCell(uint3 tid, bool shadowOn)
{
    const uint3 grid = uint3(uint(g_size.z), uint(g_size.w), uint(g_zParams.w));
    if (tid.x >= grid.x || tid.y >= grid.y || tid.z >= grid.z) return;

    // 格中心 NDC → 射线方向；深度取切片中点（视轴距离）。
    const float2 ndc = float2((float(tid.x) + 0.5f) / float(grid.x) * 2.0f - 1.0f,
                              1.0f - (float(tid.y) + 0.5f) / float(grid.y) * 2.0f);
    const float3 dir = froxeRayDir(ndc);
    const float3 axis = froxeAxisDir();
    const float tMid = froxeSliceDepth((float(tid.z) + 0.5f) / float(grid.z));
    const float cosAx = max(dot(dir, axis), 1.0e-4f);
    const float3 worldPos = g_eye.xyz + dir * (tMid / cosAx);

    // 密度：指数高度衰减（baseY 以下全密度）。
    const float hAbove = max(worldPos.y - g_fog.z, 0.0f);
    const float sigmaE = g_fog.x * exp(-hAbove / max(g_fog.y, 1.0e-2f));

    // 注入：灯色 × HG 相位 + 环境色（σ_s = σ_e，反照率 1 口径）。
    float3 sun = g_lightCol.rgb * g_light.w
              * froxePhaseHG(dot(dir, normalize(g_light.xyz)));
    if (shadowOn) sun *= froxeShadowVis(worldPos);
    const float3 J = sigmaE * (sun + g_ambient.rgb * g_lightCol.w);

    g_fillUav[tid] = float4(J, sigmaE);
}

[shader("compute")]
[numthreads(4, 4, 4)]
void csFroxeFill(uint3 tid : SV_DispatchThreadID)
{
    froxeFillCell(tid, false);
}

// ---- 入口 4（M-GIV1）：阴影注入版 fill。独立 PSO+布局（b0+b1+t3+u0），由
// CPU 侧 --froxel-shadow 选 dispatch 目标；旗标关走 csFroxeFill = M-GIV0
// bytes/状态零扰动（判定 4=A，M15.1 拆双入口先例）。
[shader("compute")]
[numthreads(4, 4, 4)]
void csFroxeFillShadow(uint3 tid : SV_DispatchThreadID)
{
    froxeFillCell(tid, true);
}

// ---- 入口 2：Z 方向积分（UE VolumetricRenderTarget 集成式：逐切片前向累加，
// 每格存「到该格远端的累计散射 + 透射率」）----
[shader("compute")]
[numthreads(4, 4, 1)]
void csFroxeIntegrate(uint3 tid : SV_DispatchThreadID)
{
    const uint3 grid = uint3(uint(g_size.z), uint(g_size.w), uint(g_zParams.w));
    if (tid.x >= grid.x || tid.y >= grid.y) return;

    float3 accL = float3(0.0f, 0.0f, 0.0f);
    float accT = 1.0f;
    for (uint z = 0u; z < grid.z; ++z) {
        const float4 f = g_fillTex[uint3(tid.x, tid.y, z)];
        const float t0 = froxeSliceDepth(float(z) / float(grid.z));
        const float t1 = froxeSliceDepth(float(z + 1u) / float(grid.z));
        const float seg = max(t1 - t0, 1.0e-6f);
        accL += accT * f.rgb * seg;
        accT *= exp(-f.a * seg);
        g_intUav[uint3(tid.x, tid.y, z)] = float4(accL, accT);
    }
}

// NDC 约定照 gbuffer_common.gbReconstructWorldPos（ndc=(2u-1, 1-2v)，列主序 mul）。
float3 froxeReconstructWorldPos(uint2 pix, float deviceZ, float2 fullSize)
{
    float2 uv  = (float2(pix) + 0.5f) / fullSize;
    float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
    float4 h   = mul(g_invViewProj, float4(ndc, deviceZ, 1.0f));
    return h.xyz / h.w;
}

// ---- 入口 3：全屏 resolve（UE VolumetricFog.ush ApplyVolumetricFog 思路：
// 按场景深度反投影 → 视轴深度 → 切片连续坐标 → 积分纹理三次线性采样；
// RMW 串接进 hdrSceneColor_，判定 4 = α 串联介质）----
[shader("compute")]
[numthreads(8, 8, 1)]
void csFroxeResolve(uint3 tid : SV_DispatchThreadID)
{
    const uint2 pix = tid.xy;
    const uint2 fullSize = uint2(uint(g_size.x), uint(g_size.y));
    if (pix.x >= fullSize.x || pix.y >= fullSize.y) return;

    const float zC = g_depth.Load(int3(int2(pix), 0)).x;

    // 视轴深度：天空/空像素（deviceZ>=1）取远平面（雾覆盖天空——介质在相机
    // 与无穷远之间，物理口径），有深度像素反投影后沿视轴投影。
    float tScene = g_zParams.y;               // 缺省 = far
    if (zC < 1.0f) {
        const float3 wp = froxeReconstructWorldPos(pix, zC, float2(fullSize));
        tScene = max(dot(wp - g_eye.xyz, froxeAxisDir()), g_zParams.x);
    }

    // 连续切片坐标：u = ln(t/near)/ln(far/near) ∈ [0,1]；积分格 i 存到
    // 切片 i 远端（u_end=(i+1)/GD）→ 目标 texel = u·GD − 1（texel 中心采样，
    // 线性插值 ≈ 格内连续化）。
    const float uScene = saturate(log(max(tScene, g_zParams.x) / g_zParams.x)
                                  / max(g_zParams.z, 1.0e-6f));
    const uint3 grid = uint3(uint(g_size.z), uint(g_size.w), uint(g_zParams.w));
    const float zTexel = clamp(uScene * float(grid.z) - 1.0f, 0.0f, float(grid.z) - 1.0f);
    const float3 uvw = float3(
        ((float(pix.x) + 0.5f) / kFroxeCellPx) / float(grid.x),
        ((float(pix.y) + 0.5f) / kFroxeCellPx) / float(grid.y),
        (zTexel + 0.5f) / float(grid.z));
    const float4 integ = g_intTex.SampleLevel(g_sampler, uvw, 0.0f);

    // 串联介质：col_out = col_in × T + S（判定 4 = α）。
    const float4 col = g_hdr[pix];
    // 串联介质：col_out = col_in × T + S（判定 4 = α）。
    g_hdr[pix] = float4(col.rgb * integ.a + integ.rgb, col.a);
}
