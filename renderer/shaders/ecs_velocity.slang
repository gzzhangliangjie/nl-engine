// ecs_velocity.slang — M-AA1（逐物体 velocity ② ECS）：实体 raster velocity
// prepass。--taa 门控整链（缺省关 = 不加载不绘制，基线零扰动）。
//
// 背景：TAA（csTaa）相机版 velocity 由深度反投影得出，对**移动实体**
// （TrafficCarComponent sim 驱动的 car_* 等）不成立——逐物体 velocity 需要
// 上一帧实例矩阵。ECS 实例数据在 per-batch StructuredBuffer（每实例 7 float4，
// [0..3] 世界矩阵列主序），Scene::updateObjects 每帧整块 writeBuffer 前先把
// cur GPU 拷入 batch.instancesPrev（零 CPU 回传的双帧实例矩阵）。
//
// 语义契约（velocity.slang 唯一消费契约逐字段同构，csTaa 消费同源）：
//   velocity.xy = curUV - prevUV   （UV 空间，y 已随屏幕系翻转）
//   消费端反推上一帧屏幕位置：prevUV = curUV - velocity
//   hasPrev=0（首帧 / taaReset）：输出 0（csTaa 回落相机反投影路径）。
// 静态实例 cur==prev → velocity≈0（CS TAA 按非零阈值回落相机路径），无需
// CPU 侧动态/静态分拣。
//
// Registers（docs/SHADER-CONVENTIONS.md §2.7：每管线单一 BindingSet）：
//   b0 = EcsVelConstants (144B): g_vpCur(jittered) + g_vpPrev(jittered) + g_params
//   t0 = g_instCur（本帧实例 StructuredBuffer<float4>，vsScene 同布局 7 float4/实例）
//   t1 = g_instPrev（上一帧实例，updateObjects 写前拷贝产物）
//   RT = velocity_（RG16F）；depth = t0Depth_（只测不写，LEQUAL 同主绘制约定）
// SPIR-V 绑定平移 §2.5：b→256, t→0, s→128, u→384。
//
// 独立入口对纪律（model.slang vsScene 先例）：SV_InstanceID 独立签名，不与
// 既有 VS 混用；跨入口同寄存器号 dead-strip 互不见面。

cbuffer EcsVelConstants : register(b0)
{
    // 本帧 jittered viewProj（= params.mvp，csTaa taaCurVP_ 同源——velocity 与
    // 深度同域，jitter 分量自然抵消）。
    float4x4 g_vpCur;
    // 上一帧 jittered viewProj（Scene::taaPrevVP_，csTaa prevVP 同源）。
    float4x4 g_vpPrev;
    // x = hasPrev（0 = 首帧/复位：prev 缓冲未就绪，输出 0）。
    float4   g_params;
}

StructuredBuffer<float4> g_instCur  : register(t0);
StructuredBuffer<float4> g_instPrev : register(t1);

struct VSIn
{
    float3 position : POSITION;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD;
};

struct VSOut
{
    float4 position : SV_Position;   // 本帧 clip（光栅化）
    float4 prevPos  : TEXCOORD0;     // 上一帧 clip（透视正确插值，PS 除 w）
};

// clip → uv（velocity.slang psVelocity 同口径：y 翻转）。
float2 ecsVelUvFromNdc(float2 ndc)
{
    return float2(ndc.x * 0.5f + 0.5f, 0.5f - 0.5f * ndc.y);
}

[shader("vertex")]
VSOut vsEcsVel(VSIn input, uint instanceId : SV_InstanceID)
{
    VSOut output;
    // padding/异常兜底：NaN 裁剪坐标整三角丢弃（velocity.slang/visbuf.slang 同款）。
    output.position = asfloat(0x7fc00000u).xxxx;
    output.prevPos  = output.position;

    const uint base = instanceId * 7u;
    // [0..3] 列主序 4 列；float4x4 构造按行填充，transpose 一次还原
    // 「列 = c0..c3」的数学矩阵（model.slang vsScene 同款注释口径）。
    const float4x4 worldCur = transpose(float4x4(
        g_instCur[base + 0u], g_instCur[base + 1u],
        g_instCur[base + 2u], g_instCur[base + 3u]));
    const float4x4 worldPrev = transpose(float4x4(
        g_instPrev[base + 0u], g_instPrev[base + 1u],
        g_instPrev[base + 2u], g_instPrev[base + 3u]));
    const float3 wCur  = mul(worldCur,  float4(input.position, 1.0f)).xyz;
    const float3 wPrev = mul(worldPrev, float4(input.position, 1.0f)).xyz;
    output.position = mul(g_vpCur,  float4(wCur,  1.0f));
    output.prevPos  = mul(g_vpPrev, float4(wPrev, 1.0f));
    return output;
}

struct PSIn
{
    float4 position : SV_Position;
    float4 prevPos  : TEXCOORD0;
};

[shader("pixel")]
void psEcsVel(PSIn input, out float4 color : SV_Target)
{
    // 本帧 uv：SV_Position.xy = 像素坐标（y-down），除 viewport → [0,1]。
    const float2 size  = max(g_params.yz, float2(1.0f, 1.0f));
    const float2 curUv = input.position.xy / size;
    // 首帧/复位：prev 缓冲未就绪 → 0（回落相机路径）。
    if (g_params.x < 0.5f || input.prevPos.w <= 0.0f)
    {
        color = float4(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    const float2 prevNdc = input.prevPos.xy / input.prevPos.w;
    const float2 prevUv  = ecsVelUvFromNdc(prevNdc);
    // RG16F 目标仅 xy 有意义（velocity.slang 同款整值写入，zw 被格式丢弃）。
    color = float4(curUv - prevUv, 0.0f, 0.0f);
}
