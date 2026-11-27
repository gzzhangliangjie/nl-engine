// ported from vi3itor/GameplayFootball src/systems/graphics/objects/graphics_light.cpp (Apache-2.0)
// ported from vi3itor/GameplayFootball src/systems/graphics/graphics_task.cpp (Apache-2.0)
// GPF-RENDER M4：shadow map 深度 pass（上游「zphase 之后、simple 之前」的
// RenderShadowMaps，graphics_task.cpp:146-151）。
//
// 上游语义逐条（graphics_light.cpp:156-244，全部照抄到 CPU 侧 scene.cpp）：
//   · 纹理 2048² 深度（上游 DepthComponent16；本仓 D32，§6.3 同款取舍）
//   · 正交盒 left/right/bottom/top = ±75、near = **-150**（负）、far = 150
//     ——负 near 是上游刻意留的余量：光相机背后 150 单位内的几何也纳入阴影
//   · 光相机位置 = normalize(lightPosition) + camera.position 的 2D 分量 + 70 高度
//     朝向 = lightPosition 方向（`Quaternion rot = lightPosition`，quaternion.cpp:117
//     把 +Z 对齐该向量 ⇒ forward = -lightDir = 光传播方向）
//   · 每 2 帧重绘一次（graphics_task.cpp:196-197 shadowSkipFrameCounter）
//   · 只画不透明几何；alphaBlend batch（球网）不参与（G8 引擎口径：网面深度图 =
//     实心阴影板，与上游 MAP_ALPHATEST 语义不符，宁可不出影）
//
// 本文件 = 纯深度 pass：vs 只输出 SV_Position，ps 无颜色输出（framebuffer 无
// color attachment）。顶点装配与 gpf_gbuffer.slang 的 vs 完全同源（t5 逐实例
// 8×float4 世界矩阵 + b0 右乘），只是 b0 的 g_mvp 换成 shadowViewProj。
// 蒙皮 batch 走 CPU 蒙皮后的顶点池（draw 侧 per-instance offset），本 vs 不知情。
//
// 寄存器：b0 = GpfShadowConstants（volatile，重绘帧才写）；t5 = 逐实例数据。
// 与 shadow pass 既有管线（model.slang vsShadow + shadowBindingLayout_ b0/t5）
// 同布局——batch.gpfShadowSet 复用 shadowBindingLayout_ 建，零新 layout。

cbuffer GpfShadowConstants : register(b0)
{
    float4x4 g_mvp;   // shadowViewProj（proj * view，不含 toTexCoords；口径同 gpf_gbuffer 的 g_mvp）
};

// t5 = 每实例 8 个 float4（M1.5 口径）：[0..3] 列主序世界矩阵。
StructuredBuffer<float4> g_instanceData : register(t5);

struct VSInputScene
{
    float3 position : POSITION;
};

struct VSOutputGpfShadow
{
    float4 position : SV_Position;
};

[shader("vertex")]
VSOutputGpfShadow vsGpfShadow(VSInputScene input, uint instanceId : SV_InstanceID)
{
    VSOutputGpfShadow output;
    const uint base = instanceId * 8u;
    // [0..3] 列主序 4 列；HLSL float4x4 按行填充 → transpose 还原（gpf_gbuffer 同式）。
    const float4x4 world = transpose(float4x4(
        g_instanceData[base + 0u],
        g_instanceData[base + 1u],
        g_instanceData[base + 2u],
        g_instanceData[base + 3u]));
    const float3 worldPos = mul(world, float4(input.position, 1.0f)).xyz;
    // 矩阵约定必须与采样侧（gpf_lighting 的 g_shadowMatrix）一致：两侧都用
    // mul(M, v)——正交投影下 w 才恒为 1（实测定标：mul(v,M) 时 w≈0.3~76）。
    output.position = mul(g_mvp, float4(worldPos, 1.0f));
    return output;
}

// 深度-only：无 color attachment，PS 必须存在（DX12/Vulkan 双后端都要求 PS
// 可空，但 NVRHI 的 pipeline 校验对「PS 声明了 RT 而 fb 没有」敏感，故给一个
// 无输出的空入口，语义上等于硬件 depth-only pass）。
[shader("pixel")]
void psGpfShadow()
{
}
