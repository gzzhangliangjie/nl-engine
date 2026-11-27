// ported from vi3itor/GameplayFootball data/media/shaders/ambient.frag (Apache-2.0)
// ported from vi3itor/GameplayFootball data/media/shaders/ambient.vert (Apache-2.0)
// GPF-RENDER M2：ambient pass（上游帧结构第 2 段）。ps = ambient.frag 逐字语义转录：
//   · 去饱和环境项 baseDesat=(r+g+b)/3 → base=desat*0.7+base*0.3 → *(0.9,1,1.2)*0.15
//   · SSAO 32 核 normal-oriented hemisphere（radius 0.18，tbn 由 noise 随机向量构造）
//   · rangeCheck 渐变衰减 + inside 判定、SSAO=1-SSAO/32 后 *1.5-0.5 clamp
//   · GetEdge 9 点（深度比 35× + 法线点积 0.5 阈值）
//   · 输出 stdout0=vec4(fragColor*SSAO,1) / stdout1.r=edge, stdout1.g=SSAO
// vs = ambient.vert 的全屏 quad（上游用 ortho 矩阵，本文件用 SV_VertexID 直接给 NDC，
// 等价且免传 ortho 矩阵——rt.slang vsRtPresent 同款角序）。
//
// 两处坐标系换算（非语义改变，逐条注明）：
//   ① 片元坐标：上游 gl_FragCoord（GL，y=0 在底）+ GL 纹理（y=0 在底）互相抵消；
//      D3D 的 SV_Position（y=0 在顶）+ D3D 纹理（y=0 在顶）同样互相抵消 →
//      texCoord 直接用 pos.xy / contextWH，不需翻转。
//   ② NDC z：上游 `depth*2-1` 把 [0,1] 采样值映射到 GL NDC z∈[-1,1]；引擎
//      perspectiveZO 的 NDC z 本来就是 [0,1]（core/src/camera.cpp:28），故直接传
//      depth。NDC y 因 SV_Position 向下、NDC 向上，需 1-2y（rt.slang:54 同式）；
//      **SSAO 循环里 samplePos 投影回 UV 时同理**——上游 `offset.xy*0.5+0.5` 是
//      GL 口径（NDC y 向上 + 纹理 v=0 在底，同向），D3D 的 v=0 在顶 → y 必须写
//      `0.5-ndc.y*0.5`。漏翻 = 采样点上下镜像 → 遮挡判定全部落空 → SSAO 恒 1。
//   ③ 线性化：`linear = cameraClip.y/(d - cameraClip.x)` 在上游对 GL 深度缓冲成立；
//      代数推导 D3D perspectiveZO 的同式（z_ndc=d, dist=B/(d-A)，A=f/(f-n)、
//      B=-fn/(f-n)）与上游 cameraClip 定义逐项相同（cameraClip.x=f/(f-n)、
//      cameraClip.y=fn/(n-f)）→ 公式原样保留。
//   ④ view 空间手性：引擎 lookAt 为右手系 look -Z（core/src/camera.cpp:40-63），
//      与 GL 一致 → `-viewPosition.z` 仍是正距离，符号原样保留。
//
// 寄存器：b0 = GpfAmbientConstants（volatile，每帧写）；t0 albedo / t1 normal /
// t2 depth / t3 aux / t4 noise / t5 SSAO kernel(32×float4) / s0 采样器。
// Vulkan：t→0、s→128、b→256、u→384（docs/SHADER-CONVENTIONS.md），无 vk::binding。

cbuffer GpfAmbientConstants : register(b0)
{
    float4x4 g_viewMatrix;
    float4x4 g_projectionMatrix;
    float4x4 g_inverseProjectionViewMatrix;   // inverse(projection * view)
    float4   g_context;                       // x=width y=height z=contextX w=contextY
    float4   g_cameraClip;                    // x=depthParamNear y=depthParamFar z=SSAO 开关
    // 上游 uniform vec3 SSAO_kernel[32]（CPU 端 GeneratePoissonKernel 生成，整进程不变）。
    // 走 b0 常量数组而非 StructuredBuffer：与上游 uniform 同形态，且免去 buffer
    // 初始态/跨列表跟踪（w 恒 0 占位，shader 只读 xyz）。
    float4   g_ssaoKernel[32];
    // 上游 map_noise 的 4×4 内容（同源 noise.png，CPU 端解码后随 b0 下发）。
    // **不用纹理**：实测该 4×4 纹理经「keepInitialState + 独立命令列表 writeTexture」
    // 上传后采样到的是未初始化显存（两次进程启动的 SSAO 结果不逐像素一致，edge/depth
    // 通道却完全一致 → 变量只在 noise 采样）。改常量数组后与 kernel 同形态，且与上游
    // 语义等价：上游 Point+Wrap 采样 `texCoord*(size/4)` 恒等于「按像素取 (px%4,py%4)」。
    float4   g_noiseVecs[16];
};

Texture2D<float4> g_mapAlbedo : register(t0);   // 上游 map_albedo（GBuffer Color0）
Texture2D<float4> g_mapNormal : register(t1);   // 上游 map_normal（GBuffer Color1）
Texture2D<float4> g_mapDepth  : register(t2);   // 上游 map_depth（共享 t0Depth_）
Texture2D<float4> g_mapAux    : register(t3);   // 上游 map_aux（GBuffer Color2）
SamplerState g_sampler : register(s0);

static const int SSAO_kernelSize = 32;   // 上游：32 是硬编码上限

// ---- portable from ambient.frag: GetEdge（9 点边缘检测，AA 用）----
float GetEdge(float2 pos)
{
    // 上游 offsets 先除 (contextWH * 0.001)、采样时再乘 0.001 → 净偏移恰为 1 像素。
    // 两级乘法逐字保留（不改写成 1/contextWH，避免浮点舍入路径变化）。
    float invW = 1.0f / (g_context.x * 0.001f);
    float invH = 1.0f / (g_context.y * 0.001f);
    float2 offsets[9];
    offsets[0] = float2(0.0f, 0.0f);
    offsets[1] = float2(-invW, -invH);   // round the clock ;)
    offsets[2] = float2(0.0f, -invH);
    offsets[3] = float2(invW, -invH);
    offsets[4] = float2(invW, 0.0f);
    offsets[5] = float2(invW, invH);
    offsets[6] = float2(0.0f, invH);
    offsets[7] = float2(-invW, invH);
    offsets[8] = float2(-invW, 0.0f);

    float depths[9];
    float3 normals[9];
    for (int i = 0; i < 9; ++i)
    {
        float d = g_mapDepth.Sample(g_sampler, pos + offsets[i] * 0.001f).x;
        depths[i] = g_cameraClip.y / (d - g_cameraClip.x);
        normals[i] = g_mapNormal.Sample(g_sampler, pos + offsets[i] * 0.001f).xyz;
    }

    float4 deltas1;
    float4 deltas2;
    deltas1.x = depths[1]; deltas1.y = depths[2]; deltas1.z = depths[3]; deltas1.w = depths[4];
    deltas2.x = depths[5]; deltas2.y = depths[6]; deltas2.z = depths[7]; deltas2.w = depths[8];

    deltas1 = abs(deltas1 - depths[0]);
    deltas2 = abs(depths[0] - deltas2);

    float4 minDeltas = max(min(deltas1, deltas2), 0.00001f);
    float4 maxDeltas = max(deltas1, deltas2);

    float4 depthResults = step(minDeltas * 35.0f, maxDeltas);

    deltas1.x = dot(normals[1], normals[0]);
    deltas1.y = dot(normals[2], normals[0]);
    deltas1.z = dot(normals[3], normals[0]);
    deltas1.w = dot(normals[4], normals[0]);
    deltas2.x = dot(normals[5], normals[0]);
    deltas2.y = dot(normals[6], normals[0]);
    deltas2.z = dot(normals[7], normals[0]);
    deltas2.w = dot(normals[8], normals[0]);
    deltas1 = abs(deltas1 - deltas2);

    float4 normalResults = step(0.5f, deltas1);
    float4 results = max(normalResults, depthResults);

    return (results.x + results.y + results.z + results.w) * 0.25f;
}

// ---- portable from ambient.frag: GetWorldPosition ----
float3 GetWorldPosition(float2 texCoord, float depth)
{
    // 见文件头 ②：GL 的 depth*2-1 → 引擎 perspectiveZO 的 depth 直接作 NDC z；
    // NDC y 需 1-2y（SV_Position 向下 / NDC 向上）。
    float2 ndcXY = float2(texCoord.x * 2.0f - 1.0f, 1.0f - texCoord.y * 2.0f);
    float4 projectedPos = float4(ndcXY, depth, 1.0f);
    float4 worldPosition = mul(g_inverseProjectionViewMatrix, projectedPos);
    worldPosition.xyz /= worldPosition.w;
    return worldPosition.xyz;
}

// ---- vs：ambient.vert 的全屏 quad（TriangleStrip 4 顶点，无顶点缓冲）----
struct GpfQuadOut
{
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;   // 仅调试需要；ps 用 SV_Position 算 texCoord
};

[shader("vertex")]
GpfQuadOut vsGpfQuad(uint vid : SV_VertexID)
{
    // 0:(-1,-1) 1:(1,-1) 2:(-1,1) 3:(1,1)（rt.slang vsRtPresent 同角序）
    float2 p = float2((vid == 1 || vid == 3) ? 1.0f : -1.0f,
                      (vid >= 2) ? 1.0f : -1.0f);
    GpfQuadOut o;
    o.position = float4(p, 0.0f, 1.0f);
    o.uv = float2(p.x * 0.5f + 0.5f, 0.5f - p.y * 0.5f);
    return o;
}

struct GpfAmbientOut
{
    float4 accum    : SV_Target0;   // 上游 stdout0 = vec4(fragColor * SSAO, 1)
    float4 modifier : SV_Target1;   // 上游 stdout1.r = edge, stdout1.g = SSAO
};

// ---- ps：ambient.frag main() 逐字 ----
[shader("pixel")]
GpfAmbientOut psGpfAmbient(GpfQuadOut input)
{
    // 上游：vec2 texCoord = gl_FragCoord.xy; -= contextXY; /= contextWH
    //（见文件头 ①，D3D 下直接取 SV_Position 等价）
    float2 texCoord = input.position.xy;
    texCoord.x -= g_context.z;
    texCoord.y -= g_context.w;
    texCoord.x /= g_context.x;
    texCoord.y /= g_context.y;

    float depth = g_mapDepth.Sample(g_sampler, texCoord).x;

    float3 worldPosition = GetWorldPosition(texCoord, depth);

    float3 base = g_mapAlbedo.Sample(g_sampler, texCoord).xyz;

    const float brightness = 0.15f;

    // blueish tint + brightness
    float3 baseDesaturated = float3((base.r + base.g + base.b) / 3.0f);
    base = baseDesaturated * 0.7f + base * 0.3f;
    base *= float3(0.9f, 1.0f, 1.2f) * brightness;

    // screen space ambient occlusion
    // normal-oriented hemisphere method, (c) john chapman
    const float SSAO_radius = 0.18f;

    float3 normal = g_mapNormal.Sample(g_sampler, texCoord).xyz;
    float SSAO = 0.0f;

    float3 viewPosition = mul(g_viewMatrix, float4(worldPosition, 1.0f)).xyz;
    float3 viewNormal = mul(g_viewMatrix, float4(normal, 0.0f)).xyz;

    // 上游：`g_mapNoise.Sample(texCoord * float2(w/4, h/4))`，Point + Wrap。
    // texCoord 已归一化 → texCoord*(w/4) = px/4，再乘 4 texel 取整 = px%4。故等价于
    // 直接按像素索引取常量（见 g_noiseVecs 注释）。
    int2 pixIdx = int2(input.position.xy) & 3;
    float3 randomVec = -g_noiseVecs[pixIdx.y * 4 + pixIdx.x].xyz * 2.0f - 1.0f;
    float3 tangent = normalize(randomVec - viewNormal * dot(randomVec, viewNormal));
    float3 bitangent = cross(viewNormal, tangent);
    float3x3 tbn = float3x3(tangent, bitangent, viewNormal);

    for (int i = 0; i < SSAO_kernelSize; ++i)
    {
        // get sample position in viewspace coords
        float3 samplePos = mul(tbn, g_ssaoKernel[i].xyz);
        samplePos = viewPosition + samplePos * SSAO_radius;

        // sample position to projection space
        // 上游 `offset.xy*0.5+0.5` 是 GL 口径（NDC y 向上 + 纹理 v=0 在底，两者同向
        // → 直接 +0.5）。D3D 的纹理 v=0 在顶、NDC y 仍向上 → y 分量必须反号
        // （GetWorldPosition 的 `1-2y` 是同一换算的另一侧），见文件头 ②。
        float4 offset = mul(g_projectionMatrix, float4(samplePos, 1.0f));
        offset.xy /= offset.w;
        offset.x = offset.x * 0.5f + 0.5f;
        offset.y = 0.5f - offset.y * 0.5f;

        float sampleDepth = g_mapDepth.Sample(g_sampler, offset.xy).x;
        // convert from non-linear [0..1] to linear [near .. far]
        sampleDepth = g_cameraClip.y / (sampleDepth - g_cameraClip.x);

        // falloff after radius（上游注释：gradual falloff version）
        float rangeCheckFalloff = clamp((SSAO_radius - abs(-viewPosition.z - sampleDepth) * 0.5f) / SSAO_radius,
                                        0.0f, 1.0f);
        // if actual fragment's depth is behind sample position, do not count
        float rangeCheckInside = (sampleDepth < -samplePos.z) ? 1.0f : 0.0f;

        SSAO += rangeCheckFalloff * rangeCheckInside;
    }
    SSAO /= SSAO_kernelSize * 1.0f;
    SSAO = 1.0f - SSAO;
    SSAO = SSAO * 1.5f - 0.5f;   // exaggerate effect（上游该行生效，其余两行注释掉）
    SSAO = clamp(SSAO, 0.0f, 1.0f);
    // M2 验收开关：上游关 SSAO 的方式是在这里写死 `SSAO = 1;`（源码中注释掉的那行）。
    // 本仓做成运行时 uniform（g_cameraClip.z），缺省 1 = 恒等。lerp 而非 if，避免分支。
    SSAO = lerp(1.0f, SSAO, g_cameraClip.z);

    // self-illumination
    float4 aux = g_mapAux.Sample(g_sampler, texCoord);
    float self_illumination = aux.w;

    float3 fragColor = clamp(base * (1.0f + self_illumination), 0.0f, 1.0f);

    GpfAmbientOut output;
    output.accum = float4(fragColor * SSAO, 1.0f);
    output.modifier = float4(GetEdge(texCoord), SSAO, 0.0f, 0.0f);
    return output;
}
