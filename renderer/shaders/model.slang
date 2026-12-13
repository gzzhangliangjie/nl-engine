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
                             // w = 保留（未消费；原折射 ior 已无读者）。192→208B 尾部扩槽。
    float4   g_specularP;    // M-EXT0：KHR_materials_specular（208→224B 尾部扩槽）。
                             // rgb = specularColorFactor（缺省 1，改写 dielectric F0），
                             // w = specularFactor（缺省 1，specularWeight 乘子）。
                             // 贴图逐像素乘子在 shader 侧采样（无贴图白兜底恒等）。
};

// ============================================================================
// M-RF5 第三刀：逐 prim 材质表 + bindless 贴图（方案 A 全做，2026-12-04 拍板）
// ----------------------------------------------------------------------------
// 逐 prim 材质参数从 b1 抄进 SSBO，8 张逐 prim 贴图改走 bindless 句柄表。
// 未来加 anisotropy/iridescence 等新扩展 = struct 加字段 + CPU extract 一处 +
// 消费点读 struct；b1 布局 / 9 个 shader 短声明 / binding layout / shutdown
// 永久冻结。b1 前 5 槽冗余保留喂 material/direct/ssr 短声明（§10.4）。
// 布局与 CPU 侧 scene.hpp::ModelMaterial 同构（192B，10×float4 + 8×uint 句柄）。
// materialId 走 b1 g_iblChainP.w（per-prim 每批写 primIdx；skin 恒 0）。
// ----------------------------------------------------------------------------
// per-entry 纪律：只有 psMain 的 shadePbr 调用图引用本表 + ResourceDescriptorHeap；
// psCluster/psCull 走 shade()（mode 0-4）不引用 → 死剥离后其 pipeline 无 bindless
// binding（与 t14/t15 先例同款，无需给 cull layout 绑 bindless）。
// ============================================================================
struct ModelMaterial
{
    float4 baseColorFactor;  // 原 b1 g_baseColorF（rgb factor / a alpha）
    float4 mrFactor;         // x metallic / y roughness / z 未用 / w transmission
    float4 ccP;              // 原 b1 g_ccP（x clearcoat / y ccRough / z normalScale / w normalUVScale）
    float4 sheenP;           // 原 b1 g_sheenP（rgb sheenColor / w sheenRoughness）
    float4 emissiveP;        // 原 b1 g_emissiveP（rgb emissive / a occlStrength）
    float4 specularP;        // 原 b1 g_specularP（rgb specColor / w specFactor）
    float4 envP;             // z baseColorUVScale / w ccTexEnable（x/y 全局仍读 b1）
    float4 toonP2;           // w = primShadingMode（x/y/z 全局仍读 b1）
    float4 gbbFactor;        // y/z lodScale/maxLod（x 家族全局仍读 b1）
    // M-EXT1：原 reserved 尾部扩槽启用。x=anisotropyStrength / y=anisotropyRotation /
    // z=thicknessFactor / w=attenuationDistance（KHR_materials_volume）
    float4 anisoP;
    // M-EXT1 新增尾部扩槽：rgb=attenuationColor / w=emissiveStrength
    float4 attenP;
    // M-EXT1 #9：x=iridescenceFactor / y=iridescenceIor / z=thickMin / w=thickMax
    //（KHR_materials_iridescence，spec 缺省 factor=0 = 关）
    float4 iridP;
    // M-EXT1 #7：x=materialIor（KHR_materials_ior，官方链介质 F0 注入；y/z/w 未用）
    float4 iorP;
    uint texBaseColor;
    uint texMR;
    uint texNormal;
    uint texOccl;
    uint texEmissive;
    uint texCc;
    uint texSpec;
    uint texSpecColor;
    // M-EXT1：anisotropyTexture（RG 方向 / B strength）与 volume.thicknessTexture（G 厚度）
    uint texAniso;
    uint texThickness;
    // M-EXT1 #9：iridescenceTexture（R=factor）与 iridescenceThicknessTexture（G=厚度）
    uint texIrid;
    uint texIridThick;
    // A6：clearcoatNormalTexture（KHR_materials_clearcoat 规范字段）
    uint texCcNormal;
    // #11：各贴图 texCoord 选 UV 集（glTF textureInfo.texCoord，缺省 0=uv0）。
    // 每张贴图 1bit：0=TEXCOORD_0(uv0)，1=TEXCOORD_1(uv1)。位序见 pbr_shade.slangh
    // 的 UVBIT_* 常量。未用位恒 0 → 旧资产所有贴图仍走 uv0（逐字节保形）。
    uint texCoordBits;   // 原 pad0
    uint pad1;
    uint pad2;
    // A21（2026-12-12）：volumeModelScale（xyz = 烘顶点前节点世界矩阵列长，
    // 官方 getVolumeTransmissionRay modelScale 口径；w 备用恒 0）。
    float4 volP;
    // 14×float4(224B)+16×uint(64B)=288B（CPU 同构）
};

StructuredBuffer<ModelMaterial> g_modelMaterials : register(t16);

// materialId → 材质条目。b1 g_iblChainP.w 每批写 primIdx；skin 恒 0。
ModelMaterial getModelMaterial()
{
    uint mid = uint(g_iblChainP.w + 0.5f);
    return g_modelMaterials[mid];
}

// bindless 贴图句柄 → Texture2D。必须先显式转型（ResourceDescriptorHeap[h]
// 返回 UntypedResourceHandle，直接 .Sample 编译失败——PS 探针实锤）。
Texture2D<float4> getModelTex(uint handle) { return ResourceDescriptorHeap[handle]; }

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
// M-EXT0：KHR_materials_specular 两张贴图（psMain shadePbr 专属；t14/t15 在
// psScene 无声明——跨入口 dead-strip 互不见面，t1/t5/t8/t9 先例同款）。
// specularTexture.a = specularWeight 乘子；specularColorTexture.rgb = F0 改写。
Texture2D<float4> g_specTex      : register(t14);
Texture2D<float4> g_specColorTex : register(t15);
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
    float2 uv       : TEXCOORD;     // TEXCOORD_0
    float2 uv1      : TEXCOORD1;   // #11：TEXCOORD_1（glTF 第二套 UV，MultiUVTest logo）
};

struct VSOutput
{
    float4 position : SV_Position;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;    // uv0
    float2 uv1      : TEXCOORD1;   // #11：第二套 UV（slot 1）
    float3 worldPos : WORLDPOS;   // pbr-direct: world-space position (view vector V)
};

VSOutput vsMain(VSInput input)
{
    VSOutput output;
    output.position = mul(g_mvp, float4(input.position, 1.0f));
    output.normal   = mul((float3x3)g_model, input.normal);
    output.uv       = input.uv;
    output.uv1      = input.uv1;
    output.worldPos = mul(g_model, float4(input.position, 1.0f)).xyz;
    return output;
}

// M1.3: cluster scene adds one per-vertex attribute (baked cluster color).
struct VSInputCluster
{
    float3 position : POSITION;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;
    float2 uv1      : TEXCOORD1;  // #11：第二套 UV（cluster 路径同样透传，保布局一致）
    float3 clusterColor : CLUSTERCOLOR;
};

struct VSOutputCluster
{
    float4 position : SV_Position;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;
    float2 uv1      : TEXCOORD1;  // #11
    float3 clusterColor : CLUSTERCOLOR;
};

VSOutputCluster vsCluster(VSInputCluster input)
{
    VSOutputCluster output;
    output.position = mul(g_mvp, float4(input.position, 1.0f));
    output.normal   = mul((float3x3)g_model, input.normal);
    output.uv       = input.uv;
    output.uv1      = input.uv1;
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
    float2 uv       : TEXCOORD;   // uv0
    float2 uv1      : TEXCOORD1;  // #11：第二套 UV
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
    float2 uv1      : TEXCOORD1;  // #11
    float3 clusterColor : CLUSTERCOLOR;
    uint   triId    : SV_PrimitiveID;
};

// Deterministic integer hash (pcg-style, no float randomness): the same triangle
// always maps to the same color, so screenshot baselines are reproducible.
#include "pbr_shade.slangh"  // M-RF3：triIdColor/srgbToLinear/BRDF/IBL/sheen/shadePbr/shadeToon/shade 下沉（方案 A，纯搬移）
#include "colorspace.slangh"  // M-CS1：色彩空间单源函数库（csSrgbToLinear/csLinearToSrgb 等）
float4 psMain(PSInput input) : SV_Target
{
    uint mode = uint(g_options.x);
    // M-ASG1 §1：逐 prim 着色模式覆盖（b1 toonP2.w，CPU 按 prim 批次写入；
    // 0 = 跟随全局——Scene::draw 每帧覆写，per-prim lightConstants 各写各的）。
    if (g_toonP2.w > 0.5f) mode = uint(g_toonP2.w + 0.5f);
    // M-CS1（Q5=A）：K1 标定卡 albedo 直出——常量 50% 灰（128/255）经「精确
    // 解码 → 精确编码」单次往返（colorspace.slangh 单源）。期望像素 128±1；
    // 漏解 ≈187、多解 ≈58——expectPixel 三档判据。v1 = 常量锚（贴图 fixture
    // 版随 M-CS2 补）；双后端 bytes 稳定（纯常量运算无采样）。
    if (mode == 11u) {
        // M-CS3：线性直写（rtTarget_ 已线性；出口 psRtPresent 编码一次还原
        // 128±1——K1 不变量保持，语义从「往返包装」变为「albedo 线性值直写」）。
        const float3 srgb = float3(0.50196078f, 0.50196078f, 0.50196078f);
        return float4(csSrgbToLinear(srgb), 1.0f);
    }
    // pbr-direct: mode 5 lives only on this entry (normal .glb / skin scenes);
    // see the binding-scope note at the top of this file.
    if (mode == 5u) return shadePbr(input.isFront, input.normal, input.worldPos, input.uv, input.uv1);
    // DIAG：mode 7 = d1；mode 8/9 = d2/d3（已停用，输出黑）
    if (mode == 7u) return shadePbr(input.isFront, input.normal, input.worldPos, input.uv, input.uv1, 1.0f);
    if (mode == 8u) return shadePbr(input.isFront, input.normal, input.worldPos, input.uv, input.uv1, 2.0f);
    if (mode == 9u) return shadePbr(input.isFront, input.normal, input.worldPos, input.uv, input.uv1, 3.0f);
    // diag4（2026-11-28）：GGX atlas lod 扫描——uv.x 0..1 → lod 0..5，法线方向
    // 采样，Reinhard 压 HDR。一次渲染看全 mip 链块结构（块状伪影定位）。
    if (mode == 10u) return shadePbr(input.isFront, input.normal, input.worldPos, input.uv, input.uv1, 4.0f);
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
//   g_vertexPool   : all cluster vertices, flattened (10 floats each: pos/normal/uv0/uv1)  // #11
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
    const uint b  = gv * 10u;                       // #11：10 float / 顶点（pos/normal/uv0/uv1）
    const float3 pos = float3(g_vertexPool[b + 0u], g_vertexPool[b + 1u], g_vertexPool[b + 2u]);
    const float3 nrm = float3(g_vertexPool[b + 3u], g_vertexPool[b + 4u], g_vertexPool[b + 5u]);
    const float2 uv  = float2(g_vertexPool[b + 6u], g_vertexPool[b + 7u]);
    // #11：b+8/b+9 是 uv1，vsCull 不消费（剔除只读 pos/normal/uv），仅 stride 计入。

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

#include "scene_shade.slangh"  // M-RF3：perturbNormal/shadeToonScene/LTC/shadeScenePBR 下沉（纯搬移）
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
