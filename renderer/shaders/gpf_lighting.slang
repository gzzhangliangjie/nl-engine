// ported from vi3itor/GameplayFootball data/media/shaders/lighting.frag (Apache-2.0)
// GPF-RENDER M3：lighting pass（上游帧结构第 3 段，逐灯全屏 quad，blend One,One 累加）。
// ps = lighting.frag main() 逐字语义转录：
//   · 伪散射 nDotL：`scatter=pow(nDotL*0.5+0.5, 1.7)`，`resulting = nDotL*0.6 + scatter*0.4`
//   · 衰减 `falloff=max(0,radius-dist)/radius` 再平方（方向光 radius=1e6 → 恒 ≈1）
//   · `brightness = 2.0`（上游写死）
//   · 高光 `pow(max(0,dot(refl,lightDir)), shininess*128) * spec * falloff * lightColor`，
//     shininess 取 normal RT 的 .w（上游 simple.frag 写 materialparams.x），spec 取 albedo 的 .w
//   · 结果为 `(base.rgb * lighted + specular) * shaded`，写入 accum（Color0，One,One 累加）
// vs = 复用 gpf_ambient.slang 的 vsGpfQuad（同一份全屏 triangle-strip，语义完全相同）；
// 本文件只声明与它逐字段一致的 GpfQuadOut 以便 ps 取 uv。
//
// M4 增补（shadow，上游 lighting.frag:100-137 逐字）：`has_shadow` 分支 = poisson
// 9 点 `textureProj(sampler2DShadow)` 手工比较。NVRHI 无 GL 硬件 compare sampler
// （§6.2 已记录），本仓用 D32 + Point 采样 + `z - 0.0002f <= occluder` 逐点比较，
// 偏移量与采样点完全同上游（数值口径一致，仅少了 GL 比较采样器的 2×2 PCF 软化，
// 效果由 9 点 poisson 自身提供——见 §6.10）。
// 无阴影（has_shadow=0）时 shaded 保持 1.0，`fragColor=(base*lighted+specular)*1.0`
// 与 M3 逐字等价（A/B 基线同口径）。
//
// 坐标系换算（与 gpf_ambient.slang 同口径，逐条注明）：
//   ① 片元坐标：上游 gl_FragCoord + GL 纹理双向抵消，D3D 的 SV_Position + D3D 纹理
//      同样双向抵消 → texCoord 直接用 quad 的 uv，不需翻转。
//   ② NDC：上游 `texCoord*2-1` 与 `depth*2-1`（GL NDC z∈[-1,1]）；引擎 perspectiveZO
//      的 NDC z 本就 ∈[0,1]（core/src/camera.cpp:28）→ depth 直接传。NDC y 需
//      `1-2*uv.y`（SV_Position 向下、NDC 向上，rt.slang:54 同式）。
//   ③ 方向光的「位置」口径：上游太阳是 directional，但 `SetPosition(sunPos * 10000)`
//      （match.cpp:504，sunPos 为单位向量）、radius=1e6 —— shader 里仍走
//      `normalize(lightPosition - worldPosition)`，靠 1e4 的距离把方向近似恒定。
//      CPU 侧必须按同一约定下发 `太阳单位方向 * 10000`，不能下发归一化方向。
//
// 寄存器：b0 = GpfLightingConstants（volatile，每帧写）；t0 albedo / t1 normal /
// t2 depth / t3 shadow map；s0 采样器 / s1 阴影采样器。Vulkan：t→0、s→128、b→256
//（docs/SHADER-CONVENTIONS.md），无 vk::binding。

cbuffer GpfLightingConstants : register(b0)
{
    float4x4 g_projectionMatrix;
    float4x4 g_inverseProjectionViewMatrix;   // inverse(projection * view)
    float4   g_context;                       // x=width y=height z=contextX w=contextY
    float4   g_cameraPosition;                // xyz（上游 cameraPosition，view 矩阵逆的平移）
    float4   g_lightPosition;                 // xyz（方向光 = 单位方向 * 10000，见文件头 ③）
    float4   g_lightColor;                    // rgb
    float4   g_params;                        // x=lightRadius y=hasShadow z/w 保留
    // M4：`toTexCoords * lightProjectionMatrix * lightViewMatrix`（上游
    // opengl_renderer3d.cpp:196-201 绑定 shadow 时现算）。xy ∈ [0,1] 已含
    // `scale(0.5) + translate(0.5)`；z ∈ [0,1] 是 D3D NDC 深度（上游 GL 的
    // `*0.5+0.5` 同结果，见 scene.cpp 构造处的推导）。
    float4x4 g_shadowMatrix;
};

Texture2D<float4> g_mapAlbedo : register(t0);   // 上游 map_albedo（rgb=base, a=spec）
Texture2D<float4> g_mapNormal : register(t1);   // 上游 map_normal（xyz=normal, w=shininess）
Texture2D<float4> g_mapDepth  : register(t2);   // 上游 map_depth（非线性 0..1）
// 上游 `sampler2DShadow map_shadow`（M4）。D32 单通道；手工比较见文件头。
Texture2D<float>  g_mapShadow : register(t3);
SamplerState      g_sampler   : register(s0);
// M4：阴影采样器单独一槽（Point + Clamp）。GL_LINEAR 深度比较由 gpfShadowPcf
// 软件复刻（NVRHI SamplerDesc 无 comparisonFunc，见该函数注释）。
SamplerState      g_shadowSampler : register(s1);

struct GpfQuadOut
{
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

// 上游 GetWorldPosition：`vec4(texCoord*2-1, depth*2-1, 1)` → invViewProj。
// 换算见文件头 ②。
float3 GpfGetWorldPosition(float2 uv, float depth)
{
    float4 projectedPos = float4(uv.x * 2.0f - 1.0f, 1.0f - 2.0f * uv.y, depth, 1.0f);
    float4 worldPosition = mul(g_inverseProjectionViewMatrix, projectedPos);
    worldPosition.xyz /= worldPosition.w;
    return worldPosition.xyz;
}

// GL_LINEAR 深度比较的软件复刻（上游 shadow map compareDepth=true + filter=true，
// sampler2DShadow 的硬件 2×2 PCF：四个 texel 各自 LEQUAL 比较、按双线性权重混合
// 比较结果——不是混合深度值）。本仓 NVRHI SamplerDesc 无 comparisonFunc 字段，
// 只能软件复刻；Point 直采会把低仰角地面自遮挡呈成斜向条纹、影子边缘发硬。
// texel 中心对齐：c = uv/texel − 0.5，floor 为左上 texel，frac 为混合权重。
float gpfShadowPcf(Texture2D<float> map, SamplerState samp, float2 uv, float ref)
{
    const float texel = 1.0f / 2048.0f;
    float2 c = uv / texel - 0.5f;
    float2 f = frac(c);
    float2 base = floor(c);
    float s = 0.0f;
    [unroll]
    for (int dy = 0; dy < 2; dy++)
    [unroll]
    for (int dx = 0; dx < 2; dx++)
    {
        // Point+Clamp 采样：越界 UV 回到边缘 texel（GL_CLAMP_TO_EDGE 同语义）。
        float2 tc = (base + float2(dx, dy) + 0.5f) * texel;
        float d = map.SampleLevel(samp, tc, 0);
        float w = (dx != 0 ? f.x : 1.0f - f.x) * (dy != 0 ? f.y : 1.0f - f.y);
        s += w * ((ref <= d) ? 1.0f : 0.0f);
    }
    return s;
}

// ---- ps：lighting.frag main() 逐字 ----
[shader("pixel")]
float4 psGpfLighting(GpfQuadOut input) : SV_Target0
{
    // 上游：vec2 texCoord = gl_FragCoord.xy; -= contextXY; /= contextWH（见文件头 ①，
    // D3D 下 quad uv 与之一一对应；contextX/Y 上游恒 0，全 view 尺寸）。
    float2 texCoord = input.uv;

    float depth = g_mapDepth.Sample(g_sampler, texCoord).x;   // non-linear (0..1)

    float3 worldPosition = GpfGetWorldPosition(texCoord, depth);

    float dist = distance(g_lightPosition.xyz, worldPosition.xyz);
    // 上游注释：discard 有时比不 discard 更慢，所以不做距离剔除。

    float3 lightDir = normalize(g_lightPosition.xyz - worldPosition.xyz);

    float4 normalshine = g_mapNormal.Sample(g_sampler, texCoord);
    float3 normal = normalize(normalshine.xyz);

    float nDotLD = dot(lightDir, normal);

    // scattering emulation ;)
    float scatter_nDotLD = nDotLD * 0.5f + 0.5f;
    scatter_nDotLD = pow(scatter_nDotLD, 1.7f);
    nDotLD = max(nDotLD, 0.0f);

    // combine
    float resulting_nDotLD = nDotLD * 0.6f + scatter_nDotLD * 0.4f;

    float shininess = normalshine.w;

    // linear → 再平方（上游注释：数学上不正确，但给出 exp 与 linear 之间的手感）
    float falloff = max(0.0f, g_params.x - dist) / g_params.x;
    falloff = falloff * falloff;

    float brightness = 2.0f;
    float3 lighted = resulting_nDotLD * falloff * g_lightColor.rgb * brightness;

    // 上游注释：`should be camerapos, why isn't it?`
    float3 eyeToFrag = worldPosition.xyz - g_cameraPosition.xyz;
    float3 refl = reflect(normalize(eyeToFrag), normal);

    float4 base = g_mapAlbedo.Sample(g_sampler, texCoord);

    float spec = base.w;
    float3 specularColor = g_lightColor.rgb;   // 上游：* 0.2 + base.rgb*0.8 那行被注释掉
    // 上游原文是 `pow(max(0.0f, dot(refl, lightDir)), shininess*128.0f)`。M1.5 实测
    // 补一个底数下界：没有 GPF 材质（无 extras）的资产 shininess 回退为 1-roughness，
    // roughness=1 时 shininess=0 ⇒ 指数 0；而 HLSL `pow` 走 exp2(y*log2(x))，x=0 时
    // log2(0)=-inf、0*(-inf)=NaN ⇒ 该像素 fragColor 为 NaN、tonemap 后是纯黑。实测
    // 现象：同一球员资产去掉 extras 后腿部（背光面 dot≤0）大片发黑（均值 218.6→212.8，
    // 差异像素 12.4%、最大 246）；把 shininess 单独置 0（仍带 extras）同样发黑，
    // 而 forward 链两种资产逐像素相同 ⇒ 定位到指数 0 而非材质读取。
    // 底数抬到 1e-6 = 数学上的「任意正数 ^0 = 1」极限；dot>1e-6 的像素底数与上游
    // 逐位相同，非退化情形零偏差（M1.5 验收图改动前后 0 像素差）。
    const float specBase = max(1e-6f, max(0.0f, dot(refl, lightDir)));
    float3 specular = pow(specBase, shininess * 128.0f) * spec *
                      falloff * specularColor;

    // 上游 has_shadow 分支（M4）。逐字转录 lighting.frag:100-137：
    //   · poisson 9 点：四角 ±0.5、四向 ±1、中心
    //   · 偏移 = poisson / 1500（clip 空间，正交下 w 恒 1）
    //   · 深度偏置 offset = -0.0002（加在比较参考值上，等价于「片元略微靠前」）
    //   · `shaded -= (1 - lightOccluderDist) * (1/9)`，最后 `shaded*0.75 + 0.25`
    float shaded = 1.0f;
    if (g_params.y > 0.5f) {
        float2 poisson[9];
        poisson[0] = float2( 0.500f,  0.500f);
        poisson[1] = float2(-0.500f,  0.500f);
        poisson[2] = float2( 0.500f, -0.500f);
        poisson[3] = float2(-0.500f, -0.500f);
        poisson[4] = float2( 1.000f,  0.000f);
        poisson[5] = float2( 0.000f,  1.000f);
        poisson[6] = float2(-1.000f,  0.000f);
        poisson[7] = float2( 0.000f, -1.000f);
        poisson[8] = float2( 0.000f,  0.000f);

        // 深度偏置：上游字面 -0.0002，但口径不同——上游加在 GL NDC [-1,1] 上，
        // textureProj 后等效 [0,1] 空间 -0.0001；且上游 DepthComponent16 的量化
        // 抖动（300 单位跨度量子 ≈ 0.06 单位）把地面自遮挡（acne）打散成噪声。
        // 本仓 [0,1] 直加 + D32 精确无抖动 → acne 呈相干锯齿斜纹（宽 widecam 实测
        // 草地 1px 梯度 3.7 vs ref 1.0，关阴影 1.3）。定版 -0.001（=0.3 世界单位，
        // 与 ECS 链 0.0005×400 跨度同量级）：梯形纹 3.7→1.3（ref 1.0），球衣
        // R 0.447→0.463（ref 0.482），影子贴脚无 peter-panning（2026-11-26 定版）。
        const float offset = -0.001f;
        // 矩阵约定（2026-11-27 实测定案）：g_shadowMatrix 必须 mul(M, v)——正交投影
        // 下 w 才恒为 1（mul(v, M) 时 w≈0.3~76，即读成别的矩阵语义，导致 uv 全偏）。
        const float4 projectedFrag = mul(g_shadowMatrix, float4(worldPosition, 1.0f));
        for (int i = 0; i < 9; i++) {
            // 上游：textureProj(map_shadow, projectedFrag + (poisson,0,0)/1500 + (0,0,offset,0))
            // → textureProj 内部做 xyz/w，正交下 w=1。
            float4 p = projectedFrag + float4(poisson[i] / 1500.0f, 0.0f, 0.0f) +
                       float4(0.0f, 0.0f, offset, 0.0f);
            p.xyz /= p.w;
            // 上游 shadow map 是 compareDepth=true + filter=true 的 sampler2DShadow：
            // GL_LINEAR 深度比较 = 硬件 2×2 PCF（四个 texel 各自 LEQUAL 比较、按双线性
            // 权重混合结果，graphics_light.cpp:167 + opengl_renderer3d.cpp:1530-1532）。
            // 本仓 NVRHI SamplerDesc 无 comparisonFunc 字段 → 软件复刻该行为；
            // Point 直采会把低仰角时的地面自遮挡（acne）呈成斜向条纹、影子边缘发硬。
            const float lit = gpfShadowPcf(g_mapShadow, g_shadowSampler, p.xy, p.z);
            shaded -= (1.0f - lit) * (1.0f / 9.0f);
        }
        // 上游注释里列了多档「我们多认真对待阴影」，启用的是 0.75/0.25 这一档。
        shaded *= 0.75f;
        shaded += 0.25f;
    }

    float3 fragColor = (base.rgb * lighted + specular) * shaded;


    // 上游 stdout0 = vec4(fragColor, 0)；stdout1 = vec4(0)（modifier 由 ambient 独占写）。
    return float4(fragColor, 0.0f);
}
