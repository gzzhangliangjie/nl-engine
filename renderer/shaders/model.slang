// M0.4 model shader — single source of truth (SPIR-V + DXIL from this one file).
// See docs/SHADER-CONVENTIONS.md: entry points, resource registers and Vulkan binding shifts.
//
// Resource registers are shared by both targets:
//   b0 = SceneConstants (volatile constant buffer, written every frame)
//   t0 = base color texture, s0 = sampler
// On Vulkan, slangc's -fvk-b-shift / -fvk-s-shift map them to the binding numbers
// NVRHI's VulkanBindingOffsets expects (CB 256, SRV 0, sampler 128).
//
// M0.8 debug shading: g_options.x selects the shading mode
//   0 = textured (M0.4 path, untouched for baseline reproducibility)
//   1 = world-space normal -> color
//   2 = uv -> color
//   3 = triangle id (SV_PrimitiveID, integer hash) -> color
//   4 = cluster color (M1.3): per-vertex CLUSTERCOLOR baked by the cluster scene
// pbr-direct: 5 = Cook-Torrance PBR direct lighting (glTF metallicRoughness).
//   NOTE: 4 was already taken by cluster color (M1.3), so pbr is 5 — the plan
//   doc's "4" predates the cluster collision; renumbering cluster would touch
//   viewer defaults and historical baselines for zero benefit.
//   Scope limit (binding-layout reality, see §2.7): the pbr branch lives ONLY in
//   psMain. The shared shade() body is also compiled into psCluster/psCull whose
//   pipelines bind t1..t4 as STRUCTURED BUFFERS (vertex pool / indices / meta /
//   visible list) — if psCull's SPIR-V referenced t1 as a Texture2D, the same
//   descriptor slot would carry two resource types (illegal in a Vulkan
//   descriptor set layout, DX12 root param conflict). So: normal (.glb) and
//   skin scenes can select pbr; cluster/cull/dag scenes cannot (viewer forces
//   mode 4 there anyway).
// toon 穿插项：6 = 卡通着色（三段阶梯漫反射 + 二值高光 + rim），同一 b1 作用域
//   纪律（需要 lightDirW/cameraPos，只进 psMain；5 被占用故取 6）。
//   描边不是着色模式：vsOutline/psOutline 独立入口对（文件尾），背面外扩壳，
//   宽度走 g_options.w（vsOutline 专用，mode 分支不读）。
//
// Binding notes (per-entry-point compilation):
//   t1 in the psMain call graph = metallicRoughness texture. The SAME register
//   number is g_vertexPool in the vsCull call graph — that is not a conflict
//   as long as the two never meet in one entry point: slangc compiles each
//   entry separately and only includes resources the entry references; both
//   bindings live in vk set 0 slot 1 of their own pipeline.

cbuffer SceneConstants : register(b0)
{
    float4x4 g_mvp;        // view-projection * model, column-major
    float4x4 g_model;      // model matrix, for normal transform
    float4   g_lightDir;   // xyz = world-space light direction, w = ambient
    float4   g_options;    // x = shading mode (0 textured / 1 normal / 2 uv / 3 tri-id / 4 cluster / 5 pbr)
};

// pbr-direct: light/material constants, 112 B (7 x float4; was 80 B before the
// toon add-on appended g_toonP, 96 B before M-ASG0 appended g_toonP2). Kept out
// of SceneConstants on purpose — it is strictly 160 B with a no-whole-memcpy
// rule. NOTE for the other declarers of this cbuffer (direct.slang /
// material.slang): they still declare the 80 B prefix — legal, declared range
// must only be <= buffer size (112 B).
cbuffer LightConstants : register(b1)
{
    float4   g_lightDirW;    // xyz = direction TOWARDS the light (same convention as g_lightDir), w unused
    float4   g_lightColor;   // rgb = color, a = intensity
    float4   g_cameraPos;    // xyz = world-space camera position (FrameParams.eye)
    float4   g_baseColorF;   // glTF baseColorFactor (spec default 1,1,1,1)
    float4   g_mrF;          // x = metallicFactor, y = roughnessFactor, z = pbr-naive debug switch (>=0.5 skips sRGB->linear)
    float4   g_toonP;        // toon 穿插项追加（2026-11-22 全做）：x = 色阶软过渡半宽 e（[0,0.5)，0=硬阶梯逐字节保形）；
                             // M-ASG0：yzw = 暗部偏色 RGB（--toon-tint；白 = 恒等）
    float4   g_toonP2;       // M-ASG0 追加：x = 偏色强度 0..1（0 = 恒等保形），y = ramp LUT 启用（>0.5 = 采样 t5 LUT），
                             // z = ramp LUT 宽度（整数），w 预留
};

// M-E1b.4：ECS 方向灯 2D 阴影——psScene 专用（shadePbr 不声明不读，pbr-direct 零波及）。
// 正交 lightViewProj 由 CPU 侧按场景联合包围球预算；R32F 阴影图 t7（4 层
// Texture2DArray，1024x1024 POT，§2.8 精神），整数 Load 采样 → 无采样器状态、
// 双后端逐位一致（浮点 uv 采样会引入 DXIL/SPIR-V 差异）。无阴影场景时
// psScene 的 shadowFactor 恒为字面量 1.0f，x*1.0f 在 IEEE 下精确 → M-E1b.3 基线逐字节不变。
cbuffer ShadowConstants : register(b2)
{
    // column_major：CPU（scene.hpp ShadowConstantsCB）按列主序写——slang/HLSL
    // cbuffer float4x4 缺省按行主序解释，缺此声明矩阵整体转置（clip.z 恒 0 →
    // 阴影恒不落地的 G6.6 根因；相机 g_mvp 未暴露是游戏侧故意按转置组合矩阵）
    column_major float4x4 g_shadowViewProj[4];   // 每阴影灯一个正交 lightViewProj（列主序，D3D z∈[0,1]）
    float4   g_shadowParams[4];     // x=enabled(0/1), y=depth bias, z=mapSize, w 未用
};
Texture2DArray<float> g_shadowMap : register(t7);
// M-ASG0（--shadow-hw）：硬件比较采样器。仅 DX12 编译树定义 NL_TOON_HW_PCF 时
// 存在（CMake 按 NL_BACKEND_UPPER 给 model.pscene 的 DXIL 目标加 -D）；SPIR-V
// 目标不含该符号、不含 SampleCmp 指令（Vulkan 深度比较仅限 depth 格式视图，
// R32F MIN 混合图挂 dref 采样会触发验证层错误——Q2 拍板：Vulkan 回落手工 3×3）。
// NVRHI 两后端比较函数均固定 Less（d3d12-device.cpp:642 / vulkan-texture.cpp:869
// 实读）：SampleCmp 返回 mapDepth < ref → 1 = 遮挡，lit = 1 - 结果。
#ifdef NL_TOON_HW_PCF
SamplerComparisonState g_shadowCmpSampler : register(s1);
#endif

Texture2D<float4> g_baseColor : register(t0);
Texture2D<float4> g_metallicRoughness : register(t1);
SamplerState      g_sampler   : register(s0);
// P9 V2 全 PBR：psScene 专属贴图组。per-entry 纪律（t1 先例）：t2/t3/t4 在
// visbuf/cull 调用图里是 StructuredBuffer（g_localIndices/g_clusterMeta/
// g_visibleList），与 psScene 各自单独编译、bindings 互不见面，不构成冲突。
// 无对应贴图的 primitive 绑共享中性兜底纹理（normal=(0.5,0.5,1,1) 等），
// shader 按 matFlags 分支，兜底路径零采样。
Texture2D<float4> g_normalTex    : register(t2);
Texture2D<float4> g_occlusionTex : register(t3);
Texture2D<float4> g_emissiveTex  : register(t4);
// M-ASG0：toon ramp LUT（psMain 调用图专属；t5 在 ECS 段是 instanceData
// StructuredBuffer——per-entry 纪律（t1 先例）：各自单独编译、bindings 互不见
// 面。LUT 用整数 Load 采样（无采样器状态、双后端逐位一致，§2.8 精神）。
Texture2D<float4> g_toonRamp     : register(t5);
// M1.3 entry points (two pairs, one source file):
//   vsMain / psMain        - 3-attribute signature (normal scene). D3D12's debug
//                            layer treats "VS input not provided by the input
//                            layout" as an error, so the cluster attribute must
//                            live in a separate entry-point pair.
//   vsCluster / psCluster  - 4-attribute signature (+CLUSTERCOLOR), cluster scene.
// Wireframe is orthogonal: it is a raster fill mode, not a shader mode.
//
// ============================================================================
// M-E1b.0：ECS 场景入口对（vsScene/psScene）—— N 物体 M 方向灯实例化渲染
// （P8 ECS 轨道，viewer --scene 消费）。口径来源：Carrot ModelRenderSystem
// （实例世界矩阵 + 实例 tint 走实例缓冲、灯数据走缓冲不走 cbuffer；多灯 =
// 方向灯数组，每灯 direction+color+intensity；M-E1b.2 增补点光源 type/position/range）。
// 资源布局（既有入口一个字符不动，本段为文件尾独立新增）：
//   t5 = g_instanceData：每实例 8 个 float4（M-E1b.3 由 5 扩到 7；M1.5 扩到 8）：
//        [0..3] = 世界矩阵列主序 4 列（TransformComponent::getWorldMatrix()），
//        [4]    = (tint.rgb, 0)（ModelComponent::tint），
//        [5]    = (roughness, metallic, 0, 0)（M-E1b.3 逐实例 PBR 材质，缺省 1/0）
//        [6]    = (emissive.rgb, occlStrength)（P9 V2），
//        [7]    = (shininess, spec_amount, self_illumination, hasGpfMaterial)
//                 （M1.5 GPF 材质三元组，来自 glTF material.extras；w=0 表示
//                  资产没带 extras，GPF 侧回退到 PBR 近似）
//   t6 = g_lights：[0] = (lightCount, ambient, 1/ΣI(方向灯), pointCount)，
//        之后每灯 3 个 float4（M-E1b.2 从 2 个扩展）：
//        {dir.xyz, intensity}、{color.rgb, type}、{position.xyz, InvRadius}
//        type=0 方向灯 / 1 点光；InvRadius=1/range（UE LightData.InvRadius 口径）。
//   b0/t0/s0 与既有入口共用（SceneConstants volatile CB / 贴图 / 采样器）。
// 独立入口对的纪律同 vsCluster 先例：vsScene 输入多带 SV_InstanceID（D3D12
// debug layer 对「VS 签名 vs input layout」严格对应，不与既有签名混用），
// 输出多带 TINT 插值量传给 psScene。
// ============================================================================

struct VSInput
{
    float3 position : POSITION;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;
};

struct VSOutput
{
    float4 position : SV_Position;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;
    float3 worldPos : WORLDPOS;   // pbr-direct: world-space position (view vector V)
};

VSOutput vsMain(VSInput input)
{
    VSOutput output;
    output.position = mul(g_mvp, float4(input.position, 1.0f));
    output.normal   = mul((float3x3)g_model, input.normal);
    output.uv       = input.uv;
    output.worldPos = mul(g_model, float4(input.position, 1.0f)).xyz;
    return output;
}

// M1.3: cluster scene adds one per-vertex attribute (baked cluster color).
struct VSInputCluster
{
    float3 position : POSITION;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;
    float3 clusterColor : CLUSTERCOLOR;
};

struct VSOutputCluster
{
    float4 position : SV_Position;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;
    float3 clusterColor : CLUSTERCOLOR;
};

VSOutputCluster vsCluster(VSInputCluster input)
{
    VSOutputCluster output;
    output.position = mul(g_mvp, float4(input.position, 1.0f));
    output.normal   = mul((float3x3)g_model, input.normal);
    output.uv       = input.uv;
    output.clusterColor = input.clusterColor;
    return output;
}

// M0.8: the pixel shader receives the rasterizer-generated primitive id directly.
// It is a system value: the VS output does not carry it, and signature matching on
// both DXIL (injected by the rasterizer) and SPIR-V (gl_PrimitiveID built-in) accepts it.
struct PSInput
{
    float4 position : SV_Position;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;
    float3 worldPos : WORLDPOS;
    uint   triId    : SV_PrimitiveID;
};

// M1.3: cluster variant — same fields plus the interpolated (constant) cluster color.
struct PSInputCluster
{
    float4 position : SV_Position;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;
    float3 clusterColor : CLUSTERCOLOR;
    uint   triId    : SV_PrimitiveID;
};

// Deterministic integer hash (pcg-style, no float randomness): the same triangle
// always maps to the same color, so screenshot baselines are reproducible.
float3 triIdColor(uint id)
{
    uint h = id * 747796405u + 2891336453u;
    h = ((h >> ((h >> 28u) + 4u)) ^ h) * 277803737u;
    h = (h >> 22u) ^ h;
    return float3(float(h & 255u), float((h >> 8u) & 255u), float((h >> 16u) & 255u)) / 255.0f;
}

// pbr-direct helpers. Formula authority: Filament §4 口径，三处参考对拍——
//   D_GGX / V_SmithGGXCorrelated / F_Schlick 与 bevy pbr_lighting.wesl 逐式同构
//   （D 的数值稳定重写 = walter07；V = Smith 高度相关精确式，UE BRDF.ush 的
//   Vis_SmithJoint 同式、其 Approx 版是无 sqrt 代价换精度）；
//   F0 = mix(0.04, baseColor, metallic) / diffuse = (1-F)*c_diff/π 与 Carrot
//   brdf.glsl（glTF spec 路线）一致。
// glTF channel semantics: metallicRoughness G = roughness, B = metallic
// (glTF 2.0 spec §3.9.3) — 记反高光会诡异。
float3 srgbToLinear(float3 c)
{
    // Exact piecewise conversion. t0 stays RGBA8_UNORM (mode-0 baseline is
    // byte-frozen), so pbr mode converts explicitly instead of relying on an
    // SRGB view format — changing t0's format would shift every old baseline.
    return select(c <= 0.04045f, c / 12.92f, pow((c + 0.055f) / 1.055f, 2.4f));
}

static const float kPi = 3.14159265f;

float D_GGX(float roughness, float NdotH)
{
    float a  = NdotH * roughness;
    float k  = roughness / ((1.0f - NdotH * NdotH) + a * a);
    return k * k * (1.0f / kPi);
}

float V_SmithGGXCorrelated(float roughness, float NdotV, float NdotL)
{
    float a2      = roughness * roughness;
    float lambdaV = NdotL * sqrt((NdotV - a2 * NdotV) * NdotV + a2);
    float lambdaL = NdotV * sqrt((NdotL - a2 * NdotL) * NdotL + a2);
    return 0.5f / (lambdaV + lambdaL);
}

// Cook-Torrance direct light, single directional light + constant ambient.
// Only reachable on the normal .glb scene (viewer forces mode 4 on nmesh scenes).
float4 shadePbr(float3 normal, float3 worldPos, float2 uv)
{
    float3 n = normalize(normal);
    float3 v = normalize(g_cameraPos.xyz - worldPos);
    float3 l = normalize(g_lightDirW.xyz);          // towards the light (mode-0 convention)
    float3 h = normalize(l + v);
    float NdotL = saturate(dot(n, l));
    float NdotV = max(dot(n, v), 1e-4f);            // avoid V divide blowups at grazing
    float NdotH = saturate(dot(n, h));
    float VdotH = saturate(dot(v, h));

    float4 baseTex = g_baseColor.Sample(g_sampler, uv);
    float3 baseColor = g_baseColorF.rgb *
        (g_mrF.z >= 0.5f ? baseTex.rgb : srgbToLinear(baseTex.rgb));  // z>=0.5 = 误用 UNORM 直读的对照路径
    float4 mrTex = g_metallicRoughness.Sample(g_sampler, uv);
    float roughness = clamp(mrTex.g * g_mrF.y, 0.045f, 1.0f);   // 下限防 D 尖峰锯齿（k != 0）
    float metallic  = saturate(mrTex.b * g_mrF.x);

    float3 F0     = lerp(float3(0.04f, 0.04f, 0.04f), baseColor, metallic);
    float3 cDiff  = baseColor * (1.0f - metallic);   // metallic 下 baseColor 不进 diffuse

    float  D = D_GGX(roughness, NdotH);
    float  V = V_SmithGGXCorrelated(roughness, NdotV, NdotL);
    float3 F = F0 + (1.0f - F0) * pow(1.0f - VdotH, 5.0f);

    float3 radiance = g_lightColor.rgb * g_lightColor.a * NdotL;
    float3 diffuse  = cDiff * (1.0f - F) * (1.0f / kPi);
    float3 specular = D * V * F;
    // M10.2：g_options.z=1（probe gather 模式）时 ambient 置零——间接光由
    // probe_gather.slang csGatherCompose 补上（Q13-2 真替换，防双重计费）。
    // g_options.z 全路径空闲（g_options.y 被 frustumCull 的 clusterCount 与
    // params.options[0] pbr-naive 开关双重占用——首版误占 g_options.y 导致
    // pbr-direct/naive ambient 被误清零，全量回归实锤后挪位）。
    // M-MAT0（拍板 A）：半球天空环境光。原 0.03f 是硬编码常数，场景 ambient
    // （g_lightDir.w = scene.ambient，CPU 直传）根本没进着色 —— 背光面只剩 3%
    // albedo，3 万栋真实楼在白天航拍里全成黑块（M-BLD0 实锤）。改为：场景
    // ambient × 半球权重（朝上 1.0 / 水平 0.67 / 朝下 0.35 地面反弹）+ 0.03 垫底。
    // probe gather 态（g_options.z=1）仍置零 —— 间接光由 probe_gather 补（防双重计费）。
    const float sceneAmb = saturate(g_lightDir.w);
    const float hemi     = saturate(0.5f + 0.5f * n.y);
    const float ambientScale = (g_options.z > 0.5f) ? 0.0f
                             : (sceneAmb * (0.35f + 0.65f * hemi) + 0.03f);
    float3 ambient  = ambientScale * baseColor;

    float alpha = g_baseColorF.a * baseTex.a;
    // 输出端 gamma 编码（pow 1/2.2，显示变换——不算 tonemap，plan 边界不碰后处理）。
    // Lo 是线性辐射度量，交换链 UNORM 直写，不编码整帧会过暗。
    float3 encoded = pow(saturate((diffuse + specular) * radiance + ambient), 1.0f / 2.2f);
    return float4(encoded, alpha);
}

// toon 穿插项（mode 6）：三段阶梯漫反射 + Blinn-Phong 二值高光 + rim。
// 阈值/指数全部写死常数（TOON-PLAN 确定性要求：同参重渲染逐字节，截图回归可用）。
// 光方向/颜色复用 b1 LightConstants（与 shadePbr 共享基建，不塞 SceneConstants）。
// 只被 psMain 调用（b1 作用域纪律，见 shadePbr 注释）。
float4 shadeToon(float3 normal, float3 worldPos, float2 uv)
{
    float3 n = normalize(normal);
    float3 l = normalize(g_lightDirW.xyz);          // towards the light（mode-0 口径）
    float3 v = normalize(g_cameraPos.xyz - worldPos);
    float3 h = normalize(l + v);
    float NdotL = saturate(dot(n, l));
    float NdotV = saturate(dot(n, v));
    float NdotH = saturate(dot(n, h));

    // 阶梯漫反射：NdotL 经三段阈值量化（0.0/0.5/0.85 → 暗/中/亮），阶梯色阶
    // 0.35/0.70/1.0。0.12 垫底让暗部不糊成纯黑（背光面轮廓仍可读）。
    // 软过渡（--toon-soft e>0）：阈值两侧 ±e 半宽 smoothstep 混合；e=0 走原
    // 三元硬阶梯分支（逐字节保形，不用 smoothstep(同值,同值) 防除零 NaN）。
    // M-ASG0 ramp LUT（g_toonP2.y>0.5）：NdotL → 整数索引 Load 采样 g_toonRamp
    //（无采样器状态、双后端逐位一致）；LUT 优先，--toon-soft 在 LUT 模式不消费。
    float e = g_toonP.x;
    float3 ramp3;
    float rampGray;
    if (g_toonP2.y > 0.5f)
    {
        const int lutW = (int)g_toonP2.z;
        const int ri = clamp(int(NdotL * float(lutW)), 0, lutW - 1);
        ramp3 = g_toonRamp.Load(int3(ri, 0, 0)).rgb;
        rampGray = (ramp3.r + ramp3.g + ramp3.b) * (1.0f / 3.0f);
    }
    else
    {
        float ramp;
        if (e <= 0.0f)
        {
            ramp = (NdotL < 0.5f)  ? 0.35f
                 : ((NdotL < 0.85f) ? 0.70f : 1.0f);
        }
        else
        {
            float t1 = smoothstep(0.5f - e, 0.5f + e, NdotL);
            float t2 = smoothstep(0.85f - e, 0.85f + e, NdotL);
            ramp = 0.35f + (0.70f - 0.35f) * t1 + (1.0f - 0.70f) * t2;
        }
        ramp3 = float3(ramp, ramp, ramp);
        rampGray = ramp;
    }
    // 阶梯高光：Blinn-Phong 后 step(0.5) 二值化（卡通硬高光块）。
    // pow(NdotH,32) 写成显式乘法链：DXIL/SPIR-V 对 pow 的 fast-math 重写
    // （exp2/log2 序列）存在 1-ULP 分歧（实测 960x540 恰 1 px 差 1 级），
    // IEEE 乘法两后端逐位一致，bytes 档验收要求逐字节。
    float p2  = NdotH * NdotH;
    float p4  = p2 * p2;
    float p8  = p4 * p4;
    float p16 = p8 * p8;
    float spec = step(0.5f, p16 * p16);
    // 边缘光 rim：只在亮/中档加（step(0.5,rampGray) 门控），暗部不发荧光。
    // pow(1-NdotV,3) 同理展开（1-ULP 分歧同源）。
    float rv = 1.0f - NdotV;
    float rim = rv * rv * rv * step(0.5f, rampGray);

    float4 base = g_baseColor.Sample(g_sampler, uv);
    // 与 mode-0 textured 同款 ×2.2 曝光（Khronos 官方中灰底贴图的可见性锚定）。
    float3 albedo = base.rgb * 2.2f;
    // b1 光色取色相；强度 2.5 是 Scene::draw 缺省白光——toon 是风格化路径，
    // 把强度压回 1 做染色（saturate(a/2.5)），不追求能量守恒。
    float3 lightTint = g_lightColor.rgb * saturate(g_lightColor.a * 0.4f);
    // M-ASG0 暗部偏色：g_toonP.yzw = tint RGB、g_toonP2.x = 强度。暗部权重
    // darkW = 1 - rampGray（暗档→1、亮档→0），shadeTint 随之从 1 过渡到 tintCol。
    // 强度 0 时 lerp(1,1,*) 恒 = 1.0f（IEEE 精确）→ 乘 1 保形。
    float3 shadeTint = float3(1.0f, 1.0f, 1.0f);
    if (g_toonP2.x > 0.0f)
    {
        const float3 tintCol = lerp(float3(1.0f, 1.0f, 1.0f), g_toonP.yzw, g_toonP2.x);
        shadeTint = lerp(float3(1.0f, 1.0f, 1.0f), tintCol, 1.0f - rampGray);
    }
    float3 lit = albedo * (0.12f + 0.88f * ramp3) * lightTint * shadeTint
               + spec * 0.6f * lightTint
               + rim * 0.25f * lightTint;
    return float4(min(lit, float3(1.0f, 1.0f, 1.0f)), base.a);
}

// Shared shading body. clusterColor only participates in mode 4; callers on the
// normal signature pass a dummy value. Mode 5 (pbr) is NOT here on purpose —
// see the binding-scope note at the top of this file: shade() is also compiled
// into psCluster/psCull, which must not reference t1/b1.
float4 shade(float3 normal, float2 uv, uint triId, uint mode, float3 clusterColor)
{
    if (mode == 1u)
    {
        float3 n = normalize(normal);
        return float4(n * 0.5f + 0.5f, 1.0f);   // world-space normal, [-1,1] -> [0,1]
    }
    if (mode == 2u)
    {
        return float4(uv, 0.0f, 1.0f);          // raw uv: seam / continuity visible
    }
    if (mode == 3u)
    {
        return float4(triIdColor(triId), 1.0f);
    }
    if (mode == 4u)
    {
        // M1.3: cluster visualization. All three vertices of a triangle carry the
        // same baked color (one cluster), so interpolation is a constant.
        return float4(clusterColor, 1.0f);
    }

    // mode 0: textured path from M0.4, kept byte-for-byte identical.
    float4 base = g_baseColor.Sample(g_sampler, uv);
    float3 n = normalize(normal);
    // abs() keeps back faces lit too: with culling disabled the inner wall is visible.
    float ndl = abs(dot(n, normalize(g_lightDir.xyz)));
    // Khronos 官方 Suzanne_BaseColor.png 是中灰底；乘一档曝光让贴图细节（含黄色眼睛）
    // 在验收截图里肉眼可见，避免看起来像「没贴图的纯色模型」。
    float3 albedo = base.rgb * 2.2f;
    // M10.2：g_options.z=1（probe gather 态）时 ambient 因子置零 = 真替换——
    // 间接光由 probe_gather.slang csGatherCompose 补上（Q13-2 防双重计费）。
    // g_options.z 全路径空闲（g_options.y 被 frustumCull clusterCount /
    // params.options[0] pbr-naive 开关双重占用——首版误占 g_options.y 且漏改
    // 本条 textured 路径，全量回归 + PNG 逐字节对照双重实锤后修复）。
    const float amb = (g_options.z > 0.5f) ? 0.0f : g_lightDir.w;
    float3 lit = min(albedo * (amb + (1.0f - amb) * ndl), 1.0f);
    return float4(lit, 1.0f);
}

float4 psMain(PSInput input) : SV_Target
{
    uint mode = uint(g_options.x);
    // M-ASG1 §1：逐 prim 着色模式覆盖（b1 toonP2.w，CPU 按 prim 批次写入；
    // 0 = 跟随全局——Scene::draw 每帧覆写，per-prim lightConstants 各写各的）。
    if (g_toonP2.w > 0.5f) mode = uint(g_toonP2.w + 0.5f);
    // pbr-direct: mode 5 lives only on this entry (normal .glb / skin scenes);
    // see the binding-scope note at the top of this file.
    if (mode == 5u) return shadePbr(input.normal, input.worldPos, input.uv);
    // toon 穿插项：mode 6 与 pbr 同款 b1 作用域，只在此入口可达。
    if (mode == 6u) return shadeToon(input.normal, input.worldPos, input.uv);
    return shade(input.normal, input.uv, input.triId, mode, float3(0.0f, 0.0f, 0.0f));
}

float4 psCluster(PSInputCluster input) : SV_Target
{
    return shade(input.normal, input.uv, input.triId, uint(g_options.x), input.clusterColor);
}

// ============================================================================
// M4.0 (S4.0): GPU vertex pulling. Single drawIndexedIndirect, instanceCount =
// total cluster count (full draw — no culling yet; M4.1 adds compute culling).
//
// Per instance i (SV_InstanceID) we pull cluster i's meshlet out of three SSBOs:
//   g_vertexPool   : all cluster vertices, flattened (8 floats each: pos/normal/uv)
//   g_localIndices : per-cluster local triangle indices (uint32, 3 per triangle)
//   g_clusterMeta  : per-cluster [vertexBase, triangleCount, localIndexBase, pad]
//
// The index buffer is an identity range [0, stride) with stride = 3*maxTriCount,
// so SV_VertexID (= the index value) is the within-stride position; triInCluster
// = SV_VertexID/3. Triangles beyond triangleCount are dummy'd to NaN so the
// rasterizer discards them. This reproduces the cluster-mode geometry exactly.
// ============================================================================

StructuredBuffer<float> g_vertexPool  : register(t1);
StructuredBuffer<uint>  g_localIndices : register(t2);
StructuredBuffer<uint>  g_clusterMeta  : register(t3);
StructuredBuffer<uint>  g_visibleList  : register(t4);

struct VSCullOutput {
    float4 position      : SV_Position;
    float3 normal        : NORMAL;
    float2 uv            : TEXCOORD;
    float3 clusterColor  : CLUSTERCOLOR;
};

// vertexIndex 是 identity 索引缓冲的值（0..stride-1）；instanceIndex 是可见列表的
// 槽位，簇号经 g_visibleList 间接寻址得到（M4.1）。剔除关闭时列表是恒等映射，
// 与 M4.0 逐像素一致；剔除开启时槽位序不确定，但簇色按簇号取、绘制不透明 +
// 深度测试，像素与顺序无关。
VSCullOutput vsCull(uint instanceIndex : SV_InstanceID,
                    uint vertexIndex   : SV_VertexID) {
    VSCullOutput output;
    // 默认 dummy：NaN 裁剪坐标，光栅化阶段整三角被丢弃（bevy 同式）。
    output.position     = asfloat(0x7fc00000u).xxxx;
    output.normal       = 0.0f;
    output.uv           = 0.0f;
    output.clusterColor = 0.0f;

    const uint clusterId  = g_visibleList[instanceIndex];
    const uint metaBase   = clusterId * 4u;
    const uint vertexBase = g_clusterMeta[metaBase + 0u];
    const uint triCount   = g_clusterMeta[metaBase + 1u];
    const uint localBase  = g_clusterMeta[metaBase + 2u];

    const uint triInCluster = vertexIndex / 3u;
    const uint vertInTri    = vertexIndex % 3u;
    if (triInCluster >= triCount) return output;   // padding 三角 -> dummy

    const uint localIdx = g_localIndices[localBase + vertexIndex];
    const uint gv = vertexBase + localIdx;          // 顶点池里的全局顶点
    const uint b  = gv * 8u;                        // 8 float / 顶点
    const float3 pos = float3(g_vertexPool[b + 0u], g_vertexPool[b + 1u], g_vertexPool[b + 2u]);
    const float3 nrm = float3(g_vertexPool[b + 3u], g_vertexPool[b + 4u], g_vertexPool[b + 5u]);
    const float2 uv  = float2(g_vertexPool[b + 6u], g_vertexPool[b + 7u]);

    output.position     = mul(g_mvp, float4(pos, 1.0f));
    output.normal       = mul((float3x3)g_model, nrm);
    output.uv           = uv;
    // 簇色 = pcg(簇号)，与 cluster 场景 CPU 端 clusterColor() 同式 -> 截图逐像素一致。
    // 注意是簇号不是槽位：剔除开启时槽位序不确定，按槽位取色会闪。
    output.clusterColor = triIdColor(clusterId);
    return output;
}

struct PSCullInput {
    float4 position      : SV_Position;
    float3 normal        : NORMAL;
    float2 uv            : TEXCOORD;
    float3 clusterColor  : CLUSTERCOLOR;
    uint   triId         : SV_PrimitiveID;
};

float4 psCull(PSCullInput input) : SV_Target
{
    return shade(input.normal, input.uv, input.triId, uint(g_options.x), input.clusterColor);
}

// ============================================================================
// M-E1b.0 / M-E1b.2：ECS 场景入口对（资源布局见文件头注释段）。
// M-E1b.2 点光源：t6 每灯扩为 3 个 float4，vsScene 多输出 WORLDPOS 插值量，
// psScene 按 type 分支；方向灯分支的表达式保持 M-E1b.0 原样（基线逐字节依赖）。
// ============================================================================

StructuredBuffer<float4> g_instanceData : register(t5);
StructuredBuffer<float4> g_lights       : register(t6);

// M-ASG1 §1（per-object 属性表）：每实例一个 uint——bits[7:0] = shadingMode
// 覆盖（0 = 跟随全局 g_options.x），bits[15:8] = 光照组（0=场景/1=角色）。
// 缺省全 0 = 全局行为（逐字节保形）；vsScene 透传 nointerpolation 到 psScene。
StructuredBuffer<uint>   g_objAttrs     : register(t9);

// M-ASG1 §2（灯组）：每灯扩为 4 个 float4 —— {dir.xyz,I}、{color.rgb,type}、
// {pos.xyz,InvRadius/shadowSlot}、{group,0,0,0}；头部扩为 2 个 float4：
// [0]=(lightCount, ambient, 1/ΣI_g0(方向灯组0), pointCount)、[1]=(1/ΣI_g1,…)。
// 缺省全灯 group=0 → 输出与 3-float4 旧布局逐字节一致（值不变只挪位置）。

// M-ASG1 §0（城市卡通）：场景链 toon ramp LUT——glTF 路径的 g_toonRamp 在 t5，
// 但 ECS 布局 t5 = 实例缓冲；场景链独立占 t8（同一纹理句柄，两套布局各绑各槽，
// 互不干扰）。整数 Load 无采样器状态，双后端逐位一致（M-ASG0 同款纪律）。
Texture2D<float4> g_toonRampScene : register(t8);

// ----------------------------------------------------------------------------
// M-LTC0：矩形面光（--rect-light 测试旗标；type=2）。仅 shadeScenePBR 引用，
// 其余入口不碰 → 编译产物无该槽（t5/t6 per-entry 纪律同款）。
//   b3 = RectLightConstants（4 float4，volatile 恒绑定——t7/t8 恒绑定纪律）：
//        [0]=(center.xyz, intensity) [1]=(right.xyz, halfW)
//        [2]=(up.xyz, halfH)         [3]=(color.rgb, 0)
//        灯朝向 = right×up（指向被照侧）；角点 CCW：c0=-R-U c1=+R-U c2=+R+U c3=-R+U。
//   t10 = LTC LUT（CPU 从官方 ltc.inc 上传，renderer/src/ltc_lut_data.hpp）：
//        每表项 3 float4：row0=(m0..m3) row1=(m4..m7) row2=(m8, magnitude, 0,0)，
//        m[0..8]=glm::mat3 列主序（tabM 语义 = M^-1，Heitz demo 口径直接乘顶点），
//        索引 = ia + it*64（a=alpha 维最快）。最近邻取整（双后端逐位一致，§2.8）。
// ----------------------------------------------------------------------------
cbuffer RectLightConstants : register(b3)
{
    float4 g_rectPosI;    // xyz=center(world), w=intensity
    float4 g_rectRight;   // xyz=right axis (unit), w=halfWidth
    float4 g_rectUp;      // xyz=up axis (unit), w=halfHeight
    float4 g_rectColor;   // rgb=color, w=unused
}

StructuredBuffer<float4> g_ltcLut : register(t10);

struct VSInputScene
{
    float3 position : POSITION;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;
};

struct VSOutputScene
{
    float4 position : SV_Position;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;
    float3 tint     : TINT;
    float3 worldPos : WORLDPOS;   // M-E1b.2：点光衰减需要世界空间片元位置
    float  roughness : ROUGH;     // M-E1b.3：逐实例 PBR 粗糙度（t5[base+5].x）
    float  metallic  : METAL;     // M-E1b.3：逐实例 PBR 金属度（t5[base+5].y）
    float  normalScale : NORMALSCALE;   // P9 V2：t5[base+5].z（glTF normalTexture.scale）
    nointerpolation uint matFlags : MATFLAGS;   // P9 V2：t5[base+5].w（材质位掩码）
    float4 emissiveOcc : EMISSIVEOCC;   // P9 V2：t5[base+6]（emissiveFactor.rgb, occlStrength）
    nointerpolation uint objAttr : OBJATTR;   // M-ASG1 §1：t9 逐实例属性（mode|group）
};

VSOutputScene vsScene(VSInputScene input, uint instanceId : SV_InstanceID)
{
    VSOutputScene output;
    const uint base = instanceId * 8u;   // M1.5：t5 = 8 个 float4（原 7 + [7] 材质三元组）
    // [0..3] 是列主序的 4 列；HLSL 的 float4x4 构造参数按行填充，transpose 一次
    // 还原成「列 = c0..c3」的数学矩阵（mul(world, v) 即标准列向量变换）。
    const float4x4 world = transpose(float4x4(
        g_instanceData[base + 0u],
        g_instanceData[base + 1u],
        g_instanceData[base + 2u],
        g_instanceData[base + 3u]));
    const float3 worldPos = mul(world, float4(input.position, 1.0f)).xyz;
    output.position = mul(g_mvp, float4(worldPos, 1.0f));
    output.normal   = mul((float3x3)world, input.normal);
    output.uv       = input.uv;
    output.tint     = g_instanceData[base + 4u].xyz;
    output.worldPos = worldPos;
    output.roughness = g_instanceData[base + 5u].x;   // M-E1b.3：逐实例 PBR 材质
    output.metallic  = g_instanceData[base + 5u].y;
    output.normalScale = g_instanceData[base + 5u].z;   // P9 V2
    output.matFlags  = (uint)(g_instanceData[base + 5u].w + 0.5f);   // P9 V2
    output.emissiveOcc = g_instanceData[base + 6u];   // P9 V2
    output.objAttr    = g_objAttrs[instanceId];   // M-ASG1 §1（缺省 0 = 全局行为）
    return output;
}

// M-E1b.4：阴影 depth pass（b0 = lightViewProj，shadow pass 语义下复用
// SceneConstants 的 g_mvp 槽位；t5 实例缓冲与 vsScene 同一套）。正交投影下
// z/w ∈ [0,1] 且线性，PS 直接落 R32F——整数精度双后端一致。
struct VSOutputShadow
{
    float4 position : SV_Position;
};

VSOutputShadow vsShadow(VSInputScene input, uint instanceId : SV_InstanceID)
{
    VSOutputShadow output;
    const uint base = instanceId * 8u;
    // 与 vsScene 相同的列主序世界矩阵还原（transpose 一次）。
    const float4x4 world = transpose(float4x4(
        g_instanceData[base + 0u],
        g_instanceData[base + 1u],
        g_instanceData[base + 2u],
        g_instanceData[base + 3u]));
    const float3 worldPos = mul(world, float4(input.position, 1.0f)).xyz;
    output.position = mul(g_mvp, float4(worldPos, 1.0f));   // g_mvp = lightViewProj
    return output;
}

float4 psShadow(VSOutputShadow input) : SV_Target
{
    return float4(input.position.z, 0.0f, 0.0f, 1.0f);      // 正交深度（已除 w）
}

struct PSInputScene
{
    float4 position : SV_Position;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;
    float3 tint     : TINT;
    float3 worldPos : WORLDPOS;
    float  roughness : ROUGH;     // M-E1b.3：逐实例 PBR 粗糙度（VS 透传）
    float  metallic  : METAL;     // M-E1b.3：逐实例 PBR 金属度
    float  normalScale : NORMALSCALE;   // P9 V2
    nointerpolation uint matFlags : MATFLAGS;   // P9 V2
    float4 emissiveOcc : EMISSIVEOCC;   // P9 V2
    nointerpolation uint objAttr : OBJATTR;   // M-ASG1 §1：逐实例属性（mode|group）
};

// P9 V2：Mikkelsen 导数共切线框架（Mikkelsen 2011 "PerturbNormal"）。
// 世界坐标与 UV 的 ddx/ddy 就地构 TBN——不扩顶点格式、不要求 glTF TANGENT
// 属性（对拍：Filament material_parameter / bevy generate_tangents 均支持
// 此路径）。glTF 口径：UV V 轴向下、法线贴图 +Y 对齐 +V，导数框架天然一致
// 不翻转。退化（UV 无梯度 / 三角面退化）时保持几何法线。
float3 perturbNormal(float3 geomN, float3 tsN, float2 uv, float3 posW)
{
    const float3 dp1 = ddx(posW);
    const float3 dp2 = ddy(posW);
    const float2 duv1 = ddx(uv);
    const float2 duv2 = ddy(uv);
    const float3 dp2perp = cross(dp2, geomN);
    const float3 dp1perp = cross(geomN, dp1);
    float3 T = dp2perp * duv1.x + dp1perp * duv2.x;
    float3 B = dp2perp * duv1.y + dp1perp * duv2.y;
    const float t2 = dot(T, T);
    const float b2 = dot(B, B);
    float3 n = geomN;
    if (t2 > 1e-12f || b2 > 1e-12f)
    {
        const float invmax = rsqrt(max(t2, b2));
        T *= invmax;
        B *= invmax;
        n = normalize(T * tsN.x + B * tsN.y + geomN * tsN.z);
    }
    return n;
}

// ============================================================================
// M-ASG1 §0（城市卡通基座）：psScene 的 mode 6 toon 分支。键光 = 灯缓冲第一盏
// 方向灯（g_lights 头后遍历，type 由 color.w==0 判定），环境光 = g_lights[0].y
// （与 psScene PBR 同源）；ramp/软过渡/暗部偏色全部复用 b1 扩展（g_toonP/g_toonP2
// 与 shadeToon 同字段同语义），LUT 走场景链 t8。无阴影耦合（toon 分支不采样
// 阴影图——风格化路径，柔和阴影属 S15 VSM 地盘）。输出与 psScene 尾部同款
// gamma 编码（pow 1/2.2，场景链 RT UNORM 直写口径）。
// 缺省 mode=0：分支不进，与 M-ASG0 基线逐字节一致（bytes 保形条款）。
// ============================================================================
float4 shadeToonScene(PSInputScene input, uint objGroup)
{
    const float4 base = g_baseColor.Sample(g_sampler, input.uv);
    // albedo 推导与 psScene PBR 同式（sRGB→线性 × 逐实例 tint）。
    const float3 albedo = srgbToLinear(base.rgb) * input.tint;

    // 键光 = 灯缓冲第一盏「同光照组」方向灯（§2 角色独立打光：物体只吃本组灯；
    // 缺省全 0 组 → 与旧遍历同序同结果）。布局 §2：头 2 float4 + 每灯 4 float4。
    const float lightCount = g_lights[0].x;
    const float ambient    = g_lights[0].y;
    float3 keyDir  = float3(0.0f, 0.0f, 0.0f);
    float3 keyColor = float3(0.0f, 0.0f, 0.0f);
    float  keyInt  = 0.0f;
    for (uint i = 0u; i < (uint)lightCount; ++i)
    {
        const float4 color = g_lights[3u + i * 4u];
        if (color.w > 0.5f) continue;   // 点光跳过（键光只取方向灯）
        if ((uint)(g_lights[5u + i * 4u].x + 0.5f) != objGroup) continue;
        keyDir   = g_lights[2u + i * 4u].xyz;
        keyInt   = g_lights[2u + i * 4u].w;
        keyColor = color.rgb;
        break;
    }

    const float3 n = normalize(input.normal);
    const float3 v = normalize(g_cameraPos.xyz - input.worldPos);
    // 方向灯口径与 psScene 一致（abs() 关背面剔除时内壁也照亮；dir 已归一化）。
    const float NdotL = (keyInt > 0.0f) ? abs(dot(n, keyDir)) : 0.0f;
    const float NdotV = saturate(dot(n, v));

    // ramp：LUT 优先（g_toonP2.y，t8 整数 Load），否则三段阶梯/软过渡（g_toonP.x）。
    // 表达式与 shadeToon 逐字同源（双后端逐位纪律）。
    const float e = g_toonP.x;
    float3 ramp3;
    float rampGray;
    if (g_toonP2.y > 0.5f)
    {
        const int lutW = (int)g_toonP2.z;
        const int ri = clamp(int(NdotL * float(lutW)), 0, lutW - 1);
        ramp3 = g_toonRampScene.Load(int3(ri, 0, 0)).rgb;
        rampGray = (ramp3.r + ramp3.g + ramp3.b) * (1.0f / 3.0f);
    }
    else
    {
        float ramp;
        if (e <= 0.0f)
        {
            ramp = (NdotL < 0.5f)  ? 0.35f
                 : ((NdotL < 0.85f) ? 0.70f : 1.0f);
        }
        else
        {
            float t1 = smoothstep(0.5f - e, 0.5f + e, NdotL);
            float t2 = smoothstep(0.85f - e, 0.85f + e, NdotL);
            ramp = 0.35f + (0.70f - 0.35f) * t1 + (1.0f - 0.70f) * t2;
        }
        ramp3 = float3(ramp, ramp, ramp);
        rampGray = ramp;
    }
    // 暗部偏色：与 shadeToon 同式（g_toonP.yzw = tint RGB、g_toonP2.x = 强度）。
    float3 shadeTint = float3(1.0f, 1.0f, 1.0f);
    if (g_toonP2.x > 0.0f)
    {
        const float3 tintCol = lerp(float3(1.0f, 1.0f, 1.0f), g_toonP.yzw, g_toonP2.x);
        shadeTint = lerp(float3(1.0f, 1.0f, 1.0f), tintCol, 1.0f - rampGray);
    }
    // 键光染色：强度压回 1 做染色（shadeToon 同款 saturate(I*0.4)，不追能量守恒）。
    const float3 lightTint = keyColor * saturate(keyInt * 0.4f);
    // 二值高光（Blinn-Phong ×32 乘法链 step 0.5）与 rim（pow(1-NdotV,3) 乘法链）
    // ——pow 重写 1-ULP 分歧规避（shadeToon 同款乘法链）。
    const float3 h = normalize(keyDir + v);
    const float NdotH = saturate(dot(n, h));
    float p2  = NdotH * NdotH;
    float p4  = p2 * p2;
    float p8  = p4 * p4;
    float p16 = p8 * p8;
    const float spec = (keyInt > 0.0f) ? step(0.5f, p16 * p16) : 0.0f;
    float rv = 1.0f - NdotV;
    const float rim = rv * rv * rv * step(0.5f, rampGray);
    // 环境光底：flat ambient × albedo × 0.55 锚定系数（psScene 城市 ambient 0.55
    // 实测量级标定；toon 暗部以 shadeTint 偏色为主，ambient 只兜底不发黑）。
    const float3 lit = albedo * (0.12f + 0.88f * ramp3) * lightTint * shadeTint
                     + albedo * (ambient * 0.55f)
                     + spec * 0.6f * lightTint
                     + rim * 0.25f * lightTint
                     + input.emissiveOcc.xyz;
    const float3 encoded = pow(saturate(lit), 1.0f / 2.2f);
    return float4(encoded, 1.0f);
}

// ----------------------------------------------------------------------------
// M-LTC0：矩形面光解析积分（Heitz 2016 "Linearly Transformed Cosines"，
// Frostbite/three.js 向量 form factor 口径——无多边形裁剪，解析式地平线补偿）。
// 数据溯源：thirdparty/ltc-format/VENDOR.md（官方 fitLTC tabM/tabMagnitude）。
// 口径与实现要点：
//   * 边积分 = closed-loop Σ cross(v1,v2)·(θ/sinθ)，θ/sinθ 用论文补充材料的
//     有理多项式近似（three.js LTC_EdgeVectorFormFactor 同式，避免 acos 分支）；
//   * 地平线补偿 = max((|f|²+f.z)/(|f|+1), 0)（LTC_ClippedSphereFormFactor，
//     "Real-Time Area Lighting" p.102）；
//   * 背面剔除：lightNormal= cross(c1-c0, c3-c0)，dot 与片元位置 < 0 → 0
//     （单面光，CCW 角点；twoSided 不做——M-LTC0 范围外）；
//   * 漫反射 = 单位阵（Lambert 精确 form factor，能量可被 path tracer 对拍）；
//   * 镜面 = tabM 拟合阵（LUT 最近邻）× tabMagnitude × Schlick F（VENDOR 数据
//     无 tabMagFresn，Fresnel 用 N·V 五次方近似——M-LTC0 已声明口径）；
//   * T2 镜像不改变标量结果仅当边积分闭合环 Σcross 与地平线补偿符号一致——
//     这里按 Heitz demo 口径 T2 = cross(N, T1)（未镜像），角点 CCW 配套。
// ----------------------------------------------------------------------------
float3 ltcEdgeFormFactor(float3 v1, float3 v2)
{
    const float x = dot(v1, v2);
    const float y = abs(x);
    const float a = 0.8543985f + (0.4965155f + 0.0145206f * y) * y;
    const float b = 3.4175940f + (4.1616724f + y) * y;
    const float v = a / b;
    const float thetaSinTheta =
        (x > 0.0f) ? v : (0.5f * rsqrt(max(1.0f - x * x, 1e-7f)) - v);
    return cross(v1, v2) * thetaSinTheta;
}

// 单次求值：mInv 拟合阵 + magnitude 标量（漫反射传 identity/1.0f）。
// 返回 form factor × magnitude（标量 irradiance 项，未乘灯色/BRDF 系数）。
float ltcRectFormFactor(float3x3 mInv, float mag, float3 n, float3 v, float3 p)
{
    // 角点（CB 口径：right/up 已含半宽/半高缩放前的单位轴，此处乘半宽）
    const float3 cR = g_rectRight.xyz * g_rectRight.w;
    const float3 cU = g_rectUp.xyz * g_rectUp.w;
    const float3 C  = g_rectPosI.xyz;
    const float3 c0 = C - cR - cU;
    const float3 c1 = C + cR - cU;
    const float3 c2 = C + cR + cU;
    const float3 c3 = C - cR + cU;
    // 背面剔除（单面光）：dot(lightNormal, P - c0) < 0 → 零贡献
    const float3 ln = cross(c1 - c0, c3 - c0);
    if (dot(ln, p - c0) < 0.0f)
        return 0.0f;

    // N 空间基（Heitz demo 口径，未镜像 T2）
    const float3 T1 = normalize(v - n * dot(n, v));
    const float3 T2 = cross(n, T1);
    // Slang float3x3 三参构造 = 行主序：行 = T1/T2/n，即 d→(T1·d, T2·d, n·d)
    const float3x3 toN = float3x3(T1, T2, n);
    const float3x3 mat = mul(mInv, toN);

    float3 f = float3(0.0f, 0.0f, 0.0f);
    const float3 corners[4] = { c0, c1, c2, c3 };
    [unroll]
    for (uint k = 0u; k < 4u; ++k)
    {
        const float3 a = normalize(mul(mat, corners[k] - p));
        const float3 b = normalize(mul(mat, corners[(k + 1u) & 3u] - p));
        f += ltcEdgeFormFactor(a, b);
    }
    const float l = length(f);
    return max((l * l + f.z) / (l + 1.0f), 0.0f) * mag;
}

// LUT 取数 + 矩阵重建：索引 = ia + it*64（a=alpha 维最快）；最近邻取整。
// row0..row2 → float3x3：m[0..8] 列主序 → 行主序构造 row=(m0,m3,m6)/(m1,m4,m7)/
// (m2,m5,m8)。magnitude 在 row2.y。
void ltcFetchFit(float alpha, float3 n, float3 v,
                 out float3x3 mInv, out float mag)
{
    const float dotNV = saturate(dot(n, v));
    const float a = sqrt(saturate(alpha));            // LUT 参数化 a = sqrt(alpha)
    const float t = sqrt(1.0f - dotNV);               // LUT 参数化 t = sqrt(1-cosTheta)
    const uint ia = clamp(uint(a * 63.0f + 0.5f), 0u, 63u);
    const uint it = clamp(uint(t * 63.0f + 0.5f), 0u, 63u);
    const uint e = ia + it * 64u;
    const float4 r0 = g_ltcLut[e * 3u + 0u];
    const float4 r1 = g_ltcLut[e * 3u + 1u];
    const float4 r2 = g_ltcLut[e * 3u + 2u];
    mInv = float3x3(
        float3(r0.x, r0.w, r1.z),
        float3(r0.y, r1.x, r1.w),
        float3(r0.z, r1.y, r2.x));
    mag = r2.y;
}

// G8 足球：psScene 的 PBR 共享主体。alpha 透传 base.a（UNORM 直读，通道原样）
// ——由两个 SV_Target 入口分别消费：psScene 强制 1.0f（历史基线保形），
// psSceneBlend 原样透出（SrcAlpha/InvSrcAlpha 混合）。
float4 shadeScenePBR(PSInputScene input)
{
    // M-ASG1 §1：逐实例属性（t9 objAttr——bits[7:0] shadingMode 覆盖，0=跟随
    // 全局；bits[15:8] 光照组）。缺省 attr=0 → 与 M-ASG0 行为逐字节一致。
    const uint objMode  = input.objAttr & 0xFFu;
    const uint objGroup = (input.objAttr >> 8u) & 0xFFu;
    // M-ASG1 §0：mode 6 = 场景 toon（uniform 分支，缺省 0 不进 → 逐字节保形）。
    if ((objMode != 0u ? objMode : uint(g_options.x)) == 6u)
        return shadeToonScene(input, objGroup);

    // M-E1b.3：逐实例 Cook-Torrance PBR 多灯（方向灯 + 点光），替换 M-E1b.2 的 Lambert。
    // 口径与 shadePbr() 同式（Filament §4 / bevy / UE / Carrot 对拍，见 shadePbr 注释）；
    // 多灯累加沿用 E1b.2 的「方向灯按 1/ΣI 归一化、点光绝对累加」结构，避免 ΣI≈4.7 过曝、
    // 保住各灯色温差异（归一化只做乘法、倒数 CPU 预算 → 双后端 bytes 逐位一致）。
    float4 base = g_baseColor.Sample(g_sampler, input.uv);
    float3 albedo = srgbToLinear(base.rgb) * input.tint;   // 贴图 sRGB→线性（t0 保持 UNORM 直读）；tint 线性乘子

    // P9 V2 全 PBR：matFlags 位掩码（batch 级常量，draw 内全实例同值 →
    // uniform 分支）。flags=0 路径与 P9 V1 逐表达式一致（bytes 兼容基线）。
    const uint matFlags = input.matFlags;
    const bool hasMR       = (matFlags & 1u) != 0u;
    const bool hasNormal   = (matFlags & 2u) != 0u;
    const bool hasOccl     = (matFlags & 4u) != 0u;
    const bool hasEmissive = (matFlags & 8u) != 0u;

    // 逐实例材质（t5[base+5]）：缺省 roughness=1 / metallic=0（matte dielectric）。
    // 下限防 D 尖峰（k != 0），见 shadePbr 同款 clamp 理由。
    // hasMR：glTF metallicRoughness 贴图 G=roughness B=metallic（spec §3.9.3.1）
    // 覆盖逐实例标量（与 shadePbr :228-233 同口径）。
    float roughness = clamp(input.roughness, 0.045f, 1.0f);
    float metallic  = saturate(input.metallic);
    if (hasMR)
    {
        const float4 mr = g_metallicRoughness.Sample(g_sampler, input.uv);
        roughness = clamp(mr.g, 0.045f, 1.0f);
        metallic  = saturate(mr.b);
    }

    // hasNormal：切线空间法线贴图扰动（导数共切线框架，Mikkelsen）。
    float3 n = normalize(input.normal);
    if (hasNormal)
    {
        const float3 ts = g_normalTex.Sample(g_sampler, input.uv).xyz * 2.0f - 1.0f;
        n = perturbNormal(n, float3(ts.xy * input.normalScale, ts.z),
                          input.uv, input.worldPos);
    }
    float3 v = normalize(g_cameraPos.xyz - input.worldPos); // 视向量 V（b1 cameraPos）
    float3 F0    = lerp(float3(0.04f, 0.04f, 0.04f), albedo, metallic);
    float3 cDiff = albedo * (1.0f - metallic);              // metallic 下 baseColor 不进 diffuse

    const float lightCount      = g_lights[0].x;
    const float ambient         = g_lights[0].y;
    // M-ASG1 §2：方向灯 1/ΣI 归一化因子按物体光照组取（组 0=场景 / 组 1=角色，
    // 各自 CPU 预算；缺省全 0 组 → 恒取 [0].z 与旧一致）。
    const float invSumIntensity = (objGroup == 0u) ? g_lights[0].z : g_lights[1].x;            // 方向灯 1/ΣI（CPU 预算，仅方向灯）

    float3 Lo_dir = float3(0.0f, 0.0f, 0.0f);
    float3 Lo_point = float3(0.0f, 0.0f, 0.0f);
    // §2 布局：头 2 float4 + 每灯 4 个 float4：{dir.xyz, intensity}、{color.rgb, type}、
    // {position.xyz, InvRadius}、{group, 0, 0, 0}
    for (uint i = 0u; i < (uint)lightCount; ++i)
    {
        const float4 dirInt = g_lights[2u + i * 4u];
        const float4 color  = g_lights[3u + i * 4u];
        const float4 posRng = g_lights[4u + i * 4u];
        // M-ASG1 §2：物体只吃本光照组的灯（角色/场景解耦；组 0 全命中 = 旧行为）。
        if ((uint)(g_lights[5u + i * 4u].x + 0.5f) != objGroup) continue;

        float3 L;
        float NdotL;
        float3 radiance;
        float shadowFactor = 1.0f;   // M-E1b.4：方向灯分支可改写；点光恒 1。
        if (color.w > 1.5f)   // M-LTC0：矩形面光（type=2，--rect-light 测试旗标）
        {
            // 漫反射 = 单位阵精确 Lambert form factor；镜面 = LUT 拟合阵 ×
            // magnitude × Schlick F（口径见 ltcRectFormFactor 段注释）。
            // 累加沿用点光「绝对强度独立累加」结构（不进方向灯 1/ΣI 归一化）。
            float3x3 mInv; float mag;
            ltcFetchFit(roughness, n, v, mInv, mag);
            const float3x3 identity3 =
                float3x3(float3(1.0f, 0.0f, 0.0f),
                         float3(0.0f, 1.0f, 0.0f),
                         float3(0.0f, 0.0f, 1.0f));
            const float diffF = ltcRectFormFactor(identity3, 1.0f, n, v, input.worldPos);
            const float specF = ltcRectFormFactor(mInv, mag, n, v, input.worldPos);
            const float NdotV = saturate(dot(n, v));
            const float3 F = F0 + (1.0f - F0) * pow(1.0f - NdotV, 5.0f);
            const float3 radianceRect = color.rgb * dirInt.w;
            Lo_point += radianceRect * (cDiff * (diffF * (1.0f / kPi)) + F * specF);
            continue;
        }
        if (color.w > 0.5f)   // 点光
        {
            // M-E1b.2 同款 UE DeferredLightingCommon.ush:480-486 实读口径：
            //   DistanceAttenuation = 1/(d²+1) * Square(saturate(1 - Square(d²/r²)))
            //   L = ToLight * rsqrt(d²)，NoL = saturate(dot(N,L))
            // CPU 端写 InvRadius=1/range（UE LightData.InvRadius 同款）；点光按绝对强度
            // 独立累加，不进方向灯的 1/ΣI 归一化（否则 att<<1 会让点光几乎看不见）。
            const float3 toLight = posRng.xyz - input.worldPos;
            const float d2 = dot(toLight, toLight);
            L = toLight * rsqrt(max(d2, 1e-8f));
            const float q = d2 * posRng.w * posRng.w;       // d² * InvRadius²
            const float radiusMask = saturate(1.0f - q * q);
            const float att = (1.0f / (d2 + 1.0f)) * radiusMask * radiusMask;
            NdotL = max(dot(n, L), 0.0f);                   // 点光单面（物理口径）
            radiance = color.rgb * dirInt.w * att;
        }
        else                  // 方向灯
        {
            L = dirInt.xyz;
            NdotL = abs(dot(n, L));
            radiance = color.rgb * dirInt.w;

            // M-E1b.4：方向灯 2D 阴影。t6 posRng.w 复用为 shadowSlot+1（0=无阴影；
            // 方向灯分支原本不读该字段）。R32F 阴影图整数 texel Load + 3x3 PCF：
            // DX 视口约定 clip.y=+1 → 图像第 0 行（NVRHI Vulkan 视口换算与 DX 对齐，
            // 见 pipeline 注释），故接收侧 texel.y = (0.5 - ndc.y*0.5) * size。
            // ortho 下 clip.w==1，recDepth = clip.z 已在 [0,1]；视锥外全亮。
            const float slot = posRng.w;
            if (slot > 0.5f)
            {
                const uint si = (uint)(slot) - 1u;
                const float4 clip = mul(g_shadowViewProj[si], float4(input.worldPos, 1.0f));
                const float2 ndc = clip.xy / clip.w;
                const float recDepth = clip.z / clip.w;
                if (recDepth > 0.0f && recDepth < 1.0f &&
                    abs(ndc.x) <= 1.0f && abs(ndc.y) <= 1.0f)
                {
                    const float size = g_shadowParams[si].z;
                    // 坡度缩放 bias：MIN 混合存 nearest 深度，斜面上 texel 内深度跨度
                    // ∝ (1-NdotL)（PROBE-D2 实测：地面 ~0.004 / 头部斜面 ~0.028），
                    // 固定 bias 0.003 盖不住 → 满屏自阴影。0.035×(1-NdotL) 实测覆盖。
                    // G6.6：0.035 为城市尺度（深度跨度数 km）调的；足球场景深度跨度 ~400m、
// 球员 1.8m 高 = 归一化深度差仅 ~0.004，大 bias 直接吃掉影子。缩到 1/10。
                    const float slopeBias = 0.0035f * (1.0f - saturate(dot(n, L)));
                    const float bias = g_shadowParams[si].y + slopeBias;
                    const float2 uv = float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);
                    const int2 base = int2(floor(uv * size));
                    const int2 maxSize = int2(size, size) - int2(1, 1);
                    float lit = 0.0f;
#ifdef NL_TOON_HW_PCF
                    // M-ASG0（--shadow-hw，DX12）：硬件比较 PCF——3×3 tap，每 tap
                    // 双线性比较采样（有效 6×6 核，bevy shadow_sampling 口径）。
                    // b2 params.w = CPU 下发的 hw 旗标（Vulkan 树恒 0 → 走 else 手工路径）。
                    if (g_shadowParams[si].w > 0.5f)
                    {
                        float sh = 0.0f;
                        [unroll]
                        for (int hy = -1; hy <= 1; ++hy)
                        {
                            [unroll]
                            for (int hx = -1; hx <= 1; ++hx)
                            {
                                const float2 o = float2(float(hx), float(hy)) / size;
                                sh += g_shadowMap.SampleCmpLevelZero(
                                    g_shadowCmpSampler, float3(uv + o, float(si)),
                                    recDepth - bias);
                            }
                        }
                        lit = 1.0f - sh * (1.0f / 9.0f);
                    }
                    else
#endif
                    {
                        [unroll]
                        for (int dy = -1; dy <= 1; ++dy)
                        {
                            [unroll]
                            for (int dx = -1; dx <= 1; ++dx)
                            {
                                const int2 t = clamp(base + int2(dx, dy), int2(0, 0), maxSize);
                                lit += (g_shadowMap.Load(int4(t, si, 0)) >= recDepth - bias)
                                           ? 1.0f : 0.0f;
                            }
                        }
                        lit = lit * (1.0f / 9.0f);
                    }
                    shadowFactor = lit;
                }
            }
        }
        if (NdotL <= 0.0f) continue;

        const float3 h = normalize(L + v);
        const float NdotV = max(dot(n, v), 1e-4f);          // 掠射防 V 除零
        const float NdotH = saturate(dot(n, h));
        const float VdotH = saturate(dot(v, h));

        const float D = D_GGX(roughness, NdotH);
        const float Vis = V_SmithGGXCorrelated(roughness, NdotV, NdotL);
        const float3 F = F0 + (1.0f - F0) * pow(1.0f - VdotH, 5.0f);
        const float3 diffuse  = cDiff * (1.0f - F) * (1.0f / kPi);
        const float3 specular = D * Vis * F;
        const float3 brdf = (diffuse + specular) * NdotL;

        if (color.w > 0.5f) Lo_point += brdf * radiance;
        else                Lo_dir   += brdf * radiance * shadowFactor;
    }

    // ambient：flat irradiance = ambient·cDiff（无 IBL）。M-E1b.3：乘 (1-metallic)——
    // 金属无漫反射环境光，ambient 原样乘 albedo 会把金属暗部染成「粉底色」，
    // 还会抹平 metallic 0/1 的材质对比（E1b.3 验收主判据）。
    // 方向灯按 1/ΣI 归一化成加权平均（保色温差异、防过曝），点光绝对累加。
    // lightCount=0 时 invSumIntensity=0、Lo_dir=0 → 退化为纯 ambient。
    // 亮度锚定：Cook-Torrance 的 1/π 能量守恒 + 方向灯 1/ΣI 双重压缩，比 E1b.2
    // Lambert 整体暗 ~3×；shader 口径不动（与 shadePbr 同式），由场景布光补偿
    // （ambient 0.55 / 灯 color ×2.8，见 ecs-e1b*.scene）。
    // P9 V2：AO 只作用于环境光项（glTF spec：occlusion 只调 ambient/IBL，
    // 不动直接光）；emissive = factor × 贴图 sRGB→线性（t0 同口径），无贴图
    // 时 = factor 原值（glTF spec 允许只有 emissiveFactor 无贴图）。
    // flags=0 时 ao=1、emissive=0：×1.0f 与 +0.0f 在 IEEE 下精确 → bytes 兼容。
    float ao = 1.0f;
    if (hasOccl)
        ao = lerp(1.0f, g_occlusionTex.Sample(g_sampler, input.uv).r,
                  input.emissiveOcc.w);
    float3 emissive = input.emissiveOcc.xyz;
    if (hasEmissive)
        emissive *= srgbToLinear(g_emissiveTex.Sample(g_sampler, input.uv).rgb);
    // M-MAT0（拍板 A）：半球天空环境光。原式 = flat ambient（g_lights[0].y，
    // 实测 0.55）× cDiff，而 cDiff 里的 albedo 已 sRGB→线性（tier 贴图均值
    // ~0.09），乘积 ~0.05 → gamma 后仍近黑（M-BLD0 实拍黑块 2/255 实锤）。
    // 改：ambient 乘半球权重（朝上收满 / 水平半 / 朝下地面反弹）再乘天空散射色，
    // 让背光面读出墙面材质。放大系数经 tier 贴图亮度与 Lo_dir 量级标定：
    // 朝上 2.0 → 楼顶不压过直光，侧面 1.45 → 墙面可辨，朝下 0.9 → 底面不发灰。
    const float3 skyTint = float3(0.74f, 0.83f, 1.0f);   // 淡天蓝（瑞利散射压暗红）
    const float hemi = saturate(0.5f + 0.5f * n.y);
    const float skyScale = ambient * (0.9f + 1.1f * hemi);
    // M-MAT1（缓解包②）：天空环境镜面（IBL-lite）。无 IBL/反射探针下玻璃与金属
    // 只有直光镜面 → 远看「橡皮泥/黑棍」。UE Mobile envBRDF 近似（Karim do Aly
    // 拟合式）+ M-MAT0 半球权重同源：reflect(-v,n) 的半球插值取代探针采样。
    // 粗糙面视觉锚定：envF 在 rough→1 发散到 ~0.45（积分口径对白穹成立，但这里
    // skyScale 是漫反射亮度锚），×0.4×sqrt(1-rough) 压回——玻璃（rough 0.15）
    // 掠射仍保有 ~0.6 的天空反射，混凝土只剩 ~0.06 不发灰。
    const float NdotVenv = max(dot(n, v), 1e-4f);
    const float4 envC0 = float4(-1.0f, -0.0275f, -0.572f, 0.022f);
    const float4 envC1 = float4(1.0f, 0.0425f, 1.04f, -0.04f);
    const float4 envR = roughness * envC0 + envC1;
    const float a004 = min(envR.x * envR.x, exp2(-9.28f * NdotVenv)) * envR.x + envR.y;
    const float2 envAB = float2(-1.04f, 1.04f) * a004 + envR.zw;
    const float3 envF = F0 * envAB.x + envAB.y;
    const float hemiR = saturate(0.5f + 0.5f * reflect(-v, n).y);
    const float3 specSky = skyTint * skyScale * envF * (0.9f + 1.1f * hemiR)
                         * 0.4f * sqrt(max(1.0f - roughness, 0.0f)) * ao;
    float3 Lo = skyScale * cDiff * ao * skyTint
              + specSky
              + Lo_dir * invSumIntensity + Lo_point + emissive;
    float3 encoded = pow(saturate(Lo), 1.0f / 2.2f);        // 交换链 UNORM 直写 → gamma 编码
    // G8 足球：alpha 透传 base.a（UNORM 直读，通道原样）——blend 管线入口
    // （psSceneBlend）用 SrcAlpha/InvSrcAlpha 消费；toon 分支（shadeToonScene）
    // 仍返回 1.0f 不动。注意不透明入口不能直接用本返回值：实测 night-demo /
    // ecs-e1b 贴图带 0 alpha 背景（billboard 树卡等），透传会把 PNG alpha 字节
    // 打穿（mirror-scene / asg0shwhw 基线 2026-11-24 实锤）——opaque 走 psScene
    // 包装层强制 1.0f。
    return float4(encoded, base.a);
}

// opaque 主入口（ECS 场景缺省管线）：RGB 与 shadeScenePBR 同式，alpha 恒 1.0f
// ——与 G8 改动前的 psScene 返回值逐字节一致（历史基线保形）。
float4 psScene(PSInputScene input) : SV_Target
{
    return float4(shadeScenePBR(input).rgb, 1.0f);
}

// G8 足球：alpha BLEND 管线专用入口（仅 pipelineSceneBlend_ 消费，不透明
// batch 永不到达）——alpha 透传 base.a 供 SrcAlpha/InvSrcAlpha 混合。
float4 psSceneBlend(PSInputScene input) : SV_Target
{
    return shadeScenePBR(input);
}

// ============================================================================
// toon 穿插项：描边壳入口对（背面外扩，TOON-PLAN §2）。
//   绘制顺序契约（Scene::draw）：outline 先画并写深度，正常面后画盖掉内侧，
//   只露轮廓；顺序反了内侧描边残留。剔除方向按项目约定 setFrontCounterClockwise
//   (true)：CCW 外表面被判 back → 管线取 RasterCullMode::Front 画背面壳。
//   外扩在世界空间（等世界宽度）：pos + worldNormal * width 再 mul(g_mvp,…)。
//   b0 只有 g_mvp/g_model 两个矩阵（160B 禁整块 memcpy 不加字段），view space
//   外扩需要的 view 矩阵不在场——世界空间外扩用现有矩阵达成同一语义（开工
//   勘误③）。宽度走 g_options.w（Scene::draw 仅 outlineWidth>0 时覆写，
//   --vsm-rayref 的 options[3] 不受影响）；描边颜色写死近黑常数（确定性）。
//   仅 b0 引用 → outline 管线配 b0-only 绑定布局/绑定集（scene.cpp 独立建），
//   与 init（t0/b1/s0）/cluster（SSBO）两路布局互不干扰。
// ============================================================================

struct VSOutlineOutput
{
    float4 position : SV_Position;
};

VSOutlineOutput vsOutline(VSInput input)
{
    VSOutlineOutput output;
    float3 worldPos = mul(g_model, float4(input.position, 1.0f)).xyz;
    float3 worldN   = normalize(mul((float3x3)g_model, input.normal));
    // 宽度符号位编码（Scene::draw 写入）：w>0 = 等世界宽（外扩 worldN*w）；
    // w<0 = 等屏宽（--outline-clip：沿投影后的法线方向在 clip 空间外扩，
    // NDC 偏移恒 = |w|，与视距无关）。法线方向近平行视线时 d≈0，显式分支
    // 落 (0,0) 防除零 NaN（NaN 会毒化整个图元）。z/w 用 base 的（外扩在
    // xy 平面，深度取未外扩值——等世界宽模式的 z 由外扩顶点投影，两者语义一致）。
    float w    = g_options.w;
    float wAbs = abs(w);
    float4 base = mul(g_mvp, float4(worldPos, 1.0f));
    if (w < 0.0f)
    {
        float4 tip   = mul(g_mvp, float4(worldPos + worldN * wAbs, 1.0f));
        float2 d     = tip.xy - base.xy;
        float  len   = length(d);
        float2 dir   = (len > 1e-7f) ? d / len : float2(0.0f, 0.0f);
        output.position.xy = base.xy + dir * (wAbs * base.w);   // NDC 偏移恒 = wAbs
        output.position.zw = base.zw;
    }
    else
    {
        output.position = mul(g_mvp, float4(worldPos + worldN * wAbs, 1.0f));
    }
    return output;
}

// M-ASG0：描边色 uniform（--outline-color）。outline 入口专用 cbuffer（绑定槽
// b1=volatile slot 1，16B；与 psMain 的 LightConstants 同槽不同布局——per-entry
// 纪律，outline 单独编译互不见面）。CPU 每帧先写后绑；缺省值 = tag toon 写死
// 的近黑 (0.05,0.05,0.05)，不传旗标 bytes 保形。
cbuffer OutlineConstants : register(b1)
{
    float4 g_outlineColor;   // rgb = 描边色，a 未用
};

float4 psOutline(VSOutlineOutput input) : SV_Target
{
    return float4(g_outlineColor.rgb, 1.0f);
}

// ============================================================================
// M-ASG1 §0：ECS 路径描边壳入口对。vsScene 的世界矩阵在 t5 逐实例（vsOutline 的
// g_model 是 glTF 单 draw 语义）——vsOutlineScene 按 instanceId 还原世界矩阵后
// 走与 vsOutline 完全相同的外扩逻辑（等世界宽 w>0 / 等屏宽 w<0 符号位编码）。
// ps 侧与 glTF 完全同色（OutlineConstants b1），独立编译为 psoutlinescene
// 入口（per-entry 纪律：与 psOutline 不共享 DXIL 产物，kArtifacts 各自登记）。
// 管线：CullMode::Front 背面壳 + 深度写（先画壳后画正常面，绘制顺序契约同上）。
// ============================================================================
VSOutlineOutput vsOutlineScene(VSInputScene input, uint instanceId : SV_InstanceID)
{
    VSOutlineOutput output;
    const uint base = instanceId * 8u;
    const float4x4 world = transpose(float4x4(
        g_instanceData[base + 0u],
        g_instanceData[base + 1u],
        g_instanceData[base + 2u],
        g_instanceData[base + 3u]));
    const float3 worldPos = mul(world, float4(input.position, 1.0f)).xyz;
    const float3 worldN   = normalize(mul((float3x3)world, input.normal));
    // 与 vsOutline 同款双模式外扩（宽度 g_options.w 符号位编码；d≈0 防 NaN）。
    float w    = g_options.w;
    float wAbs = abs(w);
    float4 clipPos = mul(g_mvp, float4(worldPos, 1.0f));   // ECS 链 g_mvp = viewProj
    if (w < 0.0f)
    {
        float4 tip   = mul(g_mvp, float4(worldPos + worldN * wAbs, 1.0f));
        float2 d     = tip.xy - clipPos.xy;
        float  len   = length(d);
        float2 dir   = (len > 1e-7f) ? d / len : float2(0.0f, 0.0f);
        output.position.xy = clipPos.xy + dir * (wAbs * clipPos.w);
        output.position.zw = clipPos.zw;
    }
    else
    {
        output.position = mul(g_mvp, float4(worldPos + worldN * wAbs, 1.0f));
    }
    return output;
}

float4 psOutlineScene(VSOutlineOutput input) : SV_Target
{
    return float4(g_outlineColor.rgb, 1.0f);
}
