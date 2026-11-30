// city_velocity.slang — GIV2b 挂账清偿：城市链 velocity prepass（compute 深度反投）。
//
// 背景：城市 GI filter 链（M-GIV2b）消费 velocity_（filter_temporal t0），此前
// 城市路径每帧清零（runCityGi (2)）→ 时域重投影按静态画面，移动相机 ghost。
// probe 链的 raster velocity prepass（velocity.slang vsVelocity/psVelocity 重画
// 几何）依赖 visbuf 结构（vertexPool/localIndices/clusterMeta/visibleList），
// 城市全城 nanite 重画成本高；城市几何静态（无动态物件，ECS 动态件不进城市
// GI probeDepth_）→ velocity = 纯相机运动，compute 从当前帧深度（probeDepth_
// = runCityGi (1) 的 t0Depth_ 拷贝）反投世界 → prevViewProj 投影 → UV 速度
// 即可，probe 消费契约逐字段同构。
//
// 语义（velocity.slang 唯一消费契约，filter_temporal.slang 头注释同源）：
//   velocity.xy = curUV - prevUV   （UV 空间，y 已随屏幕系翻转）
//   消费端反推上一帧屏幕位置：prevUV = curUV - velocity
// 天空像素（deviceZ>=1）：velocity=0（probe raster prepass 同契约——sky velocity
// 补写推迟口径延续；相机旋转下天空 GI 近视点无关，陈旧历史无害）。
// 首帧：CPU 侧 cityPrevViewProj_ 未建立时用本帧矩阵填 g_prevViewProj →
// velocity=0（velocity.slang probeFirstFrame_ 同款首帧契约，截图首帧即稳态）。
//
// Registers（docs/SHADER-CONVENTIONS.md §2.7：每管线单一 BindingSet）：
//   b0 = CityVelocityConstants (144B): g_invViewProjCur + g_prevViewProj + g_params
//   t0 = probeDepth_（D32 SRV，runCityGi (1) 拷贝产物，filter 拒绝层读同一张）
//   u0 = velocity_（RG16F，RG ↔ float2；读侧 filter_temporal 声明 float4 只用 xy）
// SPIR-V 绑定平移 §2.5：b→256, t→0, s→128, u→384。

cbuffer CityVelocityConstants : register(b0)
{
    // 本帧 invViewProj（列主序，runCityGi (3) 同款 CPU inverseMat4 产物）。
    float4x4 g_invViewProjCur;
    // 上一帧 viewProj（cityPrevViewProj_，FrameParams.viewProj 原样 memcpy）。
    float4x4 g_prevViewProj;
    // x = width, y = height（像素，视口尺寸）。
    float4   g_params;
};

Texture2D           g_depth       : register(t0);   // probeDepth_（D32）
RWTexture2D<float2> g_velocityOut : register(u0);   // velocity_（RG16F）

[shader("compute")]
[numthreads(8, 8, 1)]
void csCityVelocity(uint3 tid : SV_DispatchThreadID)
{
    const float2 size = max(g_params.xy, float2(1.0f, 1.0f));
    if (float(tid.x) >= size.x || float(tid.y) >= size.y) return;

    const float2 uv = (float2(tid.xy) + 0.5f) / size;
    const float z = g_depth.Load(int3(tid.xy, 0)).x;
    if (z >= 1.0f)
    {
        g_velocityOut[tid.xy] = float2(0.0f, 0.0f);
        return;
    }

    // gbReconstructWorldPos（gbuffer_common.slangh）同款反投约定：
    // uv 像素中心 → NDC（y 翻转）→ invViewProj 齐次除 w → 世界位置。
    const float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
    const float4 h = mul(g_invViewProjCur, float4(ndc, z, 1.0f));
    const float3 world = h.xyz / h.w;

    const float4 prevClip = mul(g_prevViewProj, float4(world, 1.0f));
    if (prevClip.w <= 0.0f)
    {
        g_velocityOut[tid.xy] = float2(0.0f, 0.0f);
        return;
    }

    // psVelocity 同款 UV 编码：prevNdc → [0,1]（y 翻转），velocity = curUV - prevUV。
    const float2 prevNdc = prevClip.xy / prevClip.w;
    const float2 prevUv = float2(prevNdc.x * 0.5f + 0.5f, 0.5f - 0.5f * prevNdc.y);
    g_velocityOut[tid.xy] = uv - prevUv;
}
