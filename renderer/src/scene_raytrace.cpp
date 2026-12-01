// ============================================================================
// scene_raytrace.cpp — M-RF0（REFACTOR-PLAN，2026-12-01）：从 scene.cpp 按子系
// 统拆出。内容 = RT 调试链——BLAS/TLAS（静态/cluster/城市）构建与 poll、TLAS
// probe、initRt/drawRt（compute RayQuery 调试射线 + 呈现）、共享深度 setter。
// 纯机械搬移，零行为变化；类不拆（成员声明仍在 scene.hpp）。
#include "scene.hpp"
#include "backend.hpp"       // readFileBytes（两后端共用的字节码读取）

#include "nl/math/math.hpp"  // M8.2：inverseMat4（drawRt 射线生成）
#include "nl/core/log.hpp"
#include "nl/core/paths.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace nl::renderer::detail {
bool Scene::initBlas(nvrhi::IDevice* device, const nl::core::NMeshData& nm,
                     const char* assetName, std::string& outError) {
    if (blasReady_) return true;   // initCull→initVisbuf / initDag→initHiz 双入口去重
    blasTimer_.setLabel("blas");   // resolve 日志标明这是 BLAS 构建实例（默认 label 会撞 "frame"）
    if (!nm.fallbackPresent || nm.fallbackVertices.empty() || nm.fallbackIndices.empty()) {
        // 无 fallback 段非错误：cull 模式吃 v1 base 资产、visbuf 吃 Suzanne-materials
        // （只有 NSUB 段），都不建。dag/hiz 模式 levels[0] 恒为 v3 lod0（带 NFLB）。
        nl::core::log::infoCh("scene", "blas: no fallback section in ", assetName,
                            " — skipped (S8 BLAS needs a v3 lod0 with 'NFLB')");
        return true;
    }

    // 1. fallback 几何 build-input 缓冲（Vulkan 侧需要
    //    ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY usage，由 NVRHI 按
    //    isAccelStructBuildInput 映射；DX12 靠状态跟踪）。
    const std::uint32_t vertexCount = static_cast<std::uint32_t>(nm.fallbackVertices.size());
    const std::uint32_t indexCount  = static_cast<std::uint32_t>(nm.fallbackIndices.size());
    nvrhi::BufferDesc vbDesc;
    vbDesc.byteSize = nm.fallbackVertices.size() * sizeof(nl::core::MeshVertex);   // 32B/顶点
    vbDesc.setIsAccelStructBuildInput(true);
    vbDesc.debugName = "BlasFallbackVB";
    blasVB_ = device->createBuffer(vbDesc);
    nvrhi::BufferDesc ibDesc;
    ibDesc.byteSize = nm.fallbackIndices.size() * sizeof(std::uint32_t);
    ibDesc.setIsAccelStructBuildInput(true);
    ibDesc.debugName = "BlasFallbackIB";
    blasIB_ = device->createBuffer(ibDesc);
    if (!blasVB_ || !blasIB_) {
        outError = "createBuffer failed for BLAS fallback geometry"; return false;
    }

    // 2. createAccelStruct：BLAS 尺寸由 NVRHI 内部按 geometry 描述符自算
    // （无用户侧 scratch 容量查询，S8-PLAN 预研 §1）；build 时必须传同一描述符。
    // flags = PreferFastTrace（静态场景，UE/bevy/Carrot 三处口径一致）；
    // AllowCompaction 不加——RTXMU 缺失时 API 是 no-op 且校验层会告警（预研 §1）。
    nvrhi::rt::GeometryDesc geometry;
    geometry.geometryData.triangles
        .setVertexBuffer(blasVB_)
        .setVertexFormat(nvrhi::Format::RGB32_FLOAT)       // position 在 32B 交错布局偏移 0
        .setVertexStride(sizeof(nl::core::MeshVertex))
        .setVertexCount(vertexCount)
        .setIndexBuffer(blasIB_)
        .setIndexFormat(nvrhi::Format::R32_UINT)
        .setIndexCount(indexCount);
    nvrhi::rt::AccelStructDesc asDesc;
    asDesc.addBottomLevelGeometry(geometry);
    asDesc.setBuildFlags(nvrhi::rt::AccelStructBuildFlags::PreferFastTrace);
    asDesc.setDebugName("BlasFallback");
    blas_ = device->createAccelStruct(asDesc);
    if (!blas_) {
        // 设备不支持 RT（无 DXR / 无 VK_KHR_acceleration_structure）：跳过不拦路，
        // 既有渲染路径零扰动；真几何错误会在 DX12 校验层报 Error 由 drainMessages 统计。
        nl::core::log::warnCh("scene", "blas: createAccelStruct failed for ", assetName,
                            " — ray tracing unsupported? BLAS skipped");
        return true;
    }

    // 3. 上传 + build 同命令列表（M8.0 实测教训：跨列表上传 + setPermanentBufferState
    // 在 DX12 debug layer 下执行期 RaiseException(0x87d)——build-input 缓冲物理状态
    // 未真正转换，被判定 CORRUPTION。同列表内显式 setBufferState 转换后状态跟踪与
    // 物理 barrier 一致，问题消失）。NVRHI 校验层要求 AS build 记录在 Compute 能力级
    // 列表（Graphics 队列列表满足 requireType 判定）；scratch 由列表内建 manager
    // 分配；一次性提交异步执行，不 CPU 等待（S8-PLAN 底线）。
    nvrhi::CommandListHandle cmd = device->createCommandList();
    cmd->open();
    cmd->beginTrackingBufferState(blasVB_, nvrhi::ResourceStates::CopyDest);
    cmd->writeBuffer(blasVB_, nm.fallbackVertices.data(),
                     nm.fallbackVertices.size() * sizeof(nl::core::MeshVertex));
    cmd->setBufferState(blasVB_, nvrhi::ResourceStates::AccelStructBuildInput);
    cmd->beginTrackingBufferState(blasIB_, nvrhi::ResourceStates::CopyDest);
    cmd->writeBuffer(blasIB_, nm.fallbackIndices.data(),
                     nm.fallbackIndices.size() * sizeof(std::uint32_t));
    cmd->setBufferState(blasIB_, nvrhi::ResourceStates::AccelStructBuildInput);
    if (blasTimer_.ensure(device)) blasTimer_.begin(cmd);
    cmd->buildBottomLevelAccelStruct(blas_, &geometry, 1,
                                     nvrhi::rt::AccelStructBuildFlags::PreferFastTrace);
    blasTimer_.end(cmd);
    // 列末态 = 永久态（静态场景，缓冲此后恒为 build-input；M8.1 TLAS 直接引用）。
    cmd->setPermanentBufferState(blasVB_, nvrhi::ResourceStates::AccelStructBuildInput);
    cmd->setPermanentBufferState(blasIB_, nvrhi::ResourceStates::AccelStructBuildInput);
    cmd->close();
    device->executeCommandList(cmd);
    // ⚠️ 0x87d 族第二坑（M8.1 实测）：NVRHI DX12 的 DXR scratch manager 是命令列表
    // 对象的成员，AS build 的 scratch chunk（DEFAULT 堆 GPU 内存）随列表句柄析构
    // 而 final-release。若此刻 build ECL 还在飞行，debug layer 记 CORRUPTION #921
    // （OBJECT_DELETED_WHILE_STILL_IN_USE，OutputDebugString 才可见、InfoQueue 不
    // 落地）；之后帧内新 build 分配 scratch 时分配器复用该页 → GPU 写入与飞行中
    // ECL 重叠 → 帧 3（首个复用 chunk 的 ECL）执行期 fail-fast、exit 125。M8.0 就
    // 埋着这颗雷，只因当时帧路径无 AS build 未引爆。init 一次性路径 CPU 等待可
    // 忽略，不违反 S8「不逐帧等待」底线。
    device->waitForIdle();

    blasReady_ = true;
    blasTriangleCount_ = indexCount / 3;
    nl::core::log::infoCh("scene", "blas built: ", assetName, " | vertices=", vertexCount,
                        " triangles=", blasTriangleCount_, " (build ms via GPU timer)");

    // M8.1：BLAS 就位后建 TLAS（每帧全量 rebuild 的实例引用目标）。失败不拦路，
    // 与 BLAS skip 同口径（设备不支持 RT 的机器渲染照常）。
    std::string tlasErr;
    if (!initTlas(device, tlasErr)) { outError = tlasErr; return false; }
    return true;
}

void Scene::pollBlasTimer(nvrhi::IDevice* device, HudFrame* hud) {
    if (!blasReady_ || !hud || !device) return;
    // 与 pollCullTimer 同纪律：必须在 hud_.build() 之前调用。一次性构建：resolve
    // 一次后 blasBuildMs_ 恒定。deterministic 只挡 HUD 写回（截图基线稳定），
    // resolve 本身照跑——GpuTimer 的 resolvedOnce_ 日志在截图 run 的 log 里也落
    // 一条真实构建毫秒数，作 M8.0 的机器可读证据。
    if (blasTimer_.available()) {
        float ms = 0.0f;
        if (blasTimer_.poll(ms)) blasBuildMs_ = ms;
        if (!hud->deterministic) hud->blasMs = blasBuildMs_;
    }
    hud->blasTriangleCount = blasTriangleCount_;
    hud->blasTimingAvailable = blasTimer_.available();

    // M13.0：per-cluster BLAS 证据字段（仅 --cluster-blas 成功后非零，其余模式
    // 一像素不动）。inputMB 是 slab 实际字节（几何决定量，deterministic 也照写）；
    // estMB 是 AS 上界估算（NVRHI 不暴露真实尺寸）；ms 与 BLAS 行同口径只在
    // 非确定性 HUD 显示。
    if (clusterBlasReady_) {
        if (clusterBlasTimer_.ensure(device)) {
            float ms = 0.0f;
            if (clusterBlasTimer_.poll(ms)) clusterBlasBuildMs_ = ms;
            if (!hud->deterministic) hud->clusterBlasMs = clusterBlasBuildMs_;
            hud->clusterBlasTimingAvailable = true;
        }
        hud->clusterBlasCount = clusterBlasCount();
        hud->clusterBlasTriangles = clusterBlasTriangleCount_;
        hud->clusterBlasInputMB = static_cast<double>(clusterBlasInputBytes_) / (1024.0 * 1024.0);
        hud->clusterBlasEstMB = static_cast<double>(clusterBlasEstBytes_) / (1024.0 * 1024.0);
    }
}

// ---- M13.0（S13）：per-cluster BLAS 预建（S13-PLAN M13.0；viewer --cluster-blas）----
// 三处口径（2026-11-13 定向实读）：
//   Carrot ClusterManager/RaytracingScene：可见组 readback 下一帧 CPU 消费 →
//     per-group 惰性建 BLAS 缓存常驻（ClusterCompressed 几何）——对象粒度粗一
//     层，但「簇几何自身建 BLAS、按 id 索引、常驻」与本里程碑同构；
//   bevy_solari blas.rs：BLAS per mesh asset 常驻 HashMap + compaction 队列；
//   UE NaniteRayTracing.cpp：per-resource BLAS（r.RayTracing.Nanite.LODBias 选
//     层）+ AuxiliaryData 命中回簇 + 64MB BLAS 缓存池。
// 本里程碑按 S13-PLAN 拍板走「每簇预建、全部常驻」（plan 坑注记：万级内存超限
// 先裁粗层，M13.1 聚合阶段按实测再拍）。全部簇共享两块 build-input slab，每簇
// geometry 用 vertexOffset/indexOffset 引用窗口（NVRHI GeometryTriangles 支持，
// nvrhi.h:1590-1593）——万级簇只有 2 个 device buffer，AccelStruct 对象数 =
// 簇数。内存口径双记账：inputBytes = slab 实际字节（确定值）；estBytes = AS 上
// 界估算（公式 tri×64B 叶上界 + 512B 头/实例开销；NVRHI IAccelStruct 无尺寸
// 查询接口，真实值拿不到，估算只作量级参考、deterministic 也恒定）。
bool Scene::initClusterBlas(nvrhi::IDevice* device,
                            const nl::core::NMeshData* levels, std::size_t levelCount,
                            std::string& outError) {
    if (clusterBlasReady_) return true;
    if (!levels || levelCount == 0) { outError = "cluster-blas: no levels"; return false; }

    // 1. 展开专用 build-input slab（CPU 侧）：
    //    VB：逐层把 nm.vertices 的 pos（头 12B）原样拷贝——簇顶点在 .nmesh 里已
    //        去重，meshlet.vertexOffset/vertexCount 即该簇专用窗口；
    //    IB：每簇 3×triangleCount 个 u32（u8 局部索引 0..63 原值展开——plan 里
    //        「重展开成完整三角形」在此即 u8→u32 格式转换，无需顶点重排）。
    std::vector<float> vb;    // pos-only 3 float/顶点
    std::vector<std::uint32_t> ib;
    std::vector<std::uint32_t> clusterVertexBase, clusterVertexCount,
                               clusterIndexBase, clusterIndexCount;
    std::uint32_t triTotal = 0;
    for (std::size_t li = 0; li < levelCount; ++li) {
        const nl::core::NMeshData& nm = levels[li];
        const std::uint32_t vbBase = static_cast<std::uint32_t>(vb.size() / 3);
        for (const auto& mv : nm.vertices)
            vb.insert(vb.end(), {mv.pos[0], mv.pos[1], mv.pos[2]});
        for (const auto& m : nm.meshlets) {
            clusterVertexBase.push_back(vbBase + m.vertexOffset);
            clusterVertexCount.push_back(m.vertexCount);
            clusterIndexBase.push_back(static_cast<std::uint32_t>(ib.size()));
            const std::size_t base = m.triangleOffset;
            for (std::uint32_t t = 0; t < m.triangleCount; ++t)
                for (int k = 0; k < 3; ++k)
                    ib.push_back(nm.triangles[base + t * 3 + static_cast<std::uint32_t>(k)]);
            clusterIndexCount.push_back(m.triangleCount * 3);
            triTotal += m.triangleCount;
        }
    }
    const std::size_t blasCount = clusterIndexBase.size();
    if (blasCount == 0 || vb.empty() || ib.empty()) {
        outError = "cluster-blas: no cluster geometry in asset chain";
        return false;
    }
    const std::uint64_t vbBytes = vb.size() * sizeof(float);
    const std::uint64_t ibBytes = ib.size() * sizeof(std::uint32_t);

    // 2. GPU 资源：两块共享 build-input 缓冲 + 逐簇 AccelStruct（尺寸 NVRHI
    //    自算，S8-PLAN 预研 §1：无用户侧 scratch 容量查询）。
    nvrhi::BufferDesc vbDesc;
    vbDesc.byteSize = vbBytes;
    vbDesc.setIsAccelStructBuildInput(true);
    vbDesc.debugName = "ClusterBlasVB";
    clusterBlasVB_ = device->createBuffer(vbDesc);
    nvrhi::BufferDesc ibDesc;
    ibDesc.byteSize = ibBytes;
    ibDesc.setIsAccelStructBuildInput(true);
    ibDesc.debugName = "ClusterBlasIB";
    clusterBlasIB_ = device->createBuffer(ibDesc);
    if (!clusterBlasVB_ || !clusterBlasIB_) {
        outError = "createBuffer failed for cluster BLAS slabs";
        return false;
    }

    std::vector<nvrhi::rt::GeometryDesc> geometries(blasCount);
    clusterBlas_.resize(blasCount);
    for (std::size_t c = 0; c < blasCount; ++c) {
        geometries[c].geometryData.triangles
            .setVertexBuffer(clusterBlasVB_)
            .setVertexFormat(nvrhi::Format::RGB32_FLOAT)
            .setVertexStride(12)
            .setVertexOffset(clusterVertexBase[c] * 12ull)
            .setVertexCount(clusterVertexCount[c])
            .setIndexBuffer(clusterBlasIB_)
            .setIndexFormat(nvrhi::Format::R32_UINT)
            .setIndexOffset(clusterIndexBase[c] * sizeof(std::uint32_t))
            .setIndexCount(clusterIndexCount[c]);
        nvrhi::rt::AccelStructDesc asDesc;
        asDesc.addBottomLevelGeometry(geometries[c]);
        asDesc.setBuildFlags(nvrhi::rt::AccelStructBuildFlags::PreferFastTrace);
        asDesc.setDebugName("ClusterBlas");
        clusterBlas_[c] = device->createAccelStruct(asDesc);
        if (!clusterBlas_[c]) {
            // 首个即失败 = 设备不支持 RT：与 blas_ skip 同口径，不拦路不置 ready。
            nl::core::log::warnCh("scene", "cluster-blas: createAccelStruct failed at cluster ",
                                c, " — ray tracing unsupported? cluster BLAS skipped");
            clusterBlas_.clear();
            return true;
        }
    }

    // 3. 上传 + 逐簇 build 分块提交（M8.0 同款纪律：上传/setBufferState/build/
    //    setPermanentBufferState 同列表；块间 waitForIdle 防 scratch chunk 随列表
    //    析构与飞行 ECL 重叠——M8.1 0x87d 第二坑同款）。⚠️ 必须分块：单列表塞
    //    43k 次 build（OcclScene1M 实测）GPU 耗时超 DX12 TDR 2s 阈值 →
    //    0x887a0005 DEVICE_REMOVED 间歇性杀进程（verify 首轮 timer 检查无输出
    //    即此因）；2048/块 ≈ 160ms 远离阈值，init 期一次性开销不变。
    constexpr std::size_t kBuildChunk = 2048;
    for (std::size_t chunkStart = 0; chunkStart < blasCount; chunkStart += kBuildChunk) {
        const std::size_t chunkEnd = std::min(chunkStart + kBuildChunk, blasCount);
        const bool firstChunk = chunkStart == 0;
        const bool lastChunk = chunkEnd == blasCount;
        nvrhi::CommandListHandle cmd = device->createCommandList();
        clusterBlasTimer_.setLabel("clusterblas");   // 默认 label 会撞 "frame"（blasTimer_ 同款坑）
        cmd->open();
        if (firstChunk) {
            cmd->beginTrackingBufferState(clusterBlasVB_, nvrhi::ResourceStates::CopyDest);
            cmd->writeBuffer(clusterBlasVB_, vb.data(), vbBytes);
            cmd->setBufferState(clusterBlasVB_, nvrhi::ResourceStates::AccelStructBuildInput);
            cmd->beginTrackingBufferState(clusterBlasIB_, nvrhi::ResourceStates::CopyDest);
            cmd->writeBuffer(clusterBlasIB_, ib.data(), ibBytes);
            cmd->setBufferState(clusterBlasIB_, nvrhi::ResourceStates::AccelStructBuildInput);
            // M13.0 分块修正：permanent 态必须在首块（上传列表内）落定——非永久
            // setBufferState 只活在本列表，chunk 2+ 的新列表对缓冲先验状态不可知
            // （NVRHI 校验层 Unknown prior state → 后续 build 无 barrier → GPU
            // hazard 实测 Device Removed）。permanent 态跨列表感知，物理状态此后
            // 恒为 build-input，与 M8.0 单列表纪律不冲突（上传+转换+首批 build 同
            // 列表，0x87d 教训原样满足）。
            cmd->setPermanentBufferState(clusterBlasVB_, nvrhi::ResourceStates::AccelStructBuildInput);
            cmd->setPermanentBufferState(clusterBlasIB_, nvrhi::ResourceStates::AccelStructBuildInput);
            if (clusterBlasTimer_.ensure(device)) clusterBlasTimer_.begin(cmd);
        }
        for (std::size_t c = chunkStart; c < chunkEnd; ++c) {
            cmd->buildBottomLevelAccelStruct(clusterBlas_[c], &geometries[c], 1,
                                             nvrhi::rt::AccelStructBuildFlags::PreferFastTrace);
        }
        if (lastChunk) {
            clusterBlasTimer_.end(cmd);
        }
        cmd->close();
        device->executeCommandList(cmd);
        device->waitForIdle();
    }

    clusterBlasReady_ = true;
    clusterBlasTriangleCount_ = static_cast<int>(triTotal);
    clusterBlasInputBytes_ = vbBytes + ibBytes;
    // AS 上界估算：tri×64B（DX12 叶节点压缩前上界口径）+ 512B/BLAS 头与实例段。
    clusterBlasEstBytes_ = triTotal * 64ull + blasCount * 512ull;
    nl::core::log::infoCh("scene", "cluster-blas: built ", blasCount,
                        " blas | tri=", triTotal,
                        " | inputBytes=", clusterBlasInputBytes_,
                        " | estBytes=", clusterBlasEstBytes_,
                        " (build ms via GPU timer)");

    // M13.1（拍板 A）：TLAS 直挂每可见簇一实例——容量随簇规模换装。initBlas
    // 早段可能已建 16 实例 TLAS（fallback 资产）或压根没建（无 fallback 资产，
    // 如 Suzanne.nmesh）；此刻仍在 init 期、TLAS 尚无任何帧引用，重建安全。
    // 失败不拦路（initTlas skip 同口径：无 RT 设备渲染照常）。
    tlas_ = nullptr;
    tlasReady_ = false;
    std::string tlasErr;
    initTlas(device, tlasErr);
    return true;
}

// ---- M8.1（S8.1）：TLAS 每帧全量 rebuild（S8-PLAN M8.1；D-S8-1 拍板 = UE 口径）----
// 三处口径：UE FRayTracingScene::Build 每帧无条件 rebuild（RayTracingScene.cpp，
// 无 dirty/update 分支）；Carrot update+冷却（留作升级项）；bevy 双缓冲 TLAS。
// 实例填充拍板 = CPU 组装 rt::InstanceDesc 数组 + buildTopLevelAccelStruct（CPU
// 变体，NVRHI 内部管 staging 上传；S8-PLAN 预研 §1 签名表）。
bool Scene::initTlas(nvrhi::IDevice* device, std::string& outError) {
    // 现阶段 TLAS 所有失败路径都走 skip 不拦路（outError 留给未来硬错误：如
    // TLAS 容量超限类几何错误），参数保留签名对称性。
    (void)outError;
    if (tlasReady_) return true;
    // M13.1（拍板 A）：cluster BLAS 也能当 TLAS 引用目标——无 fallback 资产
    // （Suzanne.nmesh）在 --cluster-blas 下不再跳过；容量 = 簇数（每可见簇一实例）。
    if ((!blasReady_ || !blas_) && !clusterBlasReady_) {
        // BLAS 未建（无 fallback 资产 / 无 RT 设备）：TLAS 无引用目标，跳过不拦路。
        nl::core::log::infoCh("scene", "tlas: no BLAS available — skipped (S8 TLAS needs a BLAS)");
        return true;
    }
    tlasTimer_.setLabel("tlas");
    const int tlasMaxInstances = clusterBlasReady_
        ? static_cast<int>(clusterBlas_.size()) : kMaxTlasInstances;
    nvrhi::rt::AccelStructDesc tlasDesc;
    tlasDesc.setTopLevelMaxInstances(tlasMaxInstances);   // isTopLevel = true 随置位
    // 每帧全量 rebuild（UE 口径）→ 不带 AllowUpdate/PerformUpdate；PreferFastTrace
    // 与 BLAS 同口径（实例数个位数，rebuild 开销可忽略——M8.1 实测见 HUD/日志）。
    tlasDesc.setBuildFlags(nvrhi::rt::AccelStructBuildFlags::PreferFastTrace);
    tlasDesc.setDebugName("TlasPerFrame");
    tlas_ = device->createAccelStruct(tlasDesc);
    if (!tlas_) {
        nl::core::log::warnCh("scene", "tlas: createAccelStruct failed — ray tracing unsupported? TLAS skipped");
        return true;
    }
    tlasReady_ = true;
    nl::core::log::infoCh("scene", "tlas created: maxInstances=", tlasMaxInstances,
                        " | per-frame full rebuild (UE D-S8-1)");
    return true;
}

void Scene::buildTlasFrame(nvrhi::ICommandList* cmd, const FrameParams& frame) {
    if (!tlasReady_) return;
    // M13.1（拍板 A）：--cluster-blas 时 TLAS 直挂可见簇 BLAS 多实例；未开启
    // 走 fallback 单实例路径（M8.1 原样，零扰动）。
    if (clusterBlasRequested_ && clusterBlasReady_) {
        buildClusterTlasFrame(cmd, frame);
        return;
    }
    if (!blasReady_) return;

    // CPU 组装实例（当前单 mesh 场景 = 1 实例）。--tlas-spin 时绕 Y 每帧转
    // 2.5°：只改 TLAS 实例 transform，光栅化路径照常（画面基线零扰动）；固定
    // 帧序号驱动 → 截图模式天然确定（同一帧序号同一角度）。
    nvrhi::rt::InstanceDesc inst;
    if (frame.tlasSpin) {
        const float angleRad = static_cast<float>(tlasFrameIndex_) * 2.5f * 3.14159265f / 180.0f;
        const float c = std::cos(angleRad), s = std::sin(angleRad);
        const float tf[12] = { c, 0.f, s, 0.f,
                               0.f, 1.f, 0.f, 0.f,
                              -s, 0.f, c, 0.f };
        inst.setTransform(tf);
    } // else：保持 InstanceDesc ctor 的 identity transform（静态场景语义）
    inst.setInstanceID(0);
    inst.setInstanceMask(0xFF);
    inst.setInstanceContributionToHitGroupIndex(0);
    inst.setBLAS(blas_);   // AccelStructHandle 隐式转 IAccelStruct*

    // 每帧 rebuild + 计时（帧命令列表 = §2.8 帧内禁第二 cmd list；BLAS build-input
    // 在 init 列表已置永久态 AccelStructBuildInput，TLAS build 只读其 device
    // address，无需再次状态转换）。timer 4 槽环形 > frame-in-flight=2，正常不缺槽。
    if (tlasTimer_.ensure(cmd->getDevice())) tlasTimer_.begin(cmd);
    cmd->buildTopLevelAccelStruct(tlas_, &inst, 1,
                                  nvrhi::rt::AccelStructBuildFlags::PreferFastTrace);
    tlasTimer_.end(cmd);
    tlasInstanceCount_ = 1;
    if (tlasFrameIndex_ == 0)
        nl::core::log::infoCh("scene", "tlas: per-frame rebuild active | instances=1");
    tlasFrameIndex_++;

    // ---- 探针（--tlas-probe）：TLAS build 之后 dispatch，M8.1 自检的机器可读证据。
    // 懒建（首次 probe 帧才建管线/缓冲，§2.7 每管线单一 BindingSet）。
    if (frame.tlasProbe) {
        if (!probeReady_ && !probeFailed_) ensureTlasProbe(cmd);
        if (probeReady_) {
            // probeOut_：UAV 写 → CopySource 拷回 → 下帧 UAV（NVRHI 状态跟踪插转换；
            // 首帧 beginTracking 钉起点，之后靠跟踪动态晋升，visibleList_ 同口径）。
            cmd->setBufferState(probeOut_, nvrhi::ResourceStates::UnorderedAccess);
            nvrhi::ComputeState cstate;
            cstate.setPipeline(probePSO_).addBindingSet(probeSet_);
            cmd->setComputeState(cstate);
            cmd->dispatch(1, 1, 1);
            cmd->setBufferState(probeOut_, nvrhi::ResourceStates::CopySource);
            const std::uint32_t slot = probeSubmitted_ & 1u;
            cmd->copyBuffer(probeReadback_[slot], 0, probeOut_, 0, sizeof(std::uint32_t));
            probeSubmitted_++;
        }
    }
}

// M13.1（S13，拍板 A）：TLAS 直挂可见簇 BLAS 多实例（RTXMG 同构——每帧 TLAS
// 全量 rebuild 已是 M8.1 UE 口径，实例数 = 可见簇数）。实例源两级：
// ① 回读可见列表就绪（cull/dag 链剔除 dispatch 已跑 ≥2 帧）→ 动态 cut 列表，
//    instanceID = 全局簇 id（24-bit 上限 16M，Occl 43547 远在内）；
// ② 未就绪（rt 链 frustum 恒关无剔除 dispatch / 前 2 帧窗口）→ 全簇恒等列表 =
//    rt 模式「全簇全画」的 cut 语义（首帧即精细几何，无粗模窗口）。
// rt.slang 伪彩按 CommittedInstanceIndex 上色：全簇恒等序 index==id，与 fallback
// 单实例（index 0）同 hue 基线；动态列表顺序不确定但 dag/hiz 链无 rt 伪彩消费。
void Scene::buildClusterTlasFrame(nvrhi::ICommandList* cmd, const FrameParams& frame) {
    const bool haveReadback = clusterVlFrame_ >= 0 && !clusterVlIds_.empty();
    const std::size_t count = haveReadback ? clusterVlIds_.size() : clusterBlas_.size();

    // spin 变换（M8.1 同款固定帧序号驱动，截图天然确定）全实例共用——cluster
    // 模式下同样可验证每帧实例 transform 传播（伪彩 hue 随帧转动）。
    nvrhi::rt::InstanceDesc proto;
    if (frame.tlasSpin) {
        const float angleRad = static_cast<float>(tlasFrameIndex_) * 2.5f * 3.14159265f / 180.0f;
        const float c = std::cos(angleRad), s = std::sin(angleRad);
        const float tf[12] = { c, 0.f, s, 0.f,
                               0.f, 1.f, 0.f, 0.f,
                              -s, 0.f, c, 0.f };
        proto.setTransform(tf);
    } // else：保持 InstanceDesc ctor 的 identity transform（静态场景语义）
    proto.setInstanceMask(0xFF);
    proto.setInstanceContributionToHitGroupIndex(0);

    clusterTlasInstances_.resize(count);
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint32_t id = haveReadback
            ? clusterVlIds_[i] : static_cast<std::uint32_t>(i);
        nvrhi::rt::InstanceDesc& inst = clusterTlasInstances_[i];
        inst = proto;
        inst.setInstanceID(id);
        inst.setBLAS(clusterBlas_[id]);
    }

    // 每帧全量 rebuild + 计时（帧命令列表 = §2.8；cluster BLAS build-input 在
    // init 列表已置永久态 AccelStructBuildInput，TLAS build 只读其 device address）。
    if (tlasTimer_.ensure(cmd->getDevice())) tlasTimer_.begin(cmd);
    cmd->buildTopLevelAccelStruct(tlas_, clusterTlasInstances_.data(),
                                  static_cast<std::uint32_t>(count),
                                  nvrhi::rt::AccelStructBuildFlags::PreferFastTrace);
    tlasTimer_.end(cmd);
    tlasInstanceCount_ = static_cast<int>(count);
    if (tlasFrameIndex_ == 0)
        nl::core::log::infoCh("scene", "cluster-tlas: per-frame rebuild active | instances=",
                            static_cast<int>(count),
                            haveReadback ? " (readback list)"
                                         : " (full cluster list — readback not ready)");
    if (haveReadback && !clusterTlasReadbackLogged_) {
        clusterTlasReadbackLogged_ = true;
        nl::core::log::infoCh("scene", "cluster-tlas: ", static_cast<int>(count),
                            " instances (source=readback visible list frame ",
                            clusterVlFrame_, ")");
    }
    tlasFrameIndex_++;

    // 探针（--tlas-probe）：与 fallback 路径同款，TLAS build 之后 dispatch。
    if (frame.tlasProbe) {
        if (!probeReady_ && !probeFailed_) ensureTlasProbe(cmd);
        if (probeReady_) {
            cmd->setBufferState(probeOut_, nvrhi::ResourceStates::UnorderedAccess);
            nvrhi::ComputeState cstate;
            cstate.setPipeline(probePSO_).addBindingSet(probeSet_);
            cmd->setComputeState(cstate);
            cmd->dispatch(1, 1, 1);
            cmd->setBufferState(probeOut_, nvrhi::ResourceStates::CopySource);
            const std::uint32_t slot = probeSubmitted_ & 1u;
            cmd->copyBuffer(probeReadback_[slot], 0, probeOut_, 0, sizeof(std::uint32_t));
            probeSubmitted_++;
        }
    }
}

// ---- M-CITY-LIT：ECS 城市场景自有 BLAS/TLAS（探针 GI 地基，additive）----
// 每 batch 一个 BLAS；build-input = batch 几何 CPU 副本（SceneVertex 32B 交错，
// position offset 0 → RGB32_FLOAT 直读）。上传+build 同命令列表（M8.0/M8.1
// 配方：跨列表 build-input 状态转换会触发 DX12 CORRUPTION 0x87d，勿改）。
// TLAS = 每实例一个（objects 全集），静态城市一次 build 常驻；InstanceDesc
// transform = 列主序 world 转置成行主序 3x4（DXR object-to-world 约定）。
bool Scene::initCityBlas(nvrhi::IDevice* device,
                         const std::vector<CityBlasInput>& inputs,
                         std::string& outError) {
    if (cityBlasReady_) return true;
    if (inputs.empty()) return true;   // 空场景：跳过不拦路
    cityBlas_.resize(inputs.size());
    cityBlasVB_.resize(inputs.size());
    cityBlasIB_.resize(inputs.size());
    cityBlasTimer_.setLabel("cityblas");
    struct BuildPair { nvrhi::rt::AccelStructHandle as; nvrhi::BufferHandle vb, ib;
                       const CityBlasInput* in; nvrhi::rt::GeometryDesc geom;
                       std::size_t batch; };
    std::vector<BuildPair> builds;
    for (std::size_t b = 0; b < inputs.size(); ++b) {
        const CityBlasInput& in = inputs[b];
        if (!in.vertices || in.vertexCount == 0 || !in.indices || in.indexCount < 3)
            continue;
        nvrhi::BufferDesc vbDesc;
        vbDesc.byteSize = std::uint64_t(in.vertexCount) * sizeof(SceneVertex);
        vbDesc.setIsAccelStructBuildInput(true);
        vbDesc.debugName = ("CityBlasVB" + std::to_string(b)).c_str();
        nvrhi::BufferDesc ibDesc;
        ibDesc.byteSize = std::uint64_t(in.indexCount) * sizeof(std::uint32_t);
        ibDesc.setIsAccelStructBuildInput(true);
        ibDesc.debugName = ("CityBlasIB" + std::to_string(b)).c_str();
        nvrhi::BufferHandle vb = device->createBuffer(vbDesc);
        nvrhi::BufferHandle ib = device->createBuffer(ibDesc);
        if (!vb || !ib) { outError = "initCityBlas: createBuffer failed"; return false; }
        nvrhi::rt::GeometryDesc geom;
        geom.geometryData.triangles
            .setVertexBuffer(vb)
            .setVertexFormat(nvrhi::Format::RGB32_FLOAT)
            .setVertexStride(sizeof(SceneVertex))
            .setVertexCount(in.vertexCount)
            .setIndexBuffer(ib)
            .setIndexFormat(nvrhi::Format::R32_UINT)
            .setIndexCount(in.indexCount);
        nvrhi::rt::AccelStructDesc asDesc;
        asDesc.addBottomLevelGeometry(geom);
        asDesc.setBuildFlags(nvrhi::rt::AccelStructBuildFlags::PreferFastTrace);
        asDesc.setDebugName(("CityBlas" + std::to_string(b)).c_str());
        nvrhi::rt::AccelStructHandle as = device->createAccelStruct(asDesc);
        if (!as) {
            // 无 RT 设备：GI 链整体 skip（渲染照常），与 initBlas 同口径不拦路。
            nl::core::log::warnCh("scene",
                "cityblas: createAccelStruct failed — ray tracing unsupported? GI disabled");
            return true;
        }
        builds.push_back({as, vb, ib, &in, geom, b});
    }
    if (builds.empty()) return true;
    nvrhi::CommandListHandle cmd = device->createCommandList();
    cmd->open();
    if (cityBlasTimer_.ensure(device)) cityBlasTimer_.begin(cmd);
    for (BuildPair& p : builds) {
        cmd->beginTrackingBufferState(p.vb, nvrhi::ResourceStates::CopyDest);
        cmd->writeBuffer(p.vb, p.in->vertices,
                         std::size_t(p.in->vertexCount) * sizeof(SceneVertex));
        cmd->setBufferState(p.vb, nvrhi::ResourceStates::AccelStructBuildInput);
        cmd->beginTrackingBufferState(p.ib, nvrhi::ResourceStates::CopyDest);
        cmd->writeBuffer(p.ib, p.in->indices,
                         std::size_t(p.in->indexCount) * sizeof(std::uint32_t));
        cmd->setBufferState(p.ib, nvrhi::ResourceStates::AccelStructBuildInput);
        cmd->buildBottomLevelAccelStruct(p.as, &p.geom, 1,
                                         nvrhi::rt::AccelStructBuildFlags::PreferFastTrace);
        cmd->setPermanentBufferState(p.vb, nvrhi::ResourceStates::AccelStructBuildInput);
        cmd->setPermanentBufferState(p.ib, nvrhi::ResourceStates::AccelStructBuildInput);
    }
    cityBlasTimer_.end(cmd);
    cmd->close();
    device->executeCommandList(cmd);
    // 0x87d 第二坑（M8.1 配方）：build 列表须落地完成才析构（scratch chunk 随
    // 列表 final-release）——轮询 fence 等待本次提交完成。
    device->waitForIdle();
    for (const BuildPair& p : builds) {
        cityBlas_[p.batch]  = p.as;
        cityBlasVB_[p.batch] = p.vb;
        cityBlasIB_[p.batch] = p.ib;
    }
    cityBlasReady_ = true;
    nl::core::log::infoCh("scene", "cityblas: ", builds.size(),
                        " batch BLAS built (ray-traceable city)");
    return true;
}

bool Scene::initCityTlas(nvrhi::IDevice* device, const nl::renderer::SceneObjectDesc* objects,
                         std::uint32_t objectCount, std::string& outError) {
    (void)outError;
    if (cityTlasReady_) return true;
    if (!cityBlasReady_ || !objects || objectCount == 0) return true;
    nvrhi::rt::AccelStructDesc tlasDesc;
    tlasDesc.setTopLevelMaxInstances(objectCount);
    tlasDesc.setBuildFlags(nvrhi::rt::AccelStructBuildFlags::PreferFastTrace);
    tlasDesc.setDebugName("CityTlas");
    cityTlas_ = device->createAccelStruct(tlasDesc);
    if (!cityTlas_) {
        nl::core::log::warnCh("scene", "citytlas: createAccelStruct failed — GI disabled");
        return true;
    }
    // 每 object 一个实例：objToBatch 映射来自 sceneBatchObjects_（initScene 已
    // 填好）；行主序 3x4 = 列主序 world 转置（DXR object-to-world 约定）。
    // 静态城市一次 build 常驻（无 AllowUpdate 位；M8.1 per-frame rebuild 是
    // 动态单实例场景口径，城市不需要）。
    std::vector<std::uint32_t> objToBatch(objectCount, 0xFFFFFFFFu);
    for (std::size_t b = 0; b < sceneBatches_.size() && b < cityBlas_.size(); ++b) {
        if (!cityBlas_[b]) continue;
        for (std::uint32_t i : sceneBatchObjects_[b])
            if (i < objectCount) objToBatch[i] = static_cast<std::uint32_t>(b);
    }
    nvrhi::rt::InstanceDesc inst;
    inst.setInstanceMask(0xFF);
    inst.setInstanceContributionToHitGroupIndex(0);
    std::vector<nvrhi::rt::InstanceDesc> insts;
    insts.reserve(objectCount);
    for (std::uint32_t i = 0; i < objectCount; ++i) {
        const std::uint32_t b = objToBatch[i];
        if (b == 0xFFFFFFFFu || !cityBlas_[b]) continue;
        const float* m = objects[i].world;   // 列主序 4x4
        float tf[12];
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 4; ++c)
                tf[r * 4 + c] = m[c * 4 + r];
        inst.setTransform(tf);
        inst.setInstanceID(i);
        inst.setBLAS(cityBlas_[b]);
        insts.push_back(inst);
    }
    if (insts.empty()) return true;
    nvrhi::CommandListHandle cmd = device->createCommandList();
    cmd->open();
    if (cityTlasTimer_.ensure(device)) cityTlasTimer_.begin(cmd);
    cmd->buildTopLevelAccelStruct(cityTlas_, insts.data(),
                                  static_cast<std::uint32_t>(insts.size()),
                                  nvrhi::rt::AccelStructBuildFlags::PreferFastTrace);
    cityTlasTimer_.end(cmd);
    cmd->close();
    device->executeCommandList(cmd);
    device->waitForIdle();   // M8.1 配方：build 列表落地后析构
    cityTlasReady_ = true;
    cityTlasInstanceCount_ = static_cast<std::uint32_t>(insts.size());
    nl::core::log::infoCh("scene", "citytlas: built once | instances=",
                        cityTlasInstanceCount_);
    return true;
}

// 探针管线懒建：tlas_probe.cs.{spv,dxil}（CMake _ENTRIES_TLAS_PROBE）+ 单一
// BindingSet（t0 = TLAS + u0 = 4B hit t）。失败置 probeFailed_ 只报一次（不拦路）。
bool Scene::ensureTlasProbe(nvrhi::ICommandList* cmd) {
    nvrhi::IDevice* device = cmd->getDevice();
    if (probeReady_ || probeFailed_) return probeReady_;
    std::vector<std::uint8_t> csBlob;
    const std::string path = nl::core::paths::shaderDir() + "/tlas_probe.cs." + shaderSuffix_;
    if (!readFileBytes(path.c_str(), csBlob)) {
        nl::core::log::warnCh("scene", "tlas probe: failed to load shader from ", path, " — probe disabled");
        probeFailed_ = true;
        return false;
    }
    nvrhi::ShaderDesc csDesc;
    csDesc.setShaderType(nvrhi::ShaderType::Compute).setEntryName("main");   // §2.4 两阶段规则
    csTlasProbe_ = device->createShader(csDesc, csBlob.data(), csBlob.size());

    nvrhi::BufferDesc outDesc;
    outDesc.byteSize = sizeof(std::uint32_t);
    outDesc.structStride = sizeof(std::uint32_t);
    outDesc.canHaveUAVs = true;
    outDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
    outDesc.keepInitialState = true;   // 跨列表跟踪不持久（per-list），每帧自动回 UAV
    outDesc.debugName = "TlasProbeOut";
    probeOut_ = device->createBuffer(outDesc);
    for (auto& rb : probeReadback_) {
        nvrhi::BufferDesc rDesc;
        rDesc.byteSize = sizeof(std::uint32_t);
        rDesc.cpuAccess = nvrhi::CpuAccessMode::Read;
        rDesc.debugName = "TlasProbeReadback";
        rb = device->createBuffer(rDesc);
    }
    if (!csTlasProbe_ || !probeOut_ || !probeReadback_[0] || !probeReadback_[1]) {
        nl::core::log::warnCh("scene", "tlas probe: resource creation failed — probe disabled");
        probeFailed_ = true;
        return false;
    }
    // probeOut_ 用 initialState+keepInitialState 口径（实测：NVRHI 状态跟踪表是
    // 每命令列表独立的，跨列表不持久——只设 initialState 不跟踪、beginTracking
    // 也只管当前列表；每帧复用的缓冲必须 keepInitialState=true，每帧列表自动回
    // 初态，indirectArgs_ 同款纪律）。帧内 UAV → CopySource 由 setBufferState
    // 显式转换（0x87d 同列表纪律），列末自动转回 UAV。readback 缓冲 cpuAccess
    // Read 不做状态检查（requireBufferState 直接 return）。
    nvrhi::BindingLayoutDesc pLayout;
    pLayout.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(0));
    probeLayout_ = device->createBindingLayout(pLayout);
    nvrhi::BindingSetDesc pSet;
    pSet.addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(0, tlas_))
        .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(0, probeOut_));
    probeSet_ = device->createBindingSet(pSet, probeLayout_);
    nvrhi::ComputePipelineDesc cpDesc;
    cpDesc.setComputeShader(csTlasProbe_).addBindingLayout(probeLayout_);
    probePSO_ = device->createComputePipeline(cpDesc);
    if (!probeLayout_ || !probeSet_ || !probePSO_) {
        nl::core::log::warnCh("scene", "tlas probe: pipeline/binding creation failed — probe disabled");
        probeFailed_ = true;
        return false;
    }
    probeReady_ = true;
    nl::core::log::infoCh("scene", "tlas probe: pipeline ready (RayQuery fixed ray, hit t readback)");
    return true;
}

void Scene::pollTlasTimer(nvrhi::IDevice* device, HudFrame* hud) {
    if (!tlasReady_ || !hud) return;
    // 每帧 rebuild 计时：poll 取最近完成帧的 resolve（1~2 帧延迟，GpuTimer 环形）。
    // deterministic 只挡 HUD 写回；首帧 resolve 落一条 resolvedOnce_ 日志作证据。
    if (tlasTimer_.ensure(device)) {
        float ms = 0.0f;
        if (tlasTimer_.poll(ms)) tlasBuildMs_ = ms;
        if (!hud->deterministic && tlasBuildMs_ > 0.0f) hud->tlasMs = tlasBuildMs_;
        hud->tlasTimingAvailable = true;
    }
    hud->tlasInstanceCount = tlasInstanceCount_;
}

void Scene::pollTlasProbe(nvrhi::IDevice* device) {
    if (!probeReady_ || probeSubmitted_ < 2) return;      // 两帧延迟窗口未填满
    const std::uint32_t ready = probeSubmitted_ - 2;
    if (probePolledSlot_ >= 0 && static_cast<std::uint32_t>(probePolledSlot_) >= ready) return;
    const std::uint32_t slot = ready & 1u;
    void* p = device->mapBuffer(probeReadback_[slot], nvrhi::CpuAccessMode::Read);
    if (!p) return;
    float t = 0.0f;
    std::memcpy(&t, p, sizeof(float));
    device->unmapBuffer(probeReadback_[slot]);
    probePolledSlot_ = static_cast<int>(ready);
    if (t < 0.0f)
        nl::core::log::infoCh("scene", "tlas probe: seq=", ready, " t=miss (no hit)");
    else
        nl::core::log::infoCh("scene", "tlas probe: seq=", ready, " t=", t);
}
bool Scene::initRt(nvrhi::IDevice* device, const char* shaderSuffix,
                   const char* vsEntry, const char* psEntry,
                   const char* nmeshFile, std::string& outError) {
    shaderSuffix_ = shaderSuffix;   // M-P3：供 dbgLines_.ensure 定位 debug_line 字节码
    // 资产链：initDag（vsCull/psCull + traverse 管线照建；BLAS/TLAS 挂在
    // initDag → initBlas → initTlas 上，rt 模式免费拿光追地基）。
    if (!initDag(device, shaderSuffix, vsEntry, psEntry, nmeshFile, outError)) return false;
    rtDevice_ = device;
    rt_ = true;

    // M9.0 T5：present shader / layout 抽成共用初始化（shadow 链不调 initRt，
    // 也要能复用 rtTarget_ + psRtPresent 呈现骨架）。
    if (!initRtPresent(device, shaderSuffix, outError)) return false;

    // ---- compute shader（hiz 模式 loadShader lambda 同款）----
    auto rtPath = [shaderSuffix](const char* artifact) {
        return nl::core::paths::shaderDir() + "/rt." + artifact + "." + shaderSuffix;
    };
    auto loadRtShader = [&](const char* artifact, nvrhi::ShaderType type,
                            nvrhi::ShaderHandle& out) -> bool {
        std::vector<std::uint8_t> blob;
        if (!readFileBytes(rtPath(artifact).c_str(), blob)) {
            outError = std::string("failed to load rt shader ") + artifact +
                       " (" + shaderSuffix + ") from " + nl::core::paths::shaderDir();
            return false;
        }
        nvrhi::ShaderDesc desc;
        // 入口名 "main"：SPIR-V 恒 main；DX12 忽略 setEntryName（§2.4 两阶段规则）。
        desc.setShaderType(type).setEntryName("main");
        out = device->createShader(desc, blob.data(), blob.size());
        if (!out) outError = std::string("createShader failed for rt ") + artifact;
        return out != nullptr;
    };
    if (!loadRtShader("cs", nvrhi::ShaderType::Compute, csRt_)) return false;

    // RtConstants（rt.slang b0，80B）：invViewProj 64B + params 16B。每帧 1 次写入
    // × frame-in-flight 2 → maxVersions 16 富余（SceneConstants 同款纪律：每帧
    // 全量覆写，不做整块 memcpy 以外的槽位特判）。
    nvrhi::BufferDesc rcDesc;
    rcDesc.byteSize = 80;
    rcDesc.isConstantBuffer = true;
    rcDesc.isVolatile = true;
    rcDesc.maxVersions = 16;
    rcDesc.debugName = "RtConstants";
    rtConstants_ = device->createBuffer(rcDesc);
    if (!rtConstants_) { outError = "createBuffer failed for rt constants"; return false; }

    // compute 布局：t0 TLAS + u0 RGBA32_FLOAT UAV + b0（单一 BindingSet，§2.7；
    // UAV 纹理依赖视口 → set 在 ensureRtTargets 懒建，layout/PSO 此处建）。
    nvrhi::BindingLayoutDesc cLayoutDesc;
    cLayoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0));
    rtComputeLayout_ = device->createBindingLayout(cLayoutDesc);
    if (!rtComputeLayout_) { outError = "createBindingLayout failed for rt compute"; return false; }
    {
        nvrhi::ComputePipelineDesc cpDesc;
        cpDesc.setComputeShader(csRt_).addBindingLayout(rtComputeLayout_);
        rtPSO_ = device->createComputePipeline(cpDesc);
    }
    if (!rtPSO_) { outError = "createComputePipeline failed for rt"; return false; }

    // 呈现布局 / PSO 已由 initRtPresent / presentRtTarget 共用初始化接管。

    nl::core::log::infoCh("scene", "rt scene ready (RayQuery per-pixel debug rays)",
                        " | shader=", shaderSuffix);
    return true;
}
void Scene::setSharedDepth(nvrhi::ITexture* depth) {
    if (t0Depth_.Get() == depth) return;
    t0Depth_ = depth;
    hdrSceneFb_ = nullptr;   // 强制 ensureRtTargets 重建（闸条件含 hdrSceneFb_）
}
void Scene::drawRt(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* framebuffer,
                   const nvrhi::Viewport& viewport, const FrameParams& params) {
    if (!rtDevice_ || !framebuffer) return;
    // TLAS 未就绪（设备不支持 RT / 资产无 fallback 段）：黑屏 + 一次性日志，
    // 与 BLAS skip 同口径（渲染照常，不拦路）。
    if (!tlasReady_) {
        if (!rtNoTlasLogged_) {
            nl::core::log::infoCh("scene", "rt: TLAS not ready (no RT support or no fallback "
                                "geometry) -- debug rays disabled");
            rtNoTlasLogged_ = true;
        }
        return;
    }

    std::string err;
    const float vpW = viewport.maxX - viewport.minX;
    const float vpH = viewport.maxY - viewport.minY;
    if (!ensureRtTargets(rtDevice_, vpW, vpH, err)) {
        nl::core::log::deviceError("rt", err);
        return;
    }

    // M9.0 T5：compute set 从 ensureRtTargets 移到这里（TLAS 就绪后按当前
    // rtTarget_ 懒建；resize 时 ensureRtTargets 置空 → 自动重建）。
    if (!rtComputeSet_) {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(0, tlas_))
           .addItem(nvrhi::BindingSetItem::Texture_UAV(0, rtTarget_,
                                                       nvrhi::Format::RGBA32_FLOAT))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, rtConstants_));
        rtComputeSet_ = rtDevice_->createBindingSet(sd, rtComputeLayout_);
        if (!rtComputeSet_) {
            nl::core::log::deviceError("rt", "createBindingSet failed for rt compute set");
            return;
        }
    }

    // ---- RtConstants 每帧全量覆写（80B）：invViewProj = inverse(viewProj) ----
    // viewProj 列主序（camera.hpp M0.4 口径），求逆后原布局直喂 cbuffer float4x4
    //（与 g_mvp 同一矩阵路径，两后端同一份数值）。
    nl::math::Mat4 vp{}, invVP{};
    std::memcpy(vp.m, params.viewProj, sizeof(vp.m));
    invVP = nl::math::inverseMat4(vp);
    // params.x = TMax（自适应远平面内全命中可标定）；y = 调试档；z/w = 分辨率。
    float rc[20];
    std::memcpy(rc, invVP.m, sizeof(invVP.m));
    // x = 灰度参考距离（轨道相机距离 ×2：资产半径 ~1 绕原点，t 落 [dist-1,
    // dist+1] 映到可见中灰带；hiz viz 口径近亮远暗）。
    const float eyeLen = std::sqrt(params.eye[0] * params.eye[0] +
                                   params.eye[1] * params.eye[1] +
                                   params.eye[2] * params.eye[2]);
    rc[16] = std::max(2.0f * eyeLen, 0.5f);                     // x: gray range
    rc[17] = (params.rtDebugMode == 1) ? 1.0f : 0.0f;           // y: debug mode
    rc[18] = static_cast<float>(rtW_);                          // z: width
    rc[19] = static_cast<float>(rtH_);                          // w: height
    cmd->writeBuffer(rtConstants_, rc, sizeof(rc));

    // ---- compute dispatch：每像素 1 条 RayQuery（8x8 线程组，越界线程早退）----
    nvrhi::ComputeState cstate;
    cstate.setPipeline(rtPSO_).addBindingSet(rtComputeSet_);
    cmd->setComputeState(cstate);
    cmd->dispatch((rtW_ + 7) / 8, (rtH_ + 7) / 8, 1);

    // ---- 呈现：M9.0 T5 抽成共用函数（rt / shadow 两条链复用同一 rtTarget_）----
    if (!presentRtTarget(cmd, framebuffer, viewport, err)) {
        nl::core::log::deviceError("rt", err);
    }
}
} // namespace nl::renderer::detail
