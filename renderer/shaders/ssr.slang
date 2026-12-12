// M-WAT0（water 轨首里程碑）：SSR 屏幕空间反射本体（UE SSRT 口径，静态相机
// 确定性演示版）。任务书 docs/WATER-PLAN.md §9b 落码口径（全部有明文先例）：
//
//   1) march 对齐 UE SSRT（Shaders/Private/SSRT/SSRTRayCast.ush）：UVz 三元组
//      线性插值 march（Stachowiak 屏幕空间射线口径，UE 同款近似）、容差带
//      hit、bUncertain、mip 按粗糙度、屏幕外 miss、法线偏移防自命中。
//   2) 金字塔口径：**径向距离（线性）min 金字塔**。度量复用 S6 hiz.slang 的
//      视点径向距离（SSR-RESEARCH-NOTES §3：同像素视线单调，容差用世界空间
//      距离表达）；但**算子与 S6 相反**——S6 是 max（遮挡剔除语义：「簇最近点
//      vs 区域最远表面」），SSR 跳步要的是 min（最近表面）：rayZ < 区域最近
//      距离 → 射线在区域内一切表面之前 → 整格跳过（Stachowiak Hi-Z skip）；
//      rayZ ≥ 最近距离 → 可能已穿越 → 降 mip 细化。因此 ssr.slang 自建
//      ssrDistPyramid_，不复用 hizPyramid_（算子/构建链/消费模式三重不同，
//      且 scene 模式本就不建 S6 金字塔）。
//   3) 深度来源 = vis buffer 的 deviceZ（visUnpack 反解）→ invMvp 反投影世界
//      坐标 → 径向距离。Q4 冻结不新增属性纹理：法线/粗糙度 vis buffer 即取
//      即算（gbuffer_common.slangh + 材质间接表，与 direct.slang 同构绑定；
//      S16-PLAN §58 明文口径）。
//   4) 场景色模糊链 ssrSceneMip_：RGBA32F 均值 2x2（SSR-RESEARCH-NOTES §3.1
//      「颜色是平均语义」；NVRHI 无双后端统一 generateMips → 自写均值下采样，
//      兼得双后端字节确定性）。链 POT 化（与金字塔同尺寸）→ 奇数边界不出现，
//      clamp 读双保险。链 mip0 = 半分辨率均值（2px 起模糊，注释口径）。
//   5) 合成：march 输出 ssrColor_（RGBA32F，rgb=反射辐射/a=权重）→
//      csSSRCompose 加权叠加写回 hdrSceneColor_（UAV 全替换先例 = cache viz；
//      RMW 同纹理先例 = csGatherCompose）。插点 = T0 链 tonemap 之前。
//   6) 确定性：固定步数 / 固定 maxDist / 无 jitter / 无时域累积——同场景同
//      相机双后端 bytes 逐位一致（demo 判据）。miss → sky.slangh 解析天穹
//      （现有公共函数，不触碰 sky.slangh 一行——Q-WA5 预案不触发）。
//
// Resource registers（§2.7 每管线单一 BindingSet；槽位分配避开 resolve 表
// t0..t12/s0 与 b0..b2，全文件零寄存器复用声明——hiz.slang 双 u0 同 register
// 异型声明虽有余例，本文件一律独占槽位更稳）：
//   csSSRDepth   : b4 SsrDepthConstants(96B) / t0 vis / u0 金字塔 mip0
//   csSSRDown    : b5 SsrDownConstants(16B) / t16 金字塔单 mip / u1 下一级（min 2x2）
//   csSSRMip     : b5 SsrDownConstants(16B) / t17 场景色链单 mip / u2 下一级（均值 2x2）
//   csSSR(march) : b0/b1/b2 + t0..t12 + s0 = resolve 槽位表（addResolveLayoutItems
//                  同源；b0/b1 被绑不读）+ b3 SsrConstants(208B) + t13 金字塔
//                  全 mip + t14 场景色链全 mip + u0 ssrColor_
//   csSSRCompose : b5 SsrDownConstants(16B) / t18 ssrColor_ / u3 hdrSceneColor_
//   csWaterCopy  : b5 SsrDownConstants(16B) / t20 hdrSceneColor_ / u4 waterBg_（M-WAT2）
//   csWaterComposite : resolve 表全槽 + b3 + b6 WaterConstants(352B) + t13/t14 +
//                  t18 ssrColor_ + t19 waterBg_ / u3 hdrSceneColor_（M-WAT2）
// SPIR-V 绑定平移与 direct.slang 同：b→256, t→0, s→128, u→384。
// DXIL SM6.6：仅 csSSR（NonUniformResourceIndex 选 mrTex 槽，同 direct.slang）。
//
// M-RF3 stage 2（方案 A）：march 本体下沉 ssr_march.slangh、水体合成域下沉
// ssr_water.slangh，本文件留 IO struct（cbuffer/资源声明）+ 入口薄壳；产物名/
// 寄存器/入口全部不变。

#include "visbuf_common.slangh"
#include "gbuffer_common.slangh"
#include "sky.slangh"
#include "water_common.slangh"  // M-WAT1：水体解析法线 + WaterConstants 布局规范

// M-WAT1（拍板 A）：水体常量（b6，432B；ssr 侧 b1 空置、b2=b0 别名防碰不用，
// 取 b6）。--water 关时渲染端不建不绑本 CB。
// M-AA1：352 → 432（wcI=(taaFlag, prevTime) + wcJ/wcK=prevVP jittered——
// csWaterComposite 解析双时刻 Gerstner 产逐物体 velocity，TAA 消费）。
cbuffer WaterConstants : register(b6)
{
    float4 g_wcA[8];   // (D.x, D.y, A, k) × 8 波
    float4 g_wcB[8];   // (omega, Q, 0, 0) × 8 波
    float4 g_wcC;      // (time, baseColor.rgb)
    float4 g_wcD;      // (ambient, specPow, specGain, maxAmp)
    float4 g_wcE;      // M-WAT2 (ior, refractStrength, foamThreshold, foamGain)
    float4 g_wcF;      // M-WAT2 (absorb.rgb, thickMeters)
    float4 g_wcG;      // M-WAT2 (noReflect, floorY, floorHalf, noRefract)
    float4 g_wcH;      // M-WAT3 (fadeDist, shoreFoamDist, shoreFoamGain, noShore)
    float4 g_wcI;      // M-AA1 (taaFlag, prevTime, 0, 0)
    float4x4 g_wcPrevVP;  // M-AA1 上一帧 jittered viewProj（wcJ/wcK，列主序 4 列）
};

// M-AA1：TAA 逐物体 velocity（RG16F；水像素由 csWaterComposite 写，非水像素
// 保持清零态 = csTaa 回落相机路径）。--taa 关时不写（wcI.x 门控），绑定恒在。
RWTexture2D<float2> g_waterVel : register(u4);

// ============================================================================
// 常量块
// ============================================================================

// csSSRDepth 专用（b4，96B volatile）：invMvp 反投影 + eye + 视口尺寸。
cbuffer SsrDepthConstants : register(b4)
{
    float4x4 g_invMvp;      // inverseMat4(params.mvp)（M8.2/probe 同款 CPU 求逆）
    float4   g_eyeSize;     // xyz = eye 世界坐标，w 预留
    float4   g_dims;        // x = width, y = height, zw 预留
}

// csSSRDown / csSSRMip / csSSRCompose 共用形制（b5，16B volatile，逐 dispatch
// 覆写——hiz 逐级常量同款）。
cbuffer SsrDownConstants : register(b5)
{
    float4 g_down;          // (srcW, srcH, tgtW, tgtH)；compose 用 (w, h, 0, 0)
}

// csSSR march 专用（b3，208B volatile）。
cbuffer SsrConstants : register(b3)
{
    float4x4 g_fwdViewProj; // params.viewProj（march 世界点投影回屏幕；纯 view×proj）
    float4x4 g_invMvpM;     // inverseMat4(params.mvp)（本入口不读；与 depth 反解
                            // 同源登记，调试采样预留）
    float4   g_eyePos;      // xyz = eye 世界坐标, w = maxDist（march 世界距离，米）
    float4   g_march;       // x = 步数, y = 容差带 band(米), z = mipScale, w = 金字塔 mip 数
    float4   g_chain;       // x = 场景色链 mip 数, yzw 预留
    float4   g_ssrZenith;   // rgb = 天顶色（FrameParams.weatherZenith 同源）
    float4   g_ssrHorizon;  // rgb = 地平线色（FrameParams.weatherHorizon 同源）
}

// march 读 resolve 表 b0（g_mvp/g_model 反解几何，material.slang 同款）与
// b2（宽高）。b1 被绑不读（NVRHI 多绑合法）。
cbuffer SceneConstants : register(b0)
{
    float4x4 g_mvp;        // view-projection * model（vis 光栅同矩阵）
    float4x4 g_model;      // model 矩阵（世界空间变换）
    float4   g_lightDir;
    float4   g_options;
}

cbuffer MatResolveConstants : register(b2)
{
    float g_width;
    float g_height;
    float2 _pad;
}

// csWaterComposite 直光项（太阳高光 / 池底 Lambert）走 b1（resolve 表槽位，
// march 被绑不读）。
cbuffer LightConstants : register(b1)
{
    float4   g_lightDirW;   // xyz = 指向光源方向, w 未用
    float4   g_lightColor;  // rgb = 颜色, a = 强度
    float4   g_cameraPos;   // xyz = 世界空间相机位置
    float4   g_baseColorF;  // glTF baseColorFactor
    float4   g_mrF;         // x = metallicFactor, y = roughnessFactor, z = pbr-naive 开关
}

// ---- 资源 ----
StructuredBuffer<uint64_t> g_visSRV       : register(t0);   // depth / march
Texture2D<float>           g_pyrSrc       : register(t16);  // down：单 mip 子资源
Texture2D<float4>          g_chainSrc     : register(t17);  // mip：单 mip 子资源
Texture2D<float>           g_ssrPyramid   : register(t13);  // march：全 mip（Load 绝对 mip 号）
Texture2D<float4>          g_ssrChain     : register(t14);  // march：场景色链全 mip
Texture2D<float4>          g_ssrInput     : register(t18);  // compose：ssrColor_
StructuredBuffer<float>    g_vertexPool   : register(t1);   // march
StructuredBuffer<uint>     g_localIndices : register(t2);   // march
StructuredBuffer<uint>     g_clusterMeta  : register(t3);   // march
Texture2D<float4>          g_mrTex[kMaxVisMaterials] : register(t32);  // march
StructuredBuffer<GPUMaterial> g_materialTable : register(t40);        // march
SamplerState               g_sampler      : register(s0);   // march

// M-WAT2：折射背景（waterBg_ = csWaterCopy 自 hdrSceneColor_；水像素黑占位 =
// 天然「无水体场景」，UE SceneWithoutWater copy 同构）+ copy 源（hdr mip0）。
Texture2D<float4>          g_waterBg      : register(t19);  // composite
Texture2D<float4>          g_hdrSrc       : register(t20);  // csWaterCopy
Texture2D<float4>          g_baseColorTex[kMaxVisMaterials] : register(t24); // composite：池底解析折射（材质 0）

// ---- 输出 ----
RWTexture2D<float>  g_pyramidMip0 : register(u0);   // csSSRDepth
RWTexture2D<float>  g_pyramidDst  : register(u1);   // csSSRDown
RWTexture2D<float4> g_chainDst    : register(u2);   // csSSRMip
RWTexture2D<float4> g_ssrOut      : register(u0);   // csSSR
RWTexture2D<float4> g_hdrCompose  : register(u3);   // csSSRCompose
RWTexture2D<float4> g_waterDst    : register(u4);   // csWaterCopy

// M-RF3 stage 2：函数库下沉（include 点在全部资源声明之后，文本序即声明序）。
#include "ssr_march.slangh"
#include "ssr_water.slangh"

// ============================================================================
// 1) csSSRDepth：vis buffer → 径向距离 mip0。
//    空像素（天空/背景）= 1e9（min 金字塔下最远者不参与「最近」，不会让跳步
//    越过真实几何；视口外区域同理——POT 化 mip0 静区清 1e9）。
// ============================================================================
[shader("compute")]
[numthreads(8, 8, 1)]
void csSSRDepth(uint3 tid : SV_DispatchThreadID)
{
    const uint width  = uint(g_dims.x);
    const uint height = uint(g_dims.y);
    const uint2 pixel = tid.xy;
    if (pixel.x >= width || pixel.y >= height) return;

    const uint64_t v = g_visSRV[visIndex(pixel, width)];
    if (v == VIS_EMPTY) {
        g_pyramidMip0[pixel] = 1.0e9f;
        return;
    }
    uint clusterId, triId;
    float deviceZ;
    visUnpack(v, clusterId, triId, deviceZ);

    // deviceZ → 世界坐标 → 视点径向距离（S6 hiz 度量口径同源）。
    const float2 size = float2(g_dims.x, g_dims.y);
    const float3 worldPos = gbReconstructWorldPos(pixel, deviceZ, size, g_invMvp);
    const float d = distance(worldPos, g_eyeSize.xyz);
    g_pyramidMip0[pixel] = d;
}

// ============================================================================
// 2) csSSRDown：径向距离 **min** 2x2 降采样（结构照 hiz.slang csHizDown，
//    算子 max→min。语义差异见文件头 §2：min 才支持 Hi-Z 整格跳步；clamp 读
//    重复同一 texel 不改变真值 min，保守方向正确）。
//    SRV 绑单 mip 子资源（Load LOD 相对视图基 mip），UAV 绑下一级。
// ============================================================================
[shader("compute")]
[numthreads(8, 8, 1)]
void csSSRDown(uint3 tid : SV_DispatchThreadID)
{
    const uint2 tgt = uint2(g_down.z, g_down.w);
    if (tid.x >= tgt.x || tid.y >= tgt.y) return;

    const int  srcW = int(g_down.x), srcH = int(g_down.y);
    const int2 base = int2(2u * tid.x, 2u * tid.y);
    const int2 lo   = int2(min(base.x,     srcW - 1), min(base.y,     srcH - 1));
    const int2 hi   = int2(min(base.x + 1, srcW - 1), min(base.y + 1, srcH - 1));

    float v = g_pyrSrc.Load(int3(lo.x, lo.y, 0));
    v = min(v, g_pyrSrc.Load(int3(hi.x, lo.y, 0)));
    v = min(v, g_pyrSrc.Load(int3(lo.x, hi.y, 0)));
    v = min(v, g_pyrSrc.Load(int3(hi.x, hi.y, 0)));
    g_pyramidDst[uint2(tid.x, tid.y)] = v;
}

// ============================================================================
// 3) csSSRMip：场景色均值 2x2 降采样（SSR-RESEARCH-NOTES §3.1「颜色是平均
//    语义」；generateMips 双后端无统一入口 → 手写均值，字节确定性兼得）。
// ============================================================================
[shader("compute")]
[numthreads(8, 8, 1)]
void csSSRMip(uint3 tid : SV_DispatchThreadID)
{
    const uint2 tgt = uint2(g_down.z, g_down.w);
    if (tid.x >= tgt.x || tid.y >= tgt.y) return;

    const int  srcW = int(g_down.x), srcH = int(g_down.y);
    const int2 base = int2(2u * tid.x, 2u * tid.y);
    const int2 lo   = int2(min(base.x,     srcW - 1), min(base.y,     srcH - 1));
    const int2 hi   = int2(min(base.x + 1, srcW - 1), min(base.y + 1, srcH - 1));

    float4 v = g_chainSrc.Load(int3(lo.x, lo.y, 0));
    v += g_chainSrc.Load(int3(hi.x, lo.y, 0));
    v += g_chainSrc.Load(int3(lo.x, hi.y, 0));
    v += g_chainSrc.Load(int3(hi.x, hi.y, 0));
    g_chainDst[uint2(tid.x, tid.y)] = v * 0.25f;
}

// ============================================================================
// 4) csSSR：march 本体薄壳（本体 = ssr_march.slangh::ssrMarchPixel）。
// ============================================================================
[shader("compute")]
[numthreads(8, 8, 1)]
void csSSR(uint3 tid : SV_DispatchThreadID)
{
    const uint2 pixel = tid.xy;
    const uint  width  = uint(g_width);
    const uint  height = uint(g_height);
    if (pixel.x >= width || pixel.y >= height) return;

    g_ssrOut[pixel] = ssrMarchPixel(pixel);
}

// ============================================================================
// 5) csSSRCompose：反射能量加权叠加回 hdrSceneColor_（tonemap 前；UAV 全替换
//    先例 = cache viz / irrad dump；RMW 同纹理先例 = csGatherCompose）。
//    叠加式（不是替换）：场景色已含 diffuse，反射是镜面能量加项。
// ============================================================================
[shader("compute")]
[numthreads(8, 8, 1)]
void csSSRCompose(uint3 tid : SV_DispatchThreadID)
{
    const uint2 tgt = uint2(g_down.x, g_down.y);
    if (tid.x >= tgt.x || tid.y >= tgt.y) return;
    const float4 ssr = g_ssrInput.Load(int3(int2(tid.xy), 0));
    const float4 hdr = g_hdrCompose[tid.xy];
    g_hdrCompose[tid.xy] = float4(hdr.rgb + ssr.rgb * ssr.a, hdr.a);
}

// ============================================================================
// 6) csWaterCopy：hdrSceneColor_ → waterBg_（折射背景副本）。M-WAT2 拍板 A：
//    psMatResolve/csDirect 水像素黑占位后，此副本水像素=黑 = 天然「无水体
//    场景」（UE SceneWithoutWater copy 同构；同纹理 SRV 读 + UAV 写并发无
//    同步语义 → 必须 copy 一份再在 composite 里读）。
// ============================================================================
[shader("compute")]
[numthreads(8, 8, 1)]
void csWaterCopy(uint3 tid : SV_DispatchThreadID)
{
    const uint2 tgt = uint2(g_down.x, g_down.y);
    if (tid.x >= tgt.x || tid.y >= tgt.y) return;
    g_waterDst[tid.xy] = g_hdrSrc.Load(int3(int2(tid.xy), 0));
}

// ============================================================================
// 7) csWaterComposite：水体全链合成薄壳（本体 = ssr_water.slangh::
//    waterCompositePixel；非水/空像素不写透传）。
// ============================================================================
[shader("compute")]
[numthreads(8, 8, 1)]
void csWaterComposite(uint3 tid : SV_DispatchThreadID)
{
    const uint2 pixel = tid.xy;
    const uint  width  = uint(g_width);
    const uint  height = uint(g_height);
    if (pixel.x >= width || pixel.y >= height) return;

    float4 color;
    float2 vel;
    if (waterCompositePixel(pixel, color, vel))
    {
        g_hdrCompose[pixel] = color;
        // M-AA1：水像素逐物体 velocity（wcI.x = taaFlag 门控已在本体内部——
        // 非水像素/关旗标不写，保持清零态 = csTaa 回落相机路径）。
        if (g_wcI.x > 0.5f)
            g_waterVel[pixel] = vel;
    }
}
