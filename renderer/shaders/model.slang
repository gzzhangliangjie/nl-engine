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
    float4   g_mrF;          // x = metallicFactor, y = roughnessFactor, z = pbr-naive debug switch (>=0.5 skips sRGB->linear),
                             // w = REF-T10 transmissionFactor（薄壁透射，0=关保形）
    float4   g_toonP;        // toon 穿插项追加（2026-11-22 全做）：x = 色阶软过渡半宽 e（[0,0.5)，0=硬阶梯逐字节保形）；
                             // M-ASG0：yzw = 暗部偏色 RGB（--toon-tint；白 = 恒等）
    float4   g_toonP2;       // M-ASG0 追加：x = 偏色强度 0..1（0 = 恒等保形），y = ramp LUT 启用（>0.5 = 采样 t5 LUT），
                             // z = ramp LUT 宽度（整数），w 预留
    float4   g_envP;         // M-IBL0 追加：x = IBL 环境启用（>0.5 开），y = 环境强度，
                             // z = M-IBL1 起 = baseColor KHR_texture_transform UV scale
                             //（原曝光恒 1 未消费，0 = 保形不缩放），
                             // w = M-IBL1 clearcoatTexture 遮罩启用（>0.5 采样 t9）。
    float4   g_ccP;          // M-EXT0 追加：x = clearcoat 因子（0=关），y = ccRoughness，
                             // z = normalScale（0=无贴图关），w = normal UV scale。
    float4   g_sheenP;       // M-IBL1 追加：rgb = sheenColorFactor（0=无 sheen 层），
                             // w = sheenRoughnessFactor。144→160B（尾部扩槽先例）
    float4   g_tonemapP;     // 效果对齐 P0-1：x = toneMapMode（0=NONE 仅 gamma 官方默认，
                             // 1=ACES_HILL 旧行为，2=NARKOWICZ），y = exposure。160→176B
                             // z = officialIBL 开关（>0.5 = 官方 IBL 1:1 合成链路，随 mode=0 自动开）；
                             // w = 环境旋转弧度（官方 u_EnvRotation = rotateY(90°)，mode=0 时为 +π/2）。
    float4   g_emissiveP;    // 效果对齐 P0-4：rgb = emissiveFactor，a = occlusion strength。176→192B
    float4   g_iblChainP;    // IBL 链参数化（2026-11-29 Babylon 对齐拍板：参数跟资产走）。
                             // x = 家族（0=glTF 官方链保形，1=Babylon .env 口径），
                             // y = lodGenerationScale（Babylon 0.8），z = GGX 最大 lod，
                             // w = 折射 ior（1.5）。192→208B 尾部扩槽（先例同款）。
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
// M-IBL0：IBL 环境贴图组（psMain shadePbr env 分支专属；t7 在 psScene 调用图
// 是 g_shadowMap Texture2DArray——per-entry 死剥离互不见面，t1/t5 先例同款）。
Texture2D<float4> g_iblPrefilter : register(t6);   // RGBA16F cube-atlas 1536x512 ×10 mip
TextureCube<float4> g_iblPrefilterCube : register(t13); // 原生 .env 真 cube（family 2 硬件
                                                    // 无缝采样；atlas 面边界渗色无法复现
                                                    // 官方 samplerCube 行为，2026-11-29）
                                                   // （官方 GGX PMREM：mip0..5，
                                                   // roughness=l/4；lod=rough·4）
Texture2D<float4> g_iblLut       : register(t7);   // RGBA32F split-sum LUT：.rg=GGX .b=Charlie（P0-3 扩）
Texture2D<float4> g_babylonLut   : register(t12);  // RGBA32F 256²：官方 correlatedMSBRDF 逐字节
                                                   // （height-correlated+MS，fromRGBD=rgb/a，u=NdotV v=rough）
Texture2D<float4> g_iblIrradiance : register(t8);  // 官方 Lambertian cube-atlas
                                                   // （1536x512 单 mip，cosine
                                                   // N=2048 卷积）
// M-IBL1：clearcoatTexture 遮罩（psMain shadePbr 专属；t9 在 psScene 是 g_objAttrs
// StructuredBuffer——跨入口 dead-strip 互不见面，t1/t5/t7/t8 先例同款）。
Texture2D<float4> g_ccMask : register(t9);
// REF-T10：透射背景（不透明场景色副本；psMain shadePbr 专属。t10 在 psScene 是
// g_ltcLut StructuredBuffer——跨入口 dead-strip，t1/t5/t8/t9 先例同款互不见面）。
Texture2D<float4> g_transmissionBg : register(t10);
// P0-3：Charlie sheen PMREM（mip0..5，采样 lod=sr·4）。t11 在 psScene 无声明——
// 跨入口 dead-strip 互不见面（t1/t5/t8/t9/t10 先例同款）。
Texture2D<float4> g_charlieAtlas : register(t11);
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
//   t5 = g_instanceData：每实例 7 个 float4（M-E1b.3 由 5 扩到 7）：
//        [0..3] = 世界矩阵列主序 4 列（TransformComponent::getWorldMatrix()），
//        [4]    = (tint.rgb, 0)（ModelComponent::tint），
//        [5]    = (roughness, metallic, 0, 0)（M-E1b.3 逐实例 PBR 材质，缺省 1/0）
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
    bool   isFront  : SV_IsFrontFace;   // Babylon TWOSIDEDLIGHTING：背面法线翻向观察者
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
    // 官方/Filament 稳定代数形式：(NoH·a²−NoH)·NoH + 1 —— 与旧式
    // (1−NoH²)+a² 数学恒等，但 NoH→1 无灾难性消去。旧式在清漆瓣 ccR=0
    //（a=0）且子光照点 h≈n → NoH 舍入到精确 1.0 时分母恰为 0 → 0/0=NaN
    // → direct=NaN → 全黑条纹/散点（2026-11-28 实锤；flake 扰动把 NaN patch
    // 打散成散点、平滑 ccN 下呈条带，codegen 对 FMA 收缩敏感所以探针时隐时现）。
    const float a2 = roughness * roughness;
    const float f  = (NdotH * a2 - NdotH) * NdotH + 1.0f;
    // 守卫：a2=0（清漆 ccR=0）且 NoH 舍入到精确 1.0 时 f=0 → 0/0=NaN（官方
    // 原式同样有此边界，只是官方样例 ccR>0 没踩）。f≤0 时瓣宽为零 → 贡献 0。
    return (f > 0.0f) ? a2 / (kPi * f * f) : 0.0f;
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
// M-IBL0：方向 → equirect uv（env.slang csIblPrefilter 正映射的严格逆）。
// 文件作用域（slang 不允许嵌套函数定义）。
static const float kPiIbl = 3.14159265358979f;
float2 equirectUv(float3 d)
{
    // 2026-11-28 黑散点破案：d.x=d.z=0（±Y 天顶/天底方向）时 atan2(0,0) 在
    // DXIL 返回 NaN → uv=NaN → prefilter 采样 NaN → color=lerp(color,NaN,ccW)
    // 全 NaN → KhronosPbrNeutral x=NaN 走 offset=0.04 分支 → tc-=0.04 →
    // saturate 全 0 = 精确黑散点（球顶 rC 朝天顶的像素；官方样例 cubemap 直采
    // 无 atan2 故不踩）。z 兜底 1e-8：方向角分辨率远超纹理精度，视觉零影响。
    const float z = (abs(d.x) < 1e-9f && abs(d.z) < 1e-9f) ? 1e-8f : d.z;
    return float2(atan2(d.x, z) / (2.0f * kPiIbl) + 0.5f,
                  0.5f - asin(clamp(d.y, -1.0f, 1.0f)) / kPiIbl);
}

// diag4 专用：方向 → GGX cube-atlas uv（与 env.slang dirToCubeAtlasUv 同式，
// 3×2 面布局；face 边缘渗色对本诊断无影响）。
float2 diagCubeAtlasUv(float3 d)
{
    const float ax = abs(d.x), ay = abs(d.y), az = abs(d.z);
    float2 uv; uint face;
    if (ax >= ay && ax >= az) {
        face = d.x > 0.0f ? 0u : 1u;
        uv = (d.x > 0.0f) ? float2(-d.z, d.y) : float2(d.z, d.y);
        uv /= d.x;
    } else if (ay >= az) {
        face = d.y > 0.0f ? 2u : 3u;
        uv = (d.y > 0.0f) ? float2(d.x, d.z) : float2(d.x, -d.z);
        uv /= d.y;
    } else {
        face = d.z > 0.0f ? 4u : 5u;
        uv = (d.z > 0.0f) ? float2(d.x, d.y) : float2(-d.x, d.y);
        uv /= d.z;
    }
    const uint col = face % 3u, row = face / 3u;
    return float2((float(col) + saturate(uv.x * 0.5f + 0.5f)) / 3.0f,
                  (float(row) + saturate(uv.y * 0.5f + 0.5f)) / 2.0f);
}

// 效果对齐（2026-11-28）：官方 PMREM cube-atlas 采样端映射（env.slang
// csIblPrefilterGgx/csIblLambertian 写入映射的严格逆，成对自洽函数）。
// cube 3×2 face atlas（每面 256²，atlas 1536×512）。
// 家族 2（原生 .env 直传，2026-11-29）：照抄 GPU samplerCube 底层机制——
//   GL 规范六面选择表（OpenGL spec Cube Map Texture Selection 原表，
//   Babylon/WebGL 硬件同款）+ 方向转 Babylon LH 世界（z 取反，引擎 RH 世界
//   与 .env 数据世界的唯一差异）。数据侧 6 面 PNG 零变换直传（Babylon
//   _uploadImageToTexture 原样：TEXTURE_CUBE_MAP_POSITIVE_X+n，无翻转）。
//   sc/tc 表：+X(−rz,−ry) −X(+rz,−ry) +Y(+rx,+rz) −Y(+rx,−rz)
//             +Z(+rx,−ry) −Z(−rx,−ry)；s=(sc/|ma|+1)/2，t 同理，
//             t=0 = 首行（GL/D3D texel 布局一致，row0 语义相同）。
float2 dirToCubeAtlasUv(float3 d)
{
    if (g_iblChainP.x > 1.5f)
    {
        // 方向转 Babylon 世界：x 取反（glTF loader LH 转换 rotY(180°)·scale(1,1,-1)
        // ≡ diag(-1,1,1)，loader 源码实锤 2026-11-29；pre/sheen/cc 已改走真 cube
        // samplePrefilter，此处仅剩 irr atlas 采样）。
        const float3 db = float3(-d.x, d.y, d.z);
        const float ax = abs(db.x), ay = abs(db.y), az = abs(db.z);
        uint face; float2 st;
        if (ax >= ay && ax >= az) {
            face = db.x > 0.0f ? 0u : 1u;
            st = db.x > 0.0f ? float2(-db.z, -db.y) : float2(db.z, -db.y);
            st /= ax;
        } else if (ay >= az) {
            face = db.y > 0.0f ? 2u : 3u;
            // GL spec Table 8.19：±Y 两面 sc/tc 同式（sc=+rx, tc=+rz）——
            // tc 对 ±Y 都取 +rz，此前 −Y 写成 −rz 是单面方向错（dbg41 对拍实锤）。
            st = float2(db.x, db.z);
            st /= ay;
        } else {
            face = db.z > 0.0f ? 4u : 5u;
            st = db.z > 0.0f ? float2(db.x, -db.y) : float2(-db.x, -db.y);
            st /= az;
        }
        const uint col = face % 3u, row = face / 3u;
        return float2((float(col) + saturate(st.x * 0.5f + 0.5f)) / 3.0f,
                      (float(row) + saturate(st.y * 0.5f + 0.5f)) / 2.0f);
    }
    const float ax = abs(d.x), ay = abs(d.y), az = abs(d.z);
    float2 uv;
    uint face;

    // 官方硬件 cube sampler 同款透视除法（2026-11-28 实锤修复，同 env.slang）
    if (ax >= ay && ax >= az) {
        face = d.x > 0.0f ? 0u : 1u;
        uv = (d.x > 0.0f) ? float2(-d.z, d.y) : float2(d.z, d.y);
        uv /= d.x;
    } else if (ay >= az) {
        face = d.y > 0.0f ? 2u : 3u;
        uv = (d.y > 0.0f) ? float2(d.x, d.z) : float2(d.x, -d.z);
        uv /= d.y;
    } else {
        face = d.z > 0.0f ? 4u : 5u;
        uv = (d.z > 0.0f) ? float2(d.x, d.y) : float2(-d.x, d.y);
        uv /= d.z;
    }
    const uint col = face % 3u, row = face / 3u;
    return float2((float(col) + saturate(uv.x * 0.5f + 0.5f)) / 3.0f,
                  (float(row) + saturate(uv.y * 0.5f + 0.5f)) / 2.0f);
}

// family 2 预滤波采样：真 cube 硬件采样。
// 方向口径（2026-11-30 按官方源码重定，不再沿用七变体扫描结论）：
//   官方 loader _createRootNode（babylonjs.loaders 9.38 原文）在 LH 场景下给
//   __root__ 设 rotation=[0,1,0,0]（rotY180）× scale=[1,1,-1] → 合成
//   diag(-1,1,1) = x 镜像。故 Babylon 世界方向 db = (-d.x, d.y, d.z)；
//   .env cube 数据定义在 Babylon 世界，采样方向必须走同一变换。
//   数据侧已按官方口径逐面 V 翻转（scene.cpp native 解码 → 面 row0 = PNG 底行），
//   两侧 row0 语义一致后不再需要任何 z/y 翻转。旧基线 float3(d.x,d.y,-d.z)
//   是终色扫描筛出的补偿项（禁手族），数据翻转后已无源码依据。
//   r41/r43 的"方向证伪"渲染命令漏 --shading pbr，结论作废，不作为反证。
float4 samplePrefilter(float3 d, float lod)
{
    if (g_iblChainP.x > 1.5f)
        return g_iblPrefilterCube.SampleLevel(g_sampler, float3(-d.x, d.y, d.z), lod);
    return g_iblPrefilter.SampleLevel(g_sampler, dirToCubeAtlasUv(d), lod);
}

// IBL 链 lod（2026-11-29 参数化）：roughness → prefiltered atlas mip lod。
//   glTF 官方（家族 0）：lod = r·4 —— 5 级链 roughness=l/4 的严格反解。
//   Babylon（家族 1）：lod = log2(faceDim·(r²+0.0005))·lodGenScale ——
//     pbrIBLFunctions.getLodFromAlphaG（convertRoughnessToAverageSlope 含
//     MINIMUMVARIANCE=0.0005）× .env 头 lodGenerationScale=0.8 的官方近似
//     口径照抄（Babylon roughness=1 也只到 lod≈6.4/8，勿"修正"）。
// 面尺寸恒 256（kCubeAtlasFace，两侧链同款）。
// 2026-11-30 新增第二参 aaAlphaG = Babylon Specular AA 的 alphaG 增量
//   （官方三材质 enableSpecularAntiAliasing=true → SPECULARAA define 生效；
//    pbrBlockGeometryInfo 原文 `alphaG += AARoughnessFactors.y`）。
//   含义：法线在屏幕空间变化剧烈处（曲面 / 法线贴图 / 掠射）lod 被抬高 →
//   env 更糊更亮；平坦处几乎不变。glTF 家族传 0 保持逐字节保形（gsr 无此机制）。
float iblChainLod(float rough, float aaAlphaG)
{
    const float r = clamp(rough, 0.0f, 1.0f);
    if (g_iblChainP.x > 0.5f)
        return clamp(log2(256.0f * (r * r + 0.0005f + aaAlphaG)) * g_iblChainP.y,
                     0.0f, g_iblChainP.z);
    return r * 4.0f;
}

// BRDF LUT 采样 UV：官方 LUT 纹理用 clamp 寻址；我方模型链共享 Wrap 采样器，
//   u/v=1.0（roughness=1 / NdotV=1）会与 0 行混——实测 rough=1 的绒布 .g 从
//   0.316 被抬到 0.659（镜面 2×），故显式收敛到纹素中心（等价 clamp）。
//   t7 = 1024²（glTF 家族），t12 = 256²（Babylon 家族）。
float2 lutUv1024(float2 uv) { const float e = 0.5f / 1024.0f; return clamp(uv, float2(e, e), float2(1.0f - e, 1.0f - e)); }
float2 lutUv256(float2 uv)  { const float e = 0.5f / 256.0f;  return clamp(uv, float2(e, e), float2(1.0f - e, 1.0f - e)); }

// Babylon getAARoughnessFactors（pbrHelperFunctions.js 原文，逐行照抄）：
//   slopeSquare = max(dot(dFdx(n),dFdx(n)), dot(dFdy(n),dFdy(n)))
//   geometricRoughnessFactor = pow(saturate(slopeSquare), 1/3)   （直射光用，.x）
//   geometricAlphaGFactor    = sqrt(slopeSquare) * 0.75          （env lod 用，.y）
float2 aaRoughnessFactors(float3 nrm)
{
    const float3 ndx = ddx(nrm);
    const float3 ndy = ddy(nrm);
    const float slopeSquare = max(dot(ndx, ndx), dot(ndy, ndy));
    const float geomRough = pow(saturate(slopeSquare), 0.333f);
    const float geomAlphaG = sqrt(slopeSquare) * 0.75f;
    return float2(geomRough, geomAlphaG);
}

// Babylon fromRGBD（helperFunctions.js 原式：toLinearSpace=pow(·,LinearEncodePowerApprox
// =2.2)，/a）。原生 .env 直传（家族 2）时 prefiltered atlas 内容 = RGBD byte/255
//（Babylon 离线卷积原 mip，未经任何重采样）；glTF 家族 / 旧烘焙 = 线性直读保形。
float3 iblPrefilterDecoded(float4 s)
{
    return (g_iblChainP.x > 1.5f) ? pow(s.rgb, 2.2f) / max(s.a, 1e-4f) : s.rgb;
}

// M-EXT0：normal 贴图扰动（无 TANGENT 顶点属性 → screen-space TBN，
// LearnOpenGL/Filament perturbNormalArb 同口径；glTF 合法回退，真切线属性挂 M-GEO0）。
float3 perturbNormal(float3 pos, float3 n, float2 nuv, float3 texN, float scale)
{
    const float3 dp1 = ddx(pos);
    const float3 dp2 = ddy(pos);
    const float2 duv1 = ddx(nuv);
    const float2 duv2 = ddy(nuv);
    const float3 dp2perp = cross(dp2, n);
    const float3 dp1perp = cross(n, dp1);
    float3 t = dp2perp * duv1.x + dp1perp * duv2.x;
    float3 b = dp2perp * duv1.y + dp1perp * duv2.y;
    // 官方 cotangent_frame 原文：
    //   float det=max(dot(tangent,tangent),dot(bitangent,bitangent));
    //   float invmax=det==0.0 ? 0.0 : inversesqrt(det);
    // 按官方补 det==0 保护（2026-11-29），源码逐行对齐。
    const float det = max(dot(t, t), dot(b, b));
    const float invmax = rsqrt(det);
    return normalize(t * (invmax * texN.x * scale)
                   + b * (invmax * texN.y * scale)
                   + n * texN.z);
}

// 官方 fresnel.glsl f_Schlick 口径：x = clamp(1-VdotH, 0, 1)——不加 clamp 时
// 浮点舍入 dot 可取 1.0000001 → pow(负, 5) = NaN → 全黑条纹（2026-11-28 实锤，
// 黑条纹 = 子光照点 VdotH≈1 区域；Python 对拍用精确算术踩不到）。
float schlickPow5(float d)
{
    const float x = clamp(1.0f - d, 0.0f, 1.0f);
    return x * x * x * x * x;
}

// ---- M-IBL1：KHR_materials_sheen（官方 brdf.glsl D_Charlie / V_Sheen 逐行）----
// 红绒布掠射边高光的唯一来源。slang 无 3 参 max，嵌套写。
float lambdaSheenNumericHelper(float x, float alphaG)
{
    const float oma2 = (1.0f - alphaG) * (1.0f - alphaG);
    const float a = lerp(21.5473f, 25.3245f, oma2);
    const float b = lerp(3.82987f, 3.32435f, oma2);
    const float c = lerp(0.19823f, 0.16801f, oma2);
    const float d = lerp(-1.97760f, -1.27393f, oma2);
    const float e = lerp(-4.32054f, -4.85967f, oma2);
    return a / (1.0f + b * pow(x, c)) + d * x + e;
}
float lambdaSheen(float cosTheta, float alphaG)
{
    if (abs(cosTheta) < 0.5f)
        return exp(lambdaSheenNumericHelper(cosTheta, alphaG));
    return exp(2.0f * lambdaSheenNumericHelper(0.5f, alphaG)
               - lambdaSheenNumericHelper(1.0f - cosTheta, alphaG));
}
float vSheen(float NdotL, float NdotV, float sheenRoughness)
{
    const float sr = max(sheenRoughness, 1e-6f);
    const float alphaG = sr * sr;
    return clamp(1.0f / ((1.0f + lambdaSheen(NdotV, alphaG)
                          + lambdaSheen(NdotL, alphaG))
                         * (4.0f * NdotV * NdotL)), 0.0f, 1.0f);
}
float dCharlie(float sheenRoughness, float NdotH)
{
    const float sr = max(sheenRoughness, 1e-6f);
    const float alphaG = sr * sr;
    const float invR = 1.0f / alphaG;
    const float cos2h = NdotH * NdotH;
    const float sin2h = 1.0f - cos2h;
    return (2.0f + invR) * pow(sin2h, invR * 0.5f) / (2.0f * kPi);
}
float3 brdfSpecularSheen(float3 sheenColor, float sheenRoughness,
                         float NdotL, float NdotV, float NdotH)
{
    return sheenColor * dCharlie(sheenRoughness, NdotH)
           * vSheen(NdotL, NdotV, sheenRoughness);
}

// 效果对齐：官方 u_EnvRotation = rotateY(deg/180*pi)，作用于全部 IBL 采样方向
// （getDiffuseLight(n) / getSpecularSample(reflection) / getSheenSample）。
// 官方 GltfSVApp.js rotateY() 是 gl-matrix 列主序矩阵：out[0]=c,
// out[2]=-s, out[8]=s, out[10]=c（s=sin(rad), c=cos(rad)）。
// GLSL/u_EnvRotation 是 mat3，乘向量 v 得：
//   x' = out[0]*x + out[8]*z = c*x + s*z
//   z' = out[2]*x + out[10]*z = -s*x + c*z
// 2026-11-28 勘误：上一轮把列主序当成行主序改成 x'=c*x-s*z（等于 -90°），
// 实测车漆反而更亮青，确认原写法才是官方 +90°。恢复原口径。
float3 rotateEnvDir(float3 d, float ang)
{
    const float c = cos(ang), s = sin(ang);
    return float3(c * d.x + s * d.z, d.y, -s * d.x + c * d.z);
}

float4 shadePbr(bool isFront, float3 normal, float3 worldPos, float2 uv, float diagMode = 0.0f)
{    float3 n = normalize(normal);
    // DIAG 三组自洽收集（无条件执行——所有 mode 同一数值链，codegen 恒定；
    // diag 模式只换 return 选择）：
    //   d1 = (baseColor.r, irr.r, pre.r)
    //   d2 = (fresD.r, color.r*0.2, ambient.r*20)
    //   d3 = (tc.r*20, direct.r*20, g_lightColor.a*0.5)
    float3 d1 = float3(0.0f, 0.0f, 0.0f);
    float3 d2 = float3(0.0f, 0.0f, 0.0f);
    float3 d3 = float3(0.0f, 0.0f, 0.0f);
    // M-EXT0：normal 贴图扰动（g_ccP.z=0 = 无贴图关，兜底纹理零采样分支不进）。
    if (g_ccP.z > 0.0f) {
        // Babylon pbrBlockNormalFinal BUMP 分支：背面 TBN UV 取反
        // （TBNUV = select(-vBumpUV, vBumpUV, frontFacing)）。
        const float2 nuv = uv * g_ccP.w;
        const float2 nuvF = isFront ? nuv : -nuv;
        // 官方口径 1:1（2026-11-28）：裸 Sample 零 mip bias——M-EXT0 时代的
        // +2 bias 是 IBL 未对齐时压 glint 过曝的 hack，PMREM 链对齐后即残留
        // 失真（flake 被拉粗 16 倍纹素 → 大团颗粒 + 分界粗噪点）。
        const float3 texN = g_normalTex.Sample(g_sampler, nuvF).rgb * 2.0f - 1.0f;
        // Babylon glTF loader 缺省 invertNormalMapX=true（CDP 实况：ToyCar/Fabric
        //   均 true）→ tangent-space x 取反；glTF 家族（gsr 参照）保持原样。
        const float3 texNe = (g_iblChainP.x > 0.5f)
            ? float3(-texN.x, texN.y, texN.z) : texN;
        n = perturbNormal(worldPos, n, nuvF, texNe, g_ccP.z);
    }
    // Babylon TWOSIDEDLIGHTING（pbrBlockNormalFinal 非镜像分支原文）：
    //   normalW = select(-normalW, normalW, frontFacing)——doubleSided 材质
    //   背面法线翻向观察者（CPU 侧本批 cull=none 同步落码；非双面批仍
    //   cullBack，背面像素不产生 → 翻转为无害 no-op，两情形口径一致）。
    n = isFront ? n : -n;
    // 官方口径：无 clearcoatNormalTexture 时 getClearcoatNormal() = 几何法线
    // ——flakes 只扰底面，玻璃层保持平滑。混用是散点黑斑（flake 把 lod0 锐利
    // 反射搅进暗 texel）与「玻璃质感出不来」的共同根因（2026-11-28 实锤）。
    // clearCoatNormalW 与 normalW 同走 TWOSIDEDLIGHTING 翻转（官方同块原文）。
    const float3 ccN = normalize(normal) * (isFront ? 1.0f : -1.0f);
    float3 v = normalize(g_cameraPos.xyz - worldPos);
    // Babylon Specular AA（官方三材质 enableSpecularAntiAliasing=true）：
    //   base/清漆各按自己的法线取 AA 因子（pbrBlockGeometryInfo /
    //   pbrBlockClearcoat 原文）。glTF 家族在 iblChainLod 内忽略该增量保形。
    const float2 aaBase = aaRoughnessFactors(n);
    const float2 aaCc = aaRoughnessFactors(ccN);
    float3 l = normalize(g_lightDirW.xyz);          // towards the light (mode-0 convention)
    float3 h = normalize(l + v);
    float NdotL = saturate(dot(n, l));
    float NdotV = max(dot(n, v), 1e-4f);            // avoid V divide blowups at grazing
    float NdotH = saturate(dot(n, h));
    float VdotH = saturate(dot(v, h));

    // M-IBL1：baseColor KHR_texture_transform UV 平铺（ToyCar Fabric [3,3]；
    // g_envP.z=0 的非模型路径保形不缩放）。MR 贴图无 transform，仍用裸 uv。
    const float2 bcUv = (g_envP.z > 0.0f) ? uv * g_envP.z : uv;
    float4 baseTex = g_baseColor.Sample(g_sampler, bcUv);
    float3 baseColor = g_baseColorF.rgb *
        (g_mrF.z >= 0.5f ? baseTex.rgb : srgbToLinear(baseTex.rgb));  // z>=0.5 = 误用 UNORM 直读的对照路径
    float4 mrTex = g_metallicRoughness.Sample(g_sampler, uv);
    float perceptualRoughness = clamp(mrTex.g * g_mrF.y, 0.045f, 1.0f);
    float metallic  = saturate(mrTex.b * g_mrF.x);

    // ---- 2026-11-27 照抄官方 glTF-Sample-Renderer（用户拍板「人家的参数抄」）----
    // 权威 = source/Renderer/shaders/{pbr,brdf,punctual,ibl,material_info,tonemapping}。
    // 关键口径差异（此前自造版的病根）：
    // ① alphaRoughness = perceptual²，D 与 V 统一吃 α（旧版 D 吃 perceptual、
    //    V 吃 perceptual² → D/V 口径错位，高光宽而糊 =「假」）。
    // ② metal/dielectric 双路径 mix(dielectric, metal, metallic)（旧版单路径
    //    F0 插值，非官方口径）。
    // ③ clearcoat 直射瓣 F 不进 BRDF——折进 mix 权重 ccFresnel（NdotV 口径，
    //    非 VdotH）；IBL clearcoat = 整层替换 mix（非加法）。
    // ④ IBL Fresnel = Fdez-Aguera（roughness 相关 k_S + multiple scattering
    //    能量补偿；旧版纯 Karis 一次散射偏暗）。
    // ⑤ tonemap = Khronos PBR Neutral + exposure 1.0（官方默认；旧版裸 sRGB）。
    const float alphaR = perceptualRoughness * perceptualRoughness;

    // F_Schlick(f0, f90=1, VdotH)（官方 fresnel() 同式）
    const float f5 = schlickPow5(VdotH);
    const float3 metalFresnel     = baseColor + (1.0f - baseColor) * f5;
    const float3 dielectricFresnel = float3(0.04f, 0.04f, 0.04f) + 0.96f * f5;

    // 直射光整段按官方口径 NdotL 闸（pbr.frag if (NdotL > 0.)）：背光面零贡献。
    // 不加闸时背光 NdotL=0 且 aCc=ccR²=0 → Vc=0.5/(0+0)=inf → Dc×Vc=0×inf=NaN
    // → direct=NaN → ×lightColor.a(0)=NaN → saturate=精确黑（2026-11-28 实锤，
    // 黑区=球面背光弦月；官方样例纯 IBL 无直射所以没暴露）。
    float3 direct = float3(0.0f, 0.0f, 0.0f);
    float ccW = 0.0f;
    if (NdotL > 0.0f) {
        // BRDF_specularGGX：D·V（F 由调用侧乘）；D/V 都吃 α=perceptual²
        const float D = D_GGX(alphaR, NdotH);
        const float V = V_SmithGGXCorrelated(alphaR, NdotV, NdotL);
        const float3 lSpecular = float3(D * V, D * V, D * V);

        // BRDF_lambertian：c_diff/π；dielectric = mix(diffuse, spec, F)
        const float3 lDiffuse = baseColor * (1.0f / kPi);
        const float3 lDielectric = lerp(lDiffuse, lSpecular, dielectricFresnel);
        const float3 lMetal = metalFresnel * lSpecular;

        direct = lerp(lDielectric, lMetal, metallic);

        // MATERIAL_CLEARCOAT 直射瓣：NdotL·D(αcc)·V(αcc)，αcc=ccR²（官方
        // getPunctualRadianceClearCoat 传 clearcoatRoughness² 进 BRDF_specularGGX）；
        // Fresnel 不进瓣——进 mix 权重 ccFresnel = F_Schlick(0.04, 1, NdotV)。
        if (g_ccP.x > 0.0f) {
            // 官方 getPunctualRadianceClearCoat：瓣内 NdotL/V/H 全用 clearcoatNormal
            const float ccNdotL = saturate(dot(ccN, l));
            const float ccNdotV = max(dot(ccN, v), 1e-4f);
            const float ccNdotH = saturate(dot(ccN, h));
            const float ccR = clamp(g_ccP.y, 0.0f, 1.0f);
            // 2026-11-28 轮廓黑点破案：ccR=0 → aCc=0 → V_SmithGGXCorrelated 的
            // λv/λl 无下限，掠射 ccNdotL<~1e-38 时 λ 下溢 → Vc=0.5/(λ和)=inf →
            // Dc(0守卫)×inf=NaN → direct=NaN → ×lc.a=NaN → saturate 全 0 黑。
            // M-IBL1 ToyCar 车漆 ccRoughness 缺省 0 + clearcoatTexture 遮罩：
            // aCc 下限抬到 9e-4（=0.03²，官方 ClearCoatCarPaint 同款有效粗糙度）
            // ——ccR<0.03 的资产镜面瓣收敛，≥0.03 逐位不变（ClearCoatCarPaint
            // 上一轮对齐基线不破）。此前 1e-4 下限在车漆全车 cc=1 时镜面方向
            // Dc*Vc 爆到 1e7 → 车身蓝白化（缺 clearcoatTexture 遮罩叠加放大）。
            const float aCc = max(ccR * ccR, 9e-4f);
            const float Dc = D_GGX(aCc, ccNdotH);
            const float Vc = V_SmithGGXCorrelated(aCc, ccNdotV, ccNdotL);
            const float ccFres = 0.04f + 0.96f * schlickPow5(ccNdotV);
            // M-IBL1 clearcoatTexture 遮罩（glTF spec：R × clearcoatFactor）。
            // ToyCar 车漆 53% 像素遮罩=0，缺它全车强制清漆 + 镜面爆炸白化。
            const float ccMask = (g_envP.w > 0.5f)
                ? g_ccMask.Sample(g_sampler, uv).r : 1.0f;
            ccW = g_ccP.x * ccMask * ccFres;
            direct = lerp(direct, float3(Dc * Vc, Dc * Vc, Dc * Vc), ccW);
        }
        // M-IBL1：KHR_materials_sheen 直射瓣（官方 pbr.frag：
        // l_sheen = NdotL·BRDF_specularSheen；l_albedoSheenScaling 抑制底色）。
        // ToyCar Fabric sheenColor=[1,0,0] 红，掠射边亮红边的唯一来源。
        if (g_sheenP.x + g_sheenP.y + g_sheenP.z > 0.0f) {
            const float3 sheenColor = g_sheenP.rgb;
            const float sheenRough = g_sheenP.w;
            const float3 lSheen = NdotL *
                brdfSpecularSheen(sheenColor, sheenRough, NdotL, NdotV, NdotH);
            // 官方 albedoSheenScalingLUT 解析近似（无 LUT 贴图时官方 spec 推荐
            // 退化为 1 - max(sheenColor)；掠射随 NdotV 增强 suppression）。
            const float maxSheen = max(g_sheenP.x, max(g_sheenP.y, g_sheenP.z));
            const float sheenScale = 1.0f - maxSheen * (0.5f + 0.5f * schlickPow5(NdotV));
            direct = lSheen + direct * sheenScale;
        }
    }
    // M10.2：g_options.z=1（probe gather 模式）时 ambient 置零——间接光由
    // probe_gather.slang csGatherCompose 补上（Q13-2 真替换，防双重计费）。
    // M-MAT0（拍板 A）：半球天空环境光（非 IBL 路径保形——城市模式 0 不走 pbr，
    // 此分支只影响历史 pbr 基线）。
    const float sceneAmb = saturate(g_lightDir.w);
    const float hemi     = saturate(0.5f + 0.5f * n.y);
    const float ambientScale = (g_options.z > 0.5f) ? 0.0f
                             : (sceneAmb * (0.35f + 0.65f * hemi) + 0.03f);
    float3 ambient  = ambientScale * baseColor;

    // M-IBL0：IBL 环境光项（g_envP.x 闸；off = 分支不进，既有输出保形）。
    // 2026-11-27 照抄官方 pbr.frag IBL 合成段：
    //   f_diffuse = diffuseLight * baseColor
    //   f_metal_brdf_ibl  = getIBLGGXFresnel(baseColor) * prefilteredSample
    //   f_dielectric_brdf = mix(f_diffuse, sample, getIBLGGXFresnel(0.04))
    //   color = mix(dielectric, metal, metallic) → mix(color, ccSample, ccW)
    // getIBLGGXFresnel = Fdez-Aguera：k_S = F0 + (max(1-rough, F0)-F0)(1-NdotV)^5，
    // FssEss = k_S·ab.x + ab.y，加 multiple-scattering 补偿 FmsEms。
    if (g_envP.x > 0.5f)
    {
        const float nv5 = schlickPow5(NdotV);
        const bool officialIbl = (g_tonemapP.z > 0.5f);
        const float envAng = g_tonemapP.w;
        const float ao = g_occlusionTex.Sample(g_sampler, uv).r;
        const float aoStrength = g_emissiveP.a;

        if (officialIbl)
        {
            // ============ 官方 glTF-Sample-Renderer IBL 1:1（mode=0 自动开）============
            // 权威 = ref_pbr_official.frag:150/292 + ref_matinfo_official.glsl:229-230
            //   f0    = mix(0.04, baseColor, metallic)   ← 统一 F0，非双路径 lerp
            //   c_diff= baseColor * (1-metallic)
            //   f_spec= getIBLRadianceGGX  = pre * (kS*ab.x+ab.y)  ← 无 FmsEms
            //   f_diff= getIBLRadianceLambertian = (FmsEms+k_D)*irr
            //   color = emissive + diffuse + specular → + sheen → *(1-ccW)+cc
            // 采样方向全部先经 u_EnvRotation（官方默认 rotateY(+90°)）。
            // Babylon 环境遮蔽双项（babylon.js 原文 2026-11-29，缺省全开：
            //   useRadianceOcclusion=!0 / useHorizonOcclusion=!0）：
            //   seo = saturate((NdotVUnclamped+ambientMono)²−1+ambientMono)，
            //     ambientMono=AO 贴图亮度（AMBIENTINGRAYSCALE 取 r）；ao=1 不压。
            //   eho = square(saturate(1+1.1·dot(reflect(−v,n_bump), geoN)))，
            //     仅 BUMP（有法线贴图）材质；ccN=扰动前几何法线（507 行存）。
            //   官方乘点：colorSpecularEnvironmentReflectance 与
            //     sheenEnvironmentReflectance 各 ×seo×eho
            //     （pbrBlockSheen L162-167 / pbrBlockReflectivity 同段实锤）。
            //   掠射绒布暗 5× 的官方机制（eho 压 bump 掠射反射 + seo 压 AO 区）。
            const float ambMono = lerp(1.0f, ao, aoStrength);
            const float NdotVU = dot(n, v);
            const float seo = saturate((NdotVU + ambMono) * (NdotVU + ambMono)
                                       - 1.0f + ambMono);
            float eho = 1.0f;
            if (g_ccP.z > 0.0f) {
                const float3 reflG = reflect(-v, n);
                const float tEho = saturate(1.0f + 1.1f * dot(reflG, ccN));
                eho = tEho * tEho;
            }
            const float3 f0 = float3(0.04f, 0.04f, 0.04f) * (1.0f - metallic) + baseColor * metallic;
            const float3 cDiff = baseColor * (1.0f - metallic);
            float3 fSpec = float3(0.0f, 0.0f, 0.0f);
            float3 fDiff = float3(0.0f, 0.0f, 0.0f);
            float3 specRefEff = float3(0.0f, 0.0f, 0.0f); // Babylon 链 colorSpecularEnvironmentReflectance（折射用）
            // GGX 预滤波采样（两家族共用；lod = 0.8·log2(dim·(r²+MINV))，官方一致）
            const float3 r = rotateEnvDir(reflect(-v, n), envAng);
            const float3 pre = iblPrefilterDecoded(samplePrefilter(r,
                                iblChainLod(perceptualRoughness, aaBase.y)));
            // Lambertian irradiance：官方 getDiffuseLight(u_EnvRotation * n)
            const float3 irr = g_iblIrradiance.SampleLevel(g_sampler,
                                dirToCubeAtlasUv(rotateEnvDir(n, envAng)), 0.0f).rgb;
            if (g_iblChainP.x > 0.5f) {
                // ============ Babylon 9.38 IBL 整链 1:1（2026-11-29 抄全）============
                // 权威 = pbrBlockReflectivity / Reflectance0 / Reflectance /
                //   FinalLitComponents / pbrBlockClearcoat（babylon_blocks/ 原文提取）。
                // LUT = 官方 correlatedMSBRDF 内嵌 PNG 逐字节（assets/brdf/
                //   babylon_ms_brdf.f32，fromRGBD=rgb/a；u=NdotV，v=rough）。
                //   height-correlated：(F90−F0)·x + F0·y；F90=1（f90Scale=1）。
                //   MS 能量补偿 ec = 1 + R0·(1/y − 1)（getEnergyConservationFactor）。
                const float2 abB = g_babylonLut.SampleLevel(g_sampler,
                                    lutUv256(float2(NdotV, perceptualRoughness)), 0.0f).rg;
                // reflectanceF0 标量（DIELECTRIC_SPECULAR_MODEL_GLTF：mix(0.04·maxF0,1,metallic)）
                const float f0s = lerp(0.04f, 1.0f, metallic);
                // CLEARCOAT_REMAP_F0 = 关（glTF loader configureCoat 显设
                //   remapF0OnInterfaceChange=false，loaders.min.js 原文实锤
                //   2026-11-29）→ R0eff = f0 原值不 remap（此前错误按官方缺省
                //   true 落 remap，介电 0.04 → saturate(−0.013)=0，漆面镜面
                //   被压黑 = hood 0.76 残差根因）。
                float3 R0eff = f0;
                float ccConservation = 1.0f;
                if (g_ccP.x > 0.0f) {
                    // Fresnel 项（pbrBlockClearcoat 原式 fresnelSchlickGGX：
                    //   F0+(F90-F0)·pow5(1-NdotV)——掠射角才趋 1，
                    //   2026-11-29 实锤此前误抄成 pow5(NdotV) 致正对面 conservation≈0）
                    const float fresnelCc =
                        (0.04f + 0.96f * schlickPow5(saturate(1.0f - dot(ccN, v)))) * g_ccP.x;
                    ccConservation = 1.0f - fresnelCc;
                }
                // base 镜面 IBL（pbrBlockReflectance height-correlated + conservation）
                const float3 baseSpecRef = (1.0f - f0s) * abB.x + f0s * abB.y;
                const float3 colSpecRef = (1.0f - R0eff) * abB.x + R0eff * abB.y;
                const float3 ecColored = 1.0f + R0eff * (1.0f / abB.y - 1.0f);
                // MIX_IBL_RADIANCE_WITH_IRRADIANCE（DEFAULT=!0，pbrBlockReflection
                //   出口原文）：environmentRadiance=mix(radiance, irradiance, alphaG)
                //   ——绒布 rough=1 → spec 环境源=irradiance（官方绒布平滑无点状
                //   高光的机制；2026-11-29 三轮实锤）
                const float alphaG = perceptualRoughness * perceptualRoughness + 0.0005f;
                const float3 radMix = lerp(pre, irr, saturate(alphaG));
                // base specular：官方 FinalLitComponents finalRadianceScaled =
                //   envRadiance(mix 后) × colorSpecularEnvironmentReflectance
                //   × coloredEC —— 不乘 ccConservation（它只作用 diffuse/
                //   sheen/refraction），2026-11-29 源码实锤
                fSpec = radMix * colSpecRef * ecColored * seo * eho;
                // 折射用 specRef：官方 finalRefraction×=vec3(1)−vSpecularEnvironment
                //   Reflectance——纯 colSpecRef（无 ec/conservation，同块原文）
                specRefEff = colSpecRef;
                // diffuse IBL（LEGACY_SPECULAR_ENERGY_CONSERVATION DEFAULT=!0 →
                //   FinalLitComponents 的 #ifndef LEGACY spec 扣除块整体跳过；
                //   乘 ccConservation×albedo，2026-11-29 源码实锤。
                //   2026-11-29 晚补：reflectivityBlock LEGACY 分支
                //   surfaceAlbedo = baseColor×(1−dielectricF0·F0col)×(1−metallic)
                //   ——(1−metallic) 此前漏乘 → 金属车身多加 diffuse（官方
                //   metal=1 区域 diffuse=0，颜色全靠绿 F0 金属反射））
                fDiff = irr * baseColor * (1.0f - metallic) * ccConservation;
            } else {
                const float2 ab = g_iblLut.SampleLevel(g_sampler,
                                    lutUv1024(float2(NdotV, perceptualRoughness)), 0.0f).rg;
                const float3 kS = f0 + (max(float3(1.0f - perceptualRoughness), f0) - f0) * nv5;
                const float3 FssEss = kS * ab.x + ab.y;
                const float Ems = 1.0f - (ab.x + ab.y);
                const float3 Favg = f0 + (1.0f - f0) / 21.0f;
                const float3 FmsEms = Ems * FssEss * Favg / (1.0f - Favg * Ems);
                const float3 kD = cDiff * (1.0f - FssEss + FmsEms);
                fSpec = pre * FssEss;
                // Lambertian diffuse：官方 getDiffuseLight(u_EnvRotation * n)
                fDiff = (FmsEms + kD) * irr;
            }
            // KHR_materials_transmission（家族分支 2026-11-29 段二全量抄）：
            //   glTF 家族：diffuse = mix(diffuse, 屏幕背景×baseColor, tf)（保形）
            //   Babylon 家族（pbrBlockSubSurface L272-345 原式）：
            //     refractionOpacity = 1 − transmission；LEGACY_SPECULAR_ENERGY_
            //     CONSERVATION 缺省开 → surfaceAlbedo ×= refractionOpacity
            //     （transmission=1 → 玻璃 diffuse 清零）
            //     finalRefraction = envRefraction(屏幕 refractionSampler)
            //       × refractionTransmittance(=1, 白 tint 薄壁)
            //       × surfaceAlbedo(SS_ALBEDOFORREFRACTIONTINT)
            //       × (1 − specularEnvironmentReflectance)（L343）
            //     refractionSampler 对应物 = ref-T10 两趟绘制的 t10
            //     （hdrSceneColor_ 副本 = 不透明场景+天空，官方同口径）
            float3 finalRefr = float3(0.0f, 0.0f, 0.0f);
            if (g_mrF.w > 0.001f) {
                // Babylon 家族（2026-11-29 晚官方 dbg0 目检实锤）：官方风挡透出
                // 车内座椅 → refractionSampler = 场景副本（透射两趟渲染），
                // 非 env cube（此前 _getRefractionTexture「未设→env 直绑」结论
                // 误读分支）。ref-T10 t10 = hdrSceneColor_ 副本同口径。
                // 组合：finalRefraction = 场景色 × surfaceAlbedo(TINT) × (1−specRef)，
                //   LEGACY 下 specRef = max 分量标量（vSpecularEnvironmentReflectance
                //   = vec3(max(colorSpecularEnvironmentReflectance))，原文）；
                //   diffuse ×= refractionOpacity（LEGACY surfaceAlbedo 清零口径）。
                const float tf = saturate(g_mrF.w);
                // 官方 pbrBlockSubSurface 出口原文（babylon.js 9.38 WGSL 实读）：
                //   finalRefraction = environmentRefraction × refractionTransmittance
                //                   × vLightingIntensity.z × (1 − specEnvRefl)；
                //   SS_ALBEDOFORREFRACTIONTINT 由 glTF loader 打开 → 再乘 surfaceAlbedo；
                //   LEGACY 下 surfaceAlbedo ×= refractionOpacity(=1−tf) → tf=1 时
                //   diffuse 清零（本分支下方 fDiff *= 1−tf 对应）。
                // 【旧结论撤回】2026-11-29 曾据 dbg40「车内座椅条纹」判定折射源 =
                //   场景副本；2026-11-30 复验发现 dbg40 抓到的是 pbrDebug 的兜底
                //   条纹分支（SS_REFRACTION 未定义的材质），该证据无效。
                // 官方折射源实锤（2026-11-30，两次 A/B 定案）：
                //   ① 把 Glass.subSurface.refractionTexture 换成坐标渐变纹理 → 终色
                //      逐像素不变（连 _refractionTexture 直写亦然）；
                //   ② scene.environmentIntensity=0 → 风挡转纯黑。
                //   ⇒ 材质绑定读的 _refractionTexture 为 null（glTF 透射 helper 只把
                //     1024² RTT 挂到 subSurface.refractionTexture，没进材质绑定字段），
                //     PBRBaseMaterial._getRefractionTexture 回落到
                //     scene.environmentTexture（cube）→ 走 SS_REFRACTIONMAP_3D 分支：
                //       refractionCoords = Identity · refract(-V, n, eta)，
                //       eta = vRefractionInfos.y = 1/volumeIndexOfRefraction = 1
                //       （loaders configureTransmission 显设 volumeIndexOfRefraction=1）
                //       ⇒ 方向 = -V（相机→表面），refractionAlphaG=0 → LOD 0，
                //         3D 分支还不套 env 旋转。
                //   此前按屏幕色副本（t10）采样 = 透出车内灰度内饰，正是「风挡偏亮
                //   偏绿」的根因；官方实际只透出环境（本 studio env 该方向近黑）。
                // 折射 LOD（babylon.js 9.38 原文）：refractionAlphaG =
                //   mix(alphaG, 0, clamp(ior*3-2,0,1))，其中 ior 取
                //   vRefractionMicrosurfaceInfos.w = 1/indexOfRefraction = 1/1.5
                //   → clamp(0.667*3-2) = 0 ⇒ refractionAlphaG = **alphaG 原值**
                //   （含 Specular AA 增量）→ lod ≈ log2(256·alphaG)·0.8 ≈ 5。
                //   此前写死 lod0（锐利采样）→ 风挡取到 env 的暗区、偏绿缺暖色带。
                // 折射源 = 场景色副本 t10（薄壁同位置采样）——视觉上必须"透出内饰"，
                //   否则风挡是一块死板（env 采样在视觉验收里被判为不透明，2026-11-30）。
                //   官方坐标实读：refractionMatrix 等价 coords=(1−u,1−v) × RTT 上下翻转，
                //   两者抵消 ⇒ 屏幕 UV；我方 t10 同为低端原点、无额外翻转。
                const float4 clipT = mul(g_mvp, float4(worldPos, 1.0f));
                const float2 ndcT = clipT.xy / clipT.w;
                const float2 sUVT = float2(ndcT.x * 0.5f + 0.5f, 0.5f - ndcT.y * 0.5f);
                // transmissionBg_ 副本存的是**已 gamma 编码的显示值**（实测：该像素副本
                //   线性读数 0.317，而场景线性只有 0.080 = 0.317^2.2）。当线性用会亮 4×
                //   且饱和色被放大（前窗泛绿的直接原因），此处先解码回线性。
                const float3 envRefr = srgbToLinear(
                    g_transmissionBg.SampleLevel(g_sampler, sUVT, 0.0f).rgb);
                const float specRefScalar = max(specRefEff.r,
                                                max(specRefEff.g, specRefEff.b));
                finalRefr = envRefr * baseColor * (1.0f - specRefScalar) * tf;
                fDiff *= (1.0f - tf);
            }

            // clearcoat IBL = getIBLRadianceGGX(ccN,v,ccR,F0=0.04) × factor ← 官方乘 LUT 权重
            float3 fCc = float3(0.0f, 0.0f, 0.0f);
            float ccFactorEff = 0.0f;
            if (g_ccP.x > 0.0f) {
                const float ccR = clamp(g_ccP.y, 0.0f, 1.0f);
                const float3 rC = rotateEnvDir(reflect(-v, ccN), envAng);
                // 恢复官方 zflip（r32 的 yflip 让车顶过冲 1.53、door 退化 0.88）
                const float3 preC = iblPrefilterDecoded(samplePrefilter(rC,
                                    iblChainLod(ccR, aaCc.y)));
                const float ccMaskI = (g_envP.w > 0.5f)
                    ? g_ccMask.Sample(g_sampler, uv).r : 1.0f;
                ccFactorEff = g_ccP.x * ccMaskI;
                if (g_iblChainP.x > 0.5f) {
                    // Babylon：2 参 height-correlated mix(x,y,F0)，F0=0.04（ior1.5）
                    const float2 abC = g_babylonLut.SampleLevel(g_sampler,
                                        lutUv256(float2(NdotV, ccR)), 0.0f).rg;
                    const float3 ccRef = lerp(abC.xxx, abC.yyy, 0.04f);
                    // MS 能量补偿：FinalLitComponents finalClearCoatScaled ×=
                    //   clearcoatOut.energyConservationFactorClearCoat =
                    //   getEnergyConservationFactor(0.04, ccBrdf)（原文）
                    const float ecCc = 1.0f + 0.04f * (1.0f / abC.y - 1.0f);
                    // 官方 clearcoat：clearCoatEnvironmentReflectance ×= clearCoatEho
                    // pbrBlockClearcoat.js:216 原文（源码逐行核对 2026-11-29）：
                    //   environmentHorizonOcclusion(-viewDirectionW,
                    //     clearCoatNormalW, geometricNormalW)
                    // 函数体 pbrIBLFunctions.glsl:24：
                    //   reflection = reflect(view, normal);
                    //   temp = saturate(1 + 1.1*dot(reflection, geometricNormal));
                    float ehoCc = 1.0f;
                    {
                        const float3 reflC = reflect(-v, ccN);
                        const float tCc = saturate(1.0f + 1.1f * dot(reflC, n));
                        ehoCc = tCc * tCc;
                    }
                    fCc = preC * ccRef * ccFactorEff * ecCc * ehoCc;
                } else {
                    const float2 abC = g_iblLut.SampleLevel(g_sampler,
                                        float2(NdotV, ccR), 0.0f).rg;
                    const float3 F0c = float3(0.04f, 0.04f, 0.04f); // 官方 clearcoatF0(ior1.5)
                    const float3 kSc = F0c + (max(float3(1.0f - ccR), F0c) - F0c) * nv5;
                    const float3 FssEssC = kSc * abC.x + abC.y;
                    fCc = preC * FssEssC * ccFactorEff;
                }
            }

            // sheen IBL（家族分支 2026-11-29）：
            //   glTF 家族：独立 Charlie PMREM（_ref_ibl_filtering 口径，保形）
            //   Babylon 家族：sheenEnv = 同一个 GGX prefiltered env @ iblChainLod(sr)
            //     × sheenColor × LUT.b（pbrBlockSheen.js L140-174 实锤：
            //     sampleReflectionTexture(sheenAlphaG) 同 reflectionSampler，
            //     sheenEnvironmentReflectance = sheenColor × environmentBrdf.b；
            //     Babylon 无独立 Charlie PMREM）。sr=0.5 → lod≈4.8/8 近全平均
            //     = 官方绒布均匀深红的来源。
            float3 fSheen = float3(0.0f, 0.0f, 0.0f);
            float sheenScale = 1.0f;
            if (g_sheenP.x + g_sheenP.y + g_sheenP.z > 0.0f) {
                const float sheenRough = clamp(g_sheenP.w, 0.0f, 1.0f);
                const float3 rS = rotateEnvDir(reflect(-v, n), envAng);
                float3 sheenEnv;
                if (g_iblChainP.x > 0.5f) {
                    sheenEnv = iblPrefilterDecoded(samplePrefilter(rS,
                        iblChainLod(sheenRough, aaBase.y)));
                } else {
                    sheenEnv = g_charlieAtlas.SampleLevel(g_sampler,
                        dirToCubeAtlasUv(rS), sheenRough * 4.0f).rgb;
                }
                if (g_iblChainP.x > 0.5f) {
                    // Babylon pbrBlockSheen 原式（2026-11-30 CDP 读官方材质实况复核）：
                    //   official live: Fabric sheen = {color:[1,0,0], roughness:0.5,
                    //     intensity:1, albedoScaling:true}  ← albedoScaling 为 true
                    //   ⇒ SHEEN_ALBEDOSCALING 已定义，`sheenIntensity*=(1−reflectance)`
                    //     整段不执行 → sheenIntensity 恒 1（此前按 0.96 落码是误读
                    //     该 flag 缺省 false 导致的）。
                    //   ⇒ sheenEnvironmentReflectance = sheenColor × lut.b × seo × eho
                    //   ⇒ sheenAlbedoScaling = 1 − sheenIntensity·max3(sheenColor)·lut.b
                    //     在 FinalLitComponents 只乘 surfaceAlbedo(diffuse) 与
                    //     finalSpecularScaled；不乘 sheen 自身 / 折射 / 清漆。
                    const float brdfC = g_babylonLut.SampleLevel(g_sampler,
                        lutUv256(float2(NdotV, sheenRough)), 0.0f).b;
                    const float sheenIntensity = 1.0f;   // albedoScaling on → 无 (1−reflectance)
                    fSheen = sheenEnv * g_sheenP.rgb * sheenIntensity * brdfC * seo * eho;
                    const float maxSheenC = max(max(g_sheenP.x, g_sheenP.y), g_sheenP.z);
                    sheenScale = 1.0f - sheenIntensity * maxSheenC * brdfC;
                } else {
                    const float brdfC = g_babylonLut.SampleLevel(g_sampler,
                        lutUv256(float2(NdotV, sheenRough)), 0.0f).b;
                    fSheen = sheenEnv * g_sheenP.rgb * brdfC;
                    // 官方 pbr.frag:390 IBL 路径 albedoSheenScaling（glTF 家族保形）：
                    //   albedoSheenScaling = 1 - max3(sheenColor) × albedoSheenScalingLUT(
                    //   NdotV, sheenRoughness)——material_info.glsl:454 采样
                    //   u_SheenELUT（lut_sheen_E.png，我们灌在 brdfLut_.a，VENDOR.md）。
                    //   此前注释「只在 punctual 灯循环压暗」是误读：pbr.frag:563-564 是
                    //   灯循环内的第二次独立应用（min(NdotV 版, NdotL 版)）；
                    //   IBL 纯场景下 390 行照样生效。绒布白灰 fSpec（F0=0.04 软箱
                    //   反射 ~0.10 线性）未被压制 = 发粉根因（分量探针实锤：
                    //   fDiff(0.012 红)+fSpec(0.10 灰)+fSheen(0.145 红)→粉）。
                    // LUT 缺文件时 .a=1.0 → sheenScale=1-max(sheenP.rgb)，退化安全。
                    const float sheenE = g_iblLut.SampleLevel(g_sampler,
                        float2(NdotV, sheenRough), 0.0f).a;
                    sheenScale = 1.0f - max(max(g_sheenP.x, g_sheenP.y), g_sheenP.z) * sheenE;
                }
            }

            // AO 逐项作用（官方 pbr.frag:178-183，只作用间接项）
            fDiff  = lerp(fDiff,  fDiff  * ao, aoStrength);
            // Babylon 家族：AO **只**乘 finalIrradiance（diffuse）。specular 的遮蔽
            //   已由 seo（environmentRadianceOcclusion，内含 AO）承担，sheen/clearcoat
            //   同样只乘 seo/eho —— 再乘一次 ao 就是双重遮蔽（2026-11-30 实测：
            //   chrome 逐区比值 0.81/0.80/0.96/0.97 与 AO 0.786/0.794/0.939/0.976
            //   逐一对应，去掉后收敛到 1.0）。glTF 家族保持原口径（历史 bytes 保形）。
            if (g_iblChainP.x < 0.5f) {
                fSpec  = lerp(fSpec,  fSpec  * ao, aoStrength);
                fSheen = lerp(fSheen, fSheen * ao, aoStrength);
                fCc    = lerp(fCc,    fCc    * ao, aoStrength);
            }
            // layer blending（官方 pbr.frag:292-294；emissive 在 IBL 块外加）
            float3 color;
            if (g_iblChainP.x > 0.5f) {
                // Babylon finalColorComposition：finalIrradiance + finalRefraction
                //   + finalRadianceScaled + finalClearCoatRadianceScaled（base 已含
                //   ccConservation，不再乘 (1−ccFres·ccW)——原文实锤）
                //   sheenAlbedoScaling 只乘 base 的 diffuse 与 base spec（FinalLit
                //   Components 原文），折射/清漆不受它影响——照抄该乘点。
                color = (fDiff + fSpec) * sheenScale + finalRefr + fCc;
                color = fSheen + color;
            } else {
                color = fDiff + fSpec;
                color = fSheen + color * sheenScale;
                const float ccFres = 0.04f + 0.96f * schlickPow5(saturate(dot(ccN, v)));
                color = color * (1.0f - ccFactorEff * ccFres) + fCc;
            }
            ambient = color * saturate(g_envP.y);
        }
        else
        {
        // ============ legacy 合成（逐字节保留，默认 ACES 路径不受影响）============
        const float3 r = reflect(-v, n);
        const float mipF = perceptualRoughness * 4.0f;
        const float2 ab = g_iblLut.SampleLevel(g_sampler,
                            float2(NdotV, perceptualRoughness), 0.0f).rg;
        const float3 pre = g_iblPrefilter.SampleLevel(g_sampler,
                            dirToCubeAtlasUv(r), mipF).rgb;
        const float Ems = 1.0f - (ab.x + ab.y);

        const float3 FavgM = baseColor + (1.0f - baseColor) / 21.0f;
        const float3 FssEssM = (baseColor + (max(1.0f - perceptualRoughness, baseColor) - baseColor) * nv5) * ab.x + ab.y;
        const float3 fresM = FssEssM + Ems * FssEssM * FavgM / (1.0f - FavgM * Ems);

        const float3 FavgD = float3(0.04f + 0.96f / 21.0f, 0.04f + 0.96f / 21.0f, 0.04f + 0.96f / 21.0f);
        const float3 FssEssD = (float3(0.04f, 0.04f, 0.04f) + (max(1.0f - perceptualRoughness, 0.04f) - 0.04f) * nv5) * ab.x + ab.y;
        const float3 fresD = FssEssD + Ems * FssEssD * FavgD / (1.0f - FavgD * Ems);

        const float4 irr4 = g_iblIrradiance.SampleLevel(g_sampler,
                            dirToCubeAtlasUv(n), 0.0f);
        const float3 irr = irr4.rgb;
        float3 fDiffuse = irr * baseColor;
        if (g_mrF.w > 0.001f) {
            const float4 clipT = mul(g_mvp, float4(worldPos, 1.0f));
            const float2 ndcT = clipT.xy / clipT.w;
            const float2 sUV = float2(ndcT.x * 0.5f + 0.5f, 0.5f - ndcT.y * 0.5f);
            const float3 bg = g_transmissionBg.SampleLevel(g_sampler, sUV, 0.0f).rgb;
            fDiffuse = bg * baseColor * saturate(g_mrF.w);
        }
        const float3 fMetal = fresM * pre;
        float3 color = lerp(lerp(fDiffuse, pre, fresD), fMetal, metallic);

        if (g_ccP.x > 0.0f) {
            const float ccR = clamp(g_ccP.y, 0.0f, 1.0f);
            const float3 rC = reflect(-v, ccN);
            const float3 preC = g_iblPrefilter.SampleLevel(g_sampler,
                                dirToCubeAtlasUv(rC), ccR * 4.0f).rgb;
            const float ccNdotVg = saturate(dot(ccN, v));
            const float ccFresI = 0.04f + 0.96f * schlickPow5(ccNdotVg);
            const float ccMaskI = (g_envP.w > 0.5f)
                ? g_ccMask.Sample(g_sampler, uv).r : 1.0f;
            const float ccW = g_ccP.x * ccMaskI * ccFresI;
            color = lerp(color, preC, ccW);
        }
        if (g_sheenP.x + g_sheenP.y + g_sheenP.z > 0.0f) {
            const float3 sheenColor = g_sheenP.rgb;
            const float sheenRough = clamp(g_sheenP.w, 0.0f, 1.0f);
            const float srLod = sheenRough * 5.0f;  // legacy 基线逐字节保形；official 分支用 ×4
            const float3 sheenEnv = g_charlieAtlas.SampleLevel(g_sampler,
                dirToCubeAtlasUv(reflect(-v, n)), srLod).rgb;
            const float charlieBrdf = g_iblLut.SampleLevel(g_sampler,
                float2(NdotV, sheenRough), 0.0f).b;
            const float3 fSheen = sheenEnv * sheenColor * charlieBrdf;
            const float maxSheen = max(g_sheenP.x, max(g_sheenP.y, g_sheenP.z));
            const float sheenScale = 1.0f - maxSheen * (0.5f + 0.5f * schlickPow5(NdotV));
            color = fSheen + color * sheenScale;
        }
        color = lerp(color, color * ao, aoStrength);
        ambient = color * saturate(g_envP.y);
        d1 = float3(baseColor.r, irr.r, pre.r);
        }
    }
    // 效果对齐 P0-4：emissive = emissiveFactor × emissiveTexture.rgb，官方
    // pbr.frag 在层合成最后加（不受 AO / sheenScaling / clearcoat 影响）。
    // ToyCar mat0 emissiveTexture=1 + factor=[1,1,1]（车灯），此前完全缺失。
    // 2026-11-30 实锤：官方 emissiveTexture 的 gammaSpace=false（dump_mat 贴图表），
    // Babylon pbrBlockEmissive 的 GAMMAEMISSIVE 分支不定义 → 纹素**按线性直用**。
    // 此前无条件 srgbToLinear 解码 → 车灯/发光区系统性压暗（车头 0.85 的贡献项之一）。
    const float3 emissiveTex = g_emissiveTex.Sample(g_sampler, uv).rgb;
    const float3 fEmissive = g_emissiveP.rgb * emissiveTex;
    ambient += fEmissive;

    float alpha = g_baseColorF.a * baseTex.a;
    // 输出端：官方 toneMap()（GltfSVApp.js:3455 tonemappingShader）：
    //   color *= u_Exposure（默认 1）→ [可选 ACES] → linearTosRGB(pow 1/2.2)。
    // 2026-11-28 review 实锤：官方 bundle 默认 toneMap=NONE（枚举无 LINEAR 成员，
    // UI 初值 "None"），ACES 是用户显式选择项。此前引擎无条件 ACES Hill 是
    // 整图偏暗/高光染色的根因。P0-1 改为可选：mode 0=NONE（官方默认），
    // 1=ACES_HILL（旧行为保形），2=NARKOWICZ。默认由 CPU 传 0。
    // slang mat3x3 行主序构造 = GLSL mat3 列主序的转置，矩阵已换算。
    const int toneMapMode = int(g_tonemapP.x + 0.5f);
    float exposure = g_tonemapP.y > 0.0f ? g_tonemapP.y : 1.0f;
    float3 tc = (direct * (g_lightColor.rgb * g_lightColor.a) + ambient);
    tc *= exposure;   // 官方 tonemap() 第一步 color *= u_Exposure（缺省 1）
    // 2026-11-29 实锤收口：官方 ImageProcessing 类缺省 _toneMappingEnabled=false
    //   / exposure=1 / contrast=1 → sample viewer harness 从未调用 setupImage
    //   Processing → 官方输出 = 纯 gamma，无任何 ×0.8/exp 曲线/contrast。
    //   此前的硬编码三连探针已删（混合符号偏差根因：中点下压暗上提亮）。
    if (toneMapMode == 1) {
        // ACESInputMat（RRT_SAT 前的线性→AP1 空间变换）
        tc = mul(
            float3x3( 0.59719,  0.35458,  0.04823,
                    0.07600,  0.90834,  0.01566,
                    0.02840,  0.13383,  0.83777),
            tc);
        // RRTAndODTFit
        float3 a = tc * (tc + 0.0245786) - 0.000090537;
        float3 b = tc * (0.983729 * tc + 0.4329510) + 0.238081;
        tc = a / b;
        // ACESOutputMat（ODT_SAT → sRGB D65）
        tc = mul(
            float3x3( 1.60475, -0.53108, -0.07367,
                   -0.10208,  1.10813, -0.00605,
                   -0.00327, -0.07276,  1.07602),
            tc);
    } else if (toneMapMode == 2) {
        // ACES Narkowicz（官方 tonemapping.glsl toneMapACES_Narkowicz）
        const float A = 2.51f, B = 0.03f, C = 2.43f, D = 0.59f, E = 0.14f;
        tc = saturate((tc * (A * tc + B)) / (tc * (C * tc + D) + E));
    }
    tc = clamp(tc, 0.0f, 1.0f);
    if (diagMode > 3.5f) {
        const float lodSweep = saturate(uv.x) * 5.0f;
        const float3 pre = g_iblPrefilter.SampleLevel(g_sampler,
                            diagCubeAtlasUv(normalize(normal)), lodSweep).rgb;
        return float4(pre / (1.0f + pre), 1.0f);
    }
    if (diagMode > 2.5f) return float4(d3, alpha);
    if (diagMode > 1.5f) return float4(d2, alpha);
    if (diagMode > 0.5f) return float4(d1, alpha);
    float3 encoded = pow(saturate(tc), 1.0f / 2.2f);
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
    if (mode == 5u) return shadePbr(input.isFront, input.normal, input.worldPos, input.uv);
    // DIAG：mode 7/8/9 = shadePbr 诊断通道组 d1/d2/d3（同一次编译，codegen 恒定）
    if (mode == 7u) return shadePbr(input.isFront, input.normal, input.worldPos, input.uv, 1.0f);
    if (mode == 8u) return shadePbr(input.isFront, input.normal, input.worldPos, input.uv, 2.0f);
    if (mode == 9u) return shadePbr(input.isFront, input.normal, input.worldPos, input.uv, 3.0f);
    // diag4（2026-11-28）：GGX atlas lod 扫描——uv.x 0..1 → lod 0..5，法线方向
    // 采样，Reinhard 压 HDR。一次渲染看全 mip 链块结构（块状伪影定位）。
    if (mode == 10u) return shadePbr(input.isFront, input.normal, input.worldPos, input.uv, 4.0f);
    // diag5（2026-11-28）：ambient 线性直读（Reinhard 可逆还原，量化引擎 vs 官方数学）
    if (mode == 11u) return shadePbr(input.isFront, input.normal, input.worldPos, input.uv, 5.0f);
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
    const uint base = instanceId * 7u;   // M-E1b.3：t5 扩到 7 个 float4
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
    const uint base = instanceId * 7u;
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
    const uint base = instanceId * 7u;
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
