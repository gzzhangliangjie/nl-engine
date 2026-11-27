// ported from vi3itor/GameplayFootball data/media/shaders/postprocess.frag (Apache-2.0)
// GPF-RENDER M3：postprocess pass（上游帧结构第 4 段，全屏合成上屏）。
// ps = postprocess.frag main() 逐字语义转录，四段依序：
//   ① edge blur：`modifier.r > 0` 时取 4 邻居 accum 平均，按 modifier.r 与本体混合
//   ② SSAO 4×4 blur：`hlim = -4*0.5+0.5 = -1.5`，`fragColor = base * SSAO`
//   ③ 距离雾：`fragDepth = cameraClip.y/(depth-cameraClip.x)`，
//      `fogFactor = clamp(fragDepth*0.01*(1-fogScale) - 0.16*fogScale, 0, 0.25)`，
//      `depth > 0.999 → fogColor`（上游的「天空」就是这一行）
//   ④ 调色：`ContrastSaturationBrightness(c, 1.0, 1.0, 0.95*(0.4+SSAO*0.6))`
//      → `AlternateContrast(c, 0.3)` → `clamp(c, 0, 1)`
// vs = 复用 gpf_ambient.slang 的 vsGpfQuad（同一份全屏 triangle-strip）。
//
// gamma（唯一的非逐字项，属平台等价换算）：上游靠
// `SetFramebufferGammaCorrection(true)`（r3d_messages.cpp:246）即 GL_FRAMEBUFFER_SRGB
// 由硬件做 linear→sRGB 编码。D3D 这条链的 swapchain 是 R8G8B8A8_UNORM（非 _SRGB，
// backend_dx12.cpp:37），且引擎既有约定是「gamma 在 producer 端烤进 scene color」
// （presentTonemap 注释，scene.cpp:3210）——故在此显式 `pow(color, 1/2.2)`，
// 与 GL 的 sRGB 传输函数在主值域上一致（暗部 ±1/255 级差异）。
//
// 寄存器：b0 = GpfPostprocessConstants（volatile，每帧写）；t0 accum / t1 modifier /
// t2 depth / s0 采样器。Vulkan：t→0、s→128、b→256，无 vk::binding。

cbuffer GpfPostprocessConstants : register(b0)
{
    float4 g_context;   // x=width y=height z=contextX w=contextY
    // x=cameraClip.y（深度线性化分子） y=cameraClip.x（分母偏置） z=fogScale
    float4 g_params;
};

Texture2D<float4> g_mapAccumulation : register(t0);   // 上游 map_accumulation
Texture2D<float4> g_mapModifier     : register(t1);   // 上游 map_modifier（r=edge, g=SSAO）
Texture2D<float4> g_mapDepth        : register(t2);   // 上游 map_depth
SamplerState      g_sampler         : register(s0);

struct GpfQuadOut
{
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

// http://mouaif.wordpress.com/2009/01/05/photoshop-math-with-glsl-shaders/
// For all settings: 1.0 = 100% 0.5 = 50% 1.5 = 150%
float3 GpfContrastSaturationBrightness(float3 color, float brt, float con, float sat)
{
    const float3 LumCoeff = float3(0.2125f, 0.7154f, 0.0721f);
    const float3 AvgLumin = float3(0.5f, 0.5f, 0.5f);
    float3 brtColor = color * brt;
    float3 intensity = float3(dot(brtColor, LumCoeff));
    float3 satColor = lerp(intensity, brtColor, sat);
    float3 conColor = lerp(AvgLumin, satColor, con);
    return conColor;
}

float3 GpfAlternateContrast(float3 color, float bias)
{
    return color * (1.0f - bias) +
           (-cos(clamp(color, 0.0f, 1.0f) * 3.14159265f) * 0.5f + 0.5f) * bias;
}

// ---- ps：postprocess.frag main() 逐字 ----
[shader("pixel")]
float4 psGpfPostprocess(GpfQuadOut input) : SV_Target0
{
    // 上游：texCoord = gl_FragCoord.xy; -= contextXY; /= contextWH（同 lighting 文件头 ①）
    float2 texCoord = input.uv;

    float4 accum = g_mapAccumulation.Sample(g_sampler, texCoord);
    float3 base = accum.rgb;

    float4 modifier = g_mapModifier.Sample(g_sampler, texCoord);

    // ---- ① edge blur ----
    if (modifier.r > 0.0f)
    {
        float2 texel = float2(1.0f / g_context.x, 1.0f / g_context.y);
        float3 smoothPixel = float3(0.0f, 0.0f, 0.0f);
        smoothPixel += g_mapAccumulation.Sample(g_sampler, texCoord + float2(0.0f, texel.y)).xyz;
        smoothPixel += g_mapAccumulation.Sample(g_sampler, texCoord + float2(texel.x, 0.0f)).xyz;
        smoothPixel += g_mapAccumulation.Sample(g_sampler, texCoord - float2(0.0f, texel.y)).xyz;
        smoothPixel += g_mapAccumulation.Sample(g_sampler, texCoord - float2(texel.x, 0.0f)).xyz;
        smoothPixel *= 0.25f;
        base = base * (1.0f - modifier.r) + smoothPixel * modifier.r;
    }

    // ---- ② SSAO 4×4 blur ----
    const int SSAO_blurSize = 4;
    float SSAO = 0.0f;
    // 上游 `texelSize = 1.0 / vec2(textureSize(map_modifier, 0))`：modifier 全 view 尺寸，
    // 与 g_context.xy 等价。
    float2 texelSize = 1.0f / float2(g_context.x, g_context.y);
    float2 hlim = float2(float(-SSAO_blurSize) * 0.5f + 0.5f, float(-SSAO_blurSize) * 0.5f + 0.5f);
    for (int x = 0; x < SSAO_blurSize; ++x)
    {
        for (int y = 0; y < SSAO_blurSize; ++y)
        {
            float2 offset = (hlim + float2(float(x), float(y))) * texelSize;
            SSAO += g_mapModifier.Sample(g_sampler, texCoord + offset).g;
        }
    }
    SSAO = SSAO / float(SSAO_blurSize * SSAO_blurSize);

    float3 fragColor = base * SSAO;

    // ---- ③ 距离雾 + 天空填充 ----
    float depth = g_mapDepth.Sample(g_sampler, texCoord).x;

    // 非线性 → 线性（代数上与上游 cameraClip 定义同式，见 gpf_ambient.slang 文件头 ③）
    float fragDepth = g_params.x / (depth - g_params.y);

    const float3 fogColor = float3(0.85f, 0.85f, 0.9f);
    float fogScale = g_params.z;
    float fogFactor = clamp(fragDepth * 0.01f * (1.0f - fogScale) - 0.16f * fogScale, 0.0f, 0.25f);

    fragColor = fragColor * (1.0f - fogFactor) + fogColor * fogFactor;
    if (depth > 0.999f) fragColor = fogColor;   // fill 'background'/sky

    // ---- ④ 调色 ----
    float brightness = 1.0f;
    float contrastBias = 0.3f;
    float saturation = 0.95f * (0.4f + SSAO * 0.6f);   // SSAO shadows are less saturated

    fragColor = GpfContrastSaturationBrightness(fragColor, brightness, 1.0f, saturation);
    fragColor = GpfAlternateContrast(fragColor, contrastBias);
    fragColor = clamp(fragColor, 0.0f, 1.0f);

    // gamma：取代上游 GL_FRAMEBUFFER_SRGB（见文件头「gamma」段）。
    fragColor = pow(fragColor, 1.0f / 2.2f);

    return float4(fragColor, 1.0f);
}
