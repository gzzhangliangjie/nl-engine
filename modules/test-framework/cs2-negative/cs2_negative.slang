// ============================================================================
// cs2_negative.slang — M-CS2 负向编译闸 fixture（COLORSPACE-PLAN §5 M-CS2）。
// **必须编译失败**：三个入口各自演示一种被类型层拦下的违例——
//   psForgot : SrgbRGB 与 LinRGB 直接相加（「忘转」）
//   psEscape : struct 隐式退回裸 float3（护栏绕开）
//   psTwice  : 已解码的线性值再解一次（「多转」）
// CMake add_test（WILL_FAIL）双后端断言 slangc rc != 0；护栏失效（例如有人把
// 运算符/隐式转换放宽）时本闸变红。类型定义 -I 注入 renderer/shaders 的
// colorspace.slangh（单一事实源，无副本）。
// ============================================================================
#include "colorspace.slangh"

Texture2D<float4> g_tex : register(t0);
SamplerState g_smp : register(s0);
cbuffer CB : register(b0) { float4 g_a; }

// 反例 1：忘转（跨域相加）。
[shader("fragment")]
float4 psForgot(float4 pos : SV_Position) : SV_Target
{
    SrgbRGB base; base.v = g_tex.Sample(g_smp, pos.xy).rgb;
    LinRGB light; light.v = g_a.rgb;
    LinRGB mixed = base + light;   // 编译错误：no operator+ (SrgbRGB, LinRGB)
    return float4(mixed.v, 1.0f);
}

// 反例 2：结构体悄悄退回裸 float3（护栏绕开）。
[shader("fragment")]
float4 psEscape(float4 pos : SV_Position) : SV_Target
{
    SrgbRGB base; base.v = g_tex.Sample(g_smp, pos.xy).rgb;
    float3 raw = base;             // 编译错误：no implicit conversion SrgbRGB->float3
    return float4(raw, 1.0f);
}

// 反例 3：多转（已解码再解一次）。
[shader("fragment")]
float4 psTwice(float4 pos : SV_Position) : SV_Target
{
    SrgbRGB base; base.v = g_tex.Sample(g_smp, pos.xy).rgb;
    LinRGB once = toLinear(base);
    LinRGB twice = toLinear(once); // 编译错误：toLinear 不接受 LinRGB
    return float4(twice.v, 1.0f);
}
