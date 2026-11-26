// M-MS0：mesh shader 硬件光栅分支（旗标 --mesh-raster，缺省关）。
// 一份 .slang 双目标（SPIR-V + DXIL lib_6_6），双入口：
//   msVisRaster   : 每 group = 1 簇，每 thread = 1 三角，硬件 mesh 光栅；
//                   PS 与软件光栅同款 u64 atomicMin 写 vis buffer。
//   psVisRasterMs : 与 visbuf.slang::psVisRaster 逐字同式（占位 SV_Target +
//                   visPack + InterlockedMin）——对拍 = 数值口径完全一致。
//
// 对拍基线 = visbuf.slang 软件光栅链（vsVisRaster/psVisRaster，M7.0 冻结）。
// 打包格式以 visbuf_common.slangh 为唯一权威（u64：[63..32] deviceZ 位图 +
// [31..8] clusterId + [7..0] triId；clear = VIS_EMPTY）。同一簇集合、同一打包
// 函数、同一 atomicMin 语义 → 两条光栅路径的 vis buffer 可逐 u64 对拍。
//
// 三处参考对照：
//   bevy visibility_buffer_hardware_raster.wesl —— u64 打包（depth<<32|ids）+
//   「硬件光栅」思路（VS/FS 形态，非 mesh shader；本仓硬件分支走 NVRHI
//   MeshletPipeline，DX12 DispatchMesh / VK VK_EXT_mesh_shader）。
//   visbuf.slang —— 打包与语义基线（抄自家，逐字同式）。
//   visbuf_common.slangh —— 打包 SINGLE SOURCE OF TRUTH。
//
// 与 vsVisRaster 的语义差（对拍等价性）：
//   1) 顶点复用：DX12 mesh 输出上限 256 顶点/组（声明 64 = kMeshletMaxVertices
//      全工程唯一出处），不能每三角输出 3 个独立顶点（128 tri × 3 = 384）。
//      组内 groupshared InterlockedMax 求最大簇内局部顶点号 → 顶点槽 = 局部号
//      去重输出（localIndices 本身就是簇内局部号，天然去重）；indices 直接引用
//      局部号。SV_Position 恒等（同一顶点同一 MVP），插值结果不变。
//   2) NaN 裁剪口径：vsVisRaster 用 padding 三角坐标 NaN 丢弃；mesh 路径按
//      triCount 天然只 emit 有效三角，无 padding 问题。
//   3) 水体位移：M-WAT1 同款（NL_WATER_MATERIAL_ID 簇 → Gerstner 位移后变换），
//      与软件路径逐字节同式。
//
// Resource registers（§2.7：与 visRasterLayout_ 完全同构，复用同一 BindingSet）：
//   b0 SceneConstants (160B) / b1 VisConstants (16B) / b2 WaterConstants (352B)
//   t1..t4 = vertexPool / localIndices / clusterMeta / visibleList（与 visbuf 同）
//   u0 = vis buffer UAV（raster PS atomicMin 写）
// SPIR-V 绑定平移：b→256, t→0, s→128, u→384；DXIL 用各自 slot。
// DXIL 目标：mesh 入口必须 lib profile（CMake 对 stage=mesh 注入 -profile lib_6_6）
// + 显式 SetMeshOutputCounts（dxc 校验，缺调用 = 编译失败，slangc 实测）。

#include "visbuf_common.slangh"
#include "water_common.slangh"

cbuffer SceneConstants : register(b0)
{
    float4x4 g_mvp;
    float4x4 g_model;
    float4   g_lightDir;
    float4   g_options;
}

cbuffer VisConstants : register(b1)
{
    float4 g_visParams;   // (width, height, vizMode, unused)——PS 读宽高
}

// M-WAT1：水体 VS 位移——布局规范见 water_common.slangh 头注；仅 msVisRaster 读。
cbuffer WaterConstants : register(b2)
{
    float4 g_wcA[8];   // (D.x, D.y, A, k) × 8 波
    float4 g_wcB[8];   // (omega, Q, 0, 0) × 8 波
    float4 g_wcC;      // (time, baseColor.rgb)
    float4 g_wcD;      // (ambient, specPow, specGain, maxAmp)
}

StructuredBuffer<float> g_vertexPool   : register(t1);
StructuredBuffer<uint>  g_localIndices : register(t2);
StructuredBuffer<uint>  g_clusterMeta  : register(t3);
StructuredBuffer<uint>  g_visibleList  : register(t4);

RWStructuredBuffer<uint64_t> g_visUAV : register(u0);

static const uint kMsMaxTri   = 128u;   // kMeshletMaxTriangles（meshlet.hpp 全工程唯一出处）
static const uint kMsMaxVert  = 64u;    // kMeshletMaxVertices（meshlet.hpp 全工程唯一出处）

struct MSVertex
{
    float4 position : SV_Position;
    nointerpolation uint clusterId    : CLUSTERID;
    nointerpolation uint triInCluster : TRIID;
};

struct MSPayload
{
    float dummy;   // 本 pass 无 per-group 载荷，占位
};

groupshared uint sMaxLocal;   // 组内最大簇内局部顶点号（去重输出窗口）

// vsVisRaster 顶点拉取 + M-WAT1 Gerstner 位移的同源实现：
//   gv → vertexPool 8 float/顶点取 pos；水体伪 cluster（meta 槽 3 =
//   NL_WATER_MATERIAL_ID）先位移后变换，与 vsVisRaster 逐式一致。
float3 msVertexPos(uint gv, uint metaBase)
{
    const uint b = gv * 8u;                     // 8 float / 顶点
    float3 pos = float3(g_vertexPool[b + 0u], g_vertexPool[b + 1u], g_vertexPool[b + 2u]);
    if (g_clusterMeta[metaBase + 3u] == NL_WATER_MATERIAL_ID)
    {
        float3 disp;
        waterGerstner(pos.xz, g_wcC.x, g_wcA, g_wcB, disp);
        pos += disp;
    }
    return pos;
}

[shader("mesh")]
[outputtopology("triangle")]
[numthreads(kMsMaxTri, 1, 1)]
void msVisRaster(
    uint3 tid : SV_GroupID,
    uint  t   : SV_GroupThreadID,
    in payload MSPayload pl,
    OutputVertices<MSVertex, kMsMaxVert> outVerts,
    OutputIndices<uint3, kMsMaxTri> outIdx)
{
    if (t == 0u) sMaxLocal = 0u;
    GroupMemoryBarrierWithGroupSync();

    const uint clusterId  = g_visibleList[tid.x];
    const uint metaBase   = clusterId * 4u;
    const uint vertexBase = g_clusterMeta[metaBase + 0u];
    const uint triCount   = g_clusterMeta[metaBase + 1u];
    const uint localBase  = g_clusterMeta[metaBase + 2u];

    const bool active = t < triCount;
    uint  li0 = 0u, li1 = 0u, li2 = 0u;
    float3 pos0 = float3(0.0f, 0.0f, 0.0f);
    float3 pos1 = float3(0.0f, 0.0f, 0.0f);
    float3 pos2 = float3(0.0f, 0.0f, 0.0f);
    if (active)
    {
        li0 = g_localIndices[localBase + t * 3u + 0u];
        li1 = g_localIndices[localBase + t * 3u + 1u];
        li2 = g_localIndices[localBase + t * 3u + 2u];
        pos0 = msVertexPos(vertexBase + li0, metaBase);
        pos1 = msVertexPos(vertexBase + li1, metaBase);
        pos2 = msVertexPos(vertexBase + li2, metaBase);
        // 组内去重窗口：最大局部号 + 1 = 顶点输出数（≤ kMsMaxVert，格式上限保证）。
        InterlockedMax(sMaxLocal, max(li0, max(li1, li2)));
    }
    GroupMemoryBarrierWithGroupSync();

    // SetMeshOutputCounts：全线程同值调用（triCount/vertCount 均为 group-uniform）。
    // DXIL 侧 dxc 校验缺此调用即编译失败（M-MS0 slangc 实测）；SPIR-V 侧由
    // Slang 映射到 Emit 语义，无显式计数。
    const uint vertCount = (triCount > 0u) ? (sMaxLocal + 1u) : 0u;
    SetMeshOutputCounts(vertCount, triCount);

    if (active)
    {
        // 顶点槽 = 簇内局部号（去重）：同一簇内共享顶点只输出一次。
        outVerts[li0] = MSVertex(mul(g_mvp, float4(pos0, 1.0f)), clusterId, t);
        outVerts[li1] = MSVertex(mul(g_mvp, float4(pos1, 1.0f)), clusterId, t);
        outVerts[li2] = MSVertex(mul(g_mvp, float4(pos2, 1.0f)), clusterId, t);
        outIdx[t] = uint3(li0, li1, li2);
    }
}

// ============================================================================
// 光栅 PS：与 visbuf.slang::psVisRaster 逐字同式（占位色 / visPack /
// InterlockedMin / 边界哨）。独成入口（visbuf.slang 一个字节不动——冻结产物
// 零扰动，M15.1 拆双入口同款纪律）。SV_Position 插值链路对 mesh 输出顶点与
// 软件路径 VS 输出等价（同一几何同一 MVP）。
// ============================================================================
struct PSVisMsInput
{
    float4 position : SV_Position;
    nointerpolation uint clusterId    : CLUSTERID;
    nointerpolation uint triInCluster : TRIID;
};

void psVisRasterMs(PSVisMsInput input, out float4 color : SV_Target)
{
    const uint2 pixel  = uint2(input.position.xy);
    const uint  width  = uint(g_visParams.x);
    const uint  height = uint(g_visParams.y);
    if (pixel.x < width && pixel.y < height)
    {
        const uint64_t v = visPack(input.clusterId, input.triInCluster, input.position.z);
        InterlockedMin(g_visUAV[visIndex(pixel, width)], v);
    }
    color = float4(0.015f, 0.02f, 0.03f, 1.0f);
}
