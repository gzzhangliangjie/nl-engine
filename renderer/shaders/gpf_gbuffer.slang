// ported from vi3itor/GameplayFootball data/media/shaders/simple.frag (Apache-2.0)
// ported from vi3itor/GameplayFootball data/media/shaders/simple.vert (Apache-2.0)
// GPF-RENDER M1：GPF deferred 链 GBuffer pass（simple 几何入口对）。ps = simple.frag
// 逐字语义转录（albedo/spec/normal/illumination 三 RT 输出、materialbools/
// materialparams 分支、bump 切线混合、base.a<0.12 discard）；vs = 复用 model.slang
// vsScene 的顶点装配模式（VSOutputScene 的 t5 逐实例世界矩阵口径，语义复制非
// #include——model.slang 含全部场景入口，include 会拉进整个编译单元，sky_bg
// 「独立文件 = 冻结基线零扰动」先例同款纪律）。
//
// 上游 simple.vert/frag 的 uniform → 本文件资源映射（§2.7 单一 BindingSet）：
//   modelMatrix/viewMatrix/projectionMatrix → t5 实例缓冲 7×float4（列主序 4 列）
//     + b0 g_mvp（viewProj，与 model.slang SceneConstants b0 同槽同资源）
//   map_albedo        → t0（batch.tex，引擎 baseColor）
//   map_specular      → t1（batch.texMR——引擎 MR 图 ≠ GPF specular 灰度图，见 TODO）
//   map_normal        → t2（batch.texNormal）
//   map_illumination  → t4（batch.texEmissive——引擎 emissive RGBA ≠ GPF illumination
//                        单通道，见 TODO；t3 occl 不消费，布局不声明）
//   materialbools/materialparams → M1.5 已真接线：
//     materialbools.x = 材质带 normalTexture（= ASE MAP_BUMP，驱动 bump 分支）
//     materialbools.y = 恒 0（引擎无 specular 灰度图通道；上游 fullbody.ase 也没有）
//     materialbools.z = 材质带 emissive 贴图（上游 map_illumination 近似）
//     materialparams  = glTF material.extras 烘培的三元组（实例 t5[7].xyz）；
//                       t5[7].w=0 时回退 M1 的 PBR 近似（旧资产零变化）
//   上游 tangent/bitangent 顶点属性 → M1.5 拍板改用像素导数共切线框架
//   （gpfPerturbNormal，与 model.slang:648 同式），零顶点格式变更。
//
// 上游输出 stdout0..2 → SVTarget0..2：
//   SVTarget0 = albedo.rgb + spec.a；SVTarget1 = normal.xyz + shininess.a；
//   SVTarget2 = (0,0,0,illumination)（上游注释掉的 frag_position 版本不转录）。
// 旗标门控：gpfEnable 关 = 本 pass 整体不执行（scene.cpp 侧），既有链 bytes 保形。

cbuffer GpfSceneConstants : register(b0)
{
    float4x4 g_mvp;        // viewProj，column-major（model.slang b0 同语义、同资源）
};

// ported from model.slang vsScene：t5 = 每实例 8 个 float4（M1.5 由 7 扩到 8；
// [0..3] 列主序世界矩阵、[4] tint、[5] (roughness, metallic, normalScale, matFlags)、
// [6] (emissive.rgb, occl)、[7] (shininess, spec_amount, self_illum, hasGpfMaterial)）。
StructuredBuffer<float4> g_instanceData : register(t5);

Texture2D<float4> g_mapAlbedo       : register(t0);   // 上游 map_albedo
Texture2D<float4> g_mapSpecular     : register(t1);   // 上游 map_specular（近似映射 TODO）
Texture2D<float4> g_mapNormal       : register(t2);   // 上游 map_normal
Texture2D<float4> g_mapIllumination : register(t4);   // 上游 map_illumination（近似映射 TODO）
SamplerState g_sampler : register(s0);

// ---- vs：simple.vert 装配 + vsScene 实例模式 ----
// 上游输入属性 position/normal/texcoord/tangent/bitangent。M1.5 拍板走**像素
// 导数共切线框架**（与 model.slang:648 perturbNormal 同式）而不再扩顶点格式：
// 引擎 SceneVertex 恒 32B（POSITION/NORMAL/TEXCOORD），TBN 在 PS 里由
// worldPos/uv/几何法线就地重建。收益：全部静态模型顶点内存零增长、
// asg-m1 基线零重拍、蒙皮网格（LBS 后世界坐标）天然正确。
struct VSInputScene
{
    float3 position : POSITION;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;
};

struct VSOutputGpfGBuffer
{
    float4 position : SV_Position;
    float3 normal   : NORMAL;     // 上游 frag_normal（world 口径，见 ps 注释）
    float2 uv       : TEXCOORD;   // 上游 frag_texcoord.st
    float3 worldPos : GPFWORLDPOS;  // M1.5：导数共切线框架需要世界空间片元位置
    nointerpolation float3 matParams : MATPARAMS;   // 上游 materialparams
    nointerpolation float3 matBools  : MATBOOLS;    // 上游 materialbools
};

VSOutputGpfGBuffer vsGpfGBuffer(VSInputScene input, uint instanceId : SV_InstanceID)
{
    VSOutputGpfGBuffer output;
    const uint base = instanceId * 8u;   // M1.5：t5 = 8 个 float4（[7] = 材质三元组）
    // [0..3] 列主序 4 列；HLSL float4x4 按行填充 → transpose 还原（vsScene 同式）。
    const float4x4 world = transpose(float4x4(
        g_instanceData[base + 0u],
        g_instanceData[base + 1u],
        g_instanceData[base + 2u],
        g_instanceData[base + 3u]));
    // 上游 simple.vert：frag_position = modelViewMatrix * position（eye-space）；
    // ps 现行版本不消费 frag_position（注释掉的 stdout2 才用）→ 不插值输出，
    // 只输出 clip 位置（gl_Position = projectionMatrix * frag_position 同语义）。
    const float3 worldPos = mul(world, float4(input.position, 1.0f)).xyz;
    output.position = mul(g_mvp, float4(worldPos, 1.0f));
    // 上游 normalMatrix = transpose(inverse(mat3(modelMatrix)))——只吃 model 矩阵，
    // 实际语义 = 世界空间法线；引擎 vsScene 的 mul((float3x3)world, normal) 同口径
    //（刚体实例矩阵下与 transpose(inverse(mat3(world))) 等价，语义一致）。
    output.normal = mul((float3x3)world, input.normal);
    output.uv = input.uv;
    output.worldPos = worldPos;

    const uint matFlags = (uint)(g_instanceData[base + 5u].w + 0.5f);
    const float roughness = g_instanceData[base + 5u].x;
    const float metallic  = g_instanceData[base + 5u].y;
    const float4 emissiveOcc = g_instanceData[base + 6u];
    // M1.5：上游 materialbools = (map_bump 有, map_specular 有, map_illumination 有)。
    //   x ← matFlags bit1 = 材质带 normalTexture（= ASE 的 MAP_BUMP；
    //        上游 simple.frag:31 用它在 bump 与 (0,0,1) 之间二选一）
    //   y ← 恒 0：引擎没有 GPF 的 specular 灰度图通道（上游 fullbody.ase 的 8 个
    //        材质也全都没有 MAP_SHINE），故 spec 直接取 materialparams.y 真值
    //   z ← matFlags bit3 = 材质带 emissive 贴图（上游 map_illumination 近似）
    output.matBools = float3(
        (matFlags & 2u) != 0u ? 1.0f : 0.0f,
        0.0f,
        (matFlags & 8u) != 0u ? 1.0f : 0.0f);
    // M1.5：上游 materialparams = GPF 材质三元组（shininess, spec_amount,
    // self_illumination），由 glTF material.extras 烘进资产 → 实例 [7].xyz。
    // [7].w = 0 表示该资产没带 extras（城市/球/门柱等）：回退到 M1 的 PBR 近似
    // （shininess≈1-roughness、spec_amount≈metallic、self_illum≈emissive.r），
    // 保证旧资产零行为变化。
    output.matParams = (g_instanceData[base + 7u].w > 0.5f)
        ? g_instanceData[base + 7u].xyz
        : float3(1.0f - roughness, metallic, emissiveOcc.x);
    return output;
}

// ---- ps：simple.frag 逐字语义 ----
struct PSGpfGBufferIn
{
    float4 position : SV_Position;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;
    float3 worldPos : GPFWORLDPOS;
    nointerpolation float3 matParams : MATPARAMS;
    nointerpolation float3 matBools  : MATBOOLS;
};

struct GpfGBufferOut
{
    float4 albedoSpec : SV_Target0;   // 上游 stdout0 = vec4(base.rgb, spec)
    float4 normalShin : SV_Target1;   // 上游 stdout1 = vec4(bumpNormal.xyz, materialparams.x)
    float4 aux        : SV_Target2;   // 上游 stdout2 = vec4(0, 0, 0, illumination)
};

// M1.5：导数共切线框架（Mikkelsen 2011 "PerturbNormal"），与 model.slang:648
// 的 perturbNormal 逐式同源（本文件纪律：不 #include model.slang——那份含全部
// 场景入口，include 会拉进整个编译单元，故按 sky_bg 先例语义复制）。
// 上游 simple.vert 把 tangent/bitangent 作为顶点属性变换到世界空间，ps 里做
// `bump.x*T + bump.y*B + bump.z*N`；这里 T/B 由 worldPos 与 uv 的屏幕导数就地
// 重建——对刚体与 LBS 蒙皮网格都成立（蒙皮输出的世界坐标自带形变），且数学上
// 与顶点切线是同一个 TBN 基（UV 可导处等价）。
// glTF 口径：UV V 轴向下、法线贴图 +Y 对齐 +V，导数框架天然一致不翻转。
float3 gpfPerturbNormal(float3 geomN, float3 tsN, float2 uv, float3 posW)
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
    if (t2 > 1e-12f && b2 > 1e-12f)
    {
        // M5.2：TBN 手性对齐上游（triangle.cpp:503-536 CalculateTangents）。
        // 上游两步合成净效果 = 恒左手系：① cp 取负号（cp=uv1y*uv2x-uv1x*uv2y
        // = -det ⇒ B 已是标准 Mikkelsen 副切线的负值）；② 显式翻转
        // `if (dot(cross(n,t), b) > 0) b = -b`（注释原文 "we want a left handed
        // TBN (todo: is that so?)"）。旧实现走 Mikkelsen 自然右手 +
        // rsqrt(max(t2,b2)) 归一 → 对未镜像 UV（球衣 trunk 等标准布局）bump.y
        // 相对上游镜像 → 所有 MAP_BUMP 材质（kit 的 kit_UVWnormal.png）受光
        // 分布偏移（M5.2 定位：球衣 R -4%/B +6% 色相指纹 + 立体感差距）。
        // 归一化也对齐上游：T/B 各自归一（上游 load 期 Normalize），混合式
        // 直接归一化，无 rsqrt(max) 缩放。
        T = normalize(T);
        B = normalize(B);
        if (dot(cross(geomN, T), B) > 0.0f) B = -B;
        n = normalize(T * tsN.x + B * tsN.y + geomN * tsN.z);
    }
    return n;
}

// M5：上游 map_albedo 在 GL 侧是 sRGB 内部格式（glTexImage2D 的 SRGB 格式，采样时
// 由硬件解码成 linear）；本仓 glTF 贴图走 R8G8B8A8_UNORM 直读（引擎既有约定：
// model.slang:230 srgbToLinear 在 shader 里补，t0 格式不动以冻结旧基线）。
// 不补解码 = albedo 的 sRGB 数值被当 linear 参与光照 → 整幅提亮 + 去饱和。
// M5 实测（kickoff wide cam 草地）：defer (166,170,124) vs ref (94,117,70)，
// 反推线性亮度比 2.3~3.5×；补解码后与 ref 落在同一量级。
// 注意只解 rgb：.a 是 spec_amount（上游 base.a 存 spec），不是颜色。
// normal(t2)/illumination(t4) 是数据通道，上游同样不做 sRGB 解码，此处一并保持。
float3 gpfSrgbToLinear(float3 c)
{
    return select(c <= 0.04045f, c / 12.92f, pow((c + 0.055f) / 1.055f, 2.4f));
}

GpfGBufferOut psGpfGBuffer(PSGpfGBufferIn frag)
{
    GpfGBufferOut output;
    // ported from simple.frag main()：
    float4 base = g_mapAlbedo.Sample(g_sampler, frag.uv);
    if (base.a < 0.12) discard;
    base.rgb = gpfSrgbToLinear(base.rgb);   // 上游 GL sRGB 纹理的硬件解码等价物
    float3 bump;
    if (frag.matBools.x == 1.0f) {
        bump = normalize(g_mapNormal.Sample(g_sampler, frag.uv).xyz * 2.0f - 1.0f);
    } else {
        bump = float3(0, 0, 1);
    }
    float spec;
    if (frag.matBools.y == 1.0f) {
        spec = g_mapSpecular.Sample(g_sampler, frag.uv).x * frag.matParams.y;
    } else {
        spec = frag.matParams.y;
    }
    float illumination;
    if (frag.matBools.z == 1.0f) {
        illumination = g_mapIllumination.Sample(g_sampler, frag.uv).x;
    } else {
        illumination = frag.matParams.z;
    }

    // 上游 simple.frag 的切线空间 → 世界空间混合（white-out blending 一族）：
    //   bumpNormal = normalize(bump.x*T + bump.y*B + bump.z*N)
    // M1.5 起 T/B 改由像素导数重建（见 gpfPerturbNormal）。上游对 matBools.x==0
    // 也走同一式（bump=(0,0,1) ⇒ 结果就是归一化几何法线），这里保留同语义：
    // 两个分支都归一化几何法线，只是 x==1 时被切线基扰动。
    const float3 geomN = normalize(frag.normal);
    const float3 bumpNormal = (frag.matBools.x == 1.0f)
        ? gpfPerturbNormal(geomN, bump, frag.uv, frag.worldPos)
        : geomN;

    output.albedoSpec = float4(base.rgb, spec);
    output.normalShin = float4(bumpNormal.xyz, frag.matParams.x);
    output.aux = float4(0, 0, 0, illumination);
    return output;
}
