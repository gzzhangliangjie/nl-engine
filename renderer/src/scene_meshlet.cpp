// ============================================================================
// scene_meshlet.cpp — M-RF0（REFACTOR-PLAN，2026-12-01）：从 scene.cpp 按子系
// 统拆出。内容 = meshlet/剔除域——cluster/cull 初始化、DAG 遍历构建、Hi-Z 金
// 字塔、visbuf 初始化与上传族（uploadClusterMesh/setDagCut/uploadClusterData/
// setClusterLevel）、剔除/HUD poll 四连、ensureHiz/Visbuf/VisMeshRaster 目标。
// 纯机械搬移，零行为变化；类不拆（成员声明仍在 scene.hpp）。
#include "scene.hpp"
#include "backend.hpp"       // readFileBytes（两后端共用的字节码读取）
#include "scene_internal.hpp" // M-RF0：跨 TU 共用 helper
#include "ltc_lut_data.hpp"  // M-LTC0：官方 Heitz LUT 数据表（kLtcLutRows 等）

#include "nl/core/log.hpp"
#include "nl/core/paths.hpp"
#include "nl/core/mesh_io.hpp"
#include "nl/core/meshlet_io.hpp"
#include "nl/scene/AssetName.hpp"  // M-SC7：.glb 白名单单源

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace nl::renderer::detail {
bool Scene::initCluster(nvrhi::IDevice* device, const char* shaderSuffix,
                        const char* vsEntry, const char* psEntry,
                        const char* nmeshFile, std::string& outError) {
    shaderSuffix_ = shaderSuffix;   // M-P3：供 dbgLines_.ensure 定位 debug_line 字节码
    // ---- 1. shader 对（cluster 专用入口 vsCluster/psCluster：签名多带 CLUSTERCOLOR。
    // vsEntry/psEntry 由后端传，SPIR-V 恒为 main——cluster 字节码是独立编译产物，
    // 入口在 slangc 时已定为 main；此处参数仅 DXIL 用）----
    auto shaderPath = [shaderSuffix](const char* artifact) {
        return nl::core::paths::shaderDir() + "/model." + artifact + "." + shaderSuffix;
    };
    std::vector<std::uint8_t> vsBlob, psBlob;
    if (!readFileBytes(shaderPath("vscluster").c_str(), vsBlob) ||
        !readFileBytes(shaderPath("pscluster").c_str(), psBlob)) {
        outError = std::string("failed to load cluster shaders (") + shaderSuffix +
                   ") from " + nl::core::paths::shaderDir();
        return false;
    }
    nvrhi::ShaderDesc vsDesc;
    vsDesc.setShaderType(nvrhi::ShaderType::Vertex).setEntryName(vsEntry);
    nvrhi::ShaderDesc psDesc;
    psDesc.setShaderType(nvrhi::ShaderType::Pixel).setEntryName(psEntry);
    vs_ = device->createShader(vsDesc, vsBlob.data(), vsBlob.size());
    ps_ = device->createShader(psDesc, psBlob.data(), psBlob.size());
    if (!vs_ || !ps_) { outError = "createShader failed for model shaders"; return false; }

    // ---- 2. 与 mesh 无关的 GPU 资源先建好：volatile CB + 1x1 白色占位贴图 +
    //         sampler + binding layout/set + 输入布局。M2.3 切层只换 VB/IB，
    //         这些一律不动；真实几何/索引由 uploadClusterMesh 读盘并上传。----
    nvrhi::BufferDesc cbDesc;
    cbDesc.byteSize = sizeof(SceneConstants);
    cbDesc.isConstantBuffer = true;
    cbDesc.isVolatile = true;
    cbDesc.maxVersions = 16;
    cbDesc.debugName = "SceneConstants";
    constants_ = device->createBuffer(cbDesc);
    if (!constants_) { outError = "createBuffer failed for volatile constant buffer"; return false; }

    // mode 0-3 在 cluster 场景也可用（normal/uv/tri-id 用真实属性），textured 需要
    // 一个合法的 t0 绑定——1x1 白色占位，反正 cluster 模式不采样。
    nvrhi::TextureDesc texDesc;
    texDesc.width = 1; texDesc.height = 1;
    texDesc.format = nvrhi::Format::RGBA8_UNORM;
    texDesc.debugName = "ClusterWhite1x1";
    texDesc.initialState = nvrhi::ResourceStates::ShaderResource;
    texDesc.keepInitialState = true;
    texture_ = device->createTexture(texDesc);
    if (!texture_) { outError = "createTexture failed for cluster dummy texture"; return false; }

    nvrhi::SamplerDesc samplerDesc;
    samplerDesc.setAllFilters(true).setAllAddressModes(nvrhi::SamplerAddressMode::Wrap);
    sampler_ = device->createSampler(samplerDesc);
    if (!sampler_) { outError = "createSampler failed"; return false; }

    // 槽位与 model.slang 的 register(b0/t0/s0) 一致（注释详见 init）。
    nvrhi::BindingLayoutDesc layoutDesc;
    layoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::Sampler(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0));
    bindingLayout_ = device->createBindingLayout(layoutDesc);
    if (!bindingLayout_) { outError = "createBindingLayout failed"; return false; }

    nvrhi::BindingSetDesc setDesc;
    setDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(0, texture_))
           .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_));
    bindingSet_ = device->createBindingSet(setDesc, bindingLayout_);
    if (!bindingSet_) { outError = "createBindingSet failed"; return false; }

    // #11：TEXCOORD 用 arraySize=2 展开 TEXCOORD0/1（offset 24/32，nvrhi 按 element_size
    // 递增语义索引）；CLUSTERCOLOR offset 40，stride 52B。D3D12 语义名禁止以数字结尾。
    nvrhi::VertexAttributeDesc attrs[4] = {
        nvrhi::VertexAttributeDesc().setName("POSITION")
            .setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(0)
            .setBufferIndex(0).setElementStride(sizeof(ClusterVertex)),
        nvrhi::VertexAttributeDesc().setName("NORMAL")
            .setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(12)
            .setBufferIndex(0).setElementStride(sizeof(ClusterVertex)),
        nvrhi::VertexAttributeDesc().setName("TEXCOORD")
            .setFormat(nvrhi::Format::RG32_FLOAT).setOffset(24).setArraySize(2)
            .setBufferIndex(0).setElementStride(sizeof(ClusterVertex)),
        nvrhi::VertexAttributeDesc().setName("CLUSTERCOLOR")
            .setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(40)
            .setBufferIndex(0).setElementStride(sizeof(ClusterVertex)),
    };
    inputLayout_ = device->createInputLayout(attrs, 4, vs_);
    if (!inputLayout_) { outError = "createInputLayout failed for cluster scene"; return false; }

    // ---- 3. 占位贴图上传（1x1 白）；几何/索引由 uploadClusterMesh 上传 ----
    nvrhi::CommandListHandle upload = device->createCommandList();
    upload->open();
    const std::uint8_t white[4] = { 255, 255, 255, 255 };
    upload->writeTexture(texture_, 0, 0, white, sizeof(white));
    upload->close();
    device->executeCommandList(upload);

    if (!uploadClusterMesh(device, nmeshFile, outError)) return false;

    nl::core::log::infoCh("scene", "cluster scene ready: ", nmeshFile,
                        " | triangles=", triangleCount_,
                        " | shader=", shaderSuffix);
    return true;
}

// M4.0（S4.0）：GPU vertex pulling 场景。同吃 .nmesh，但几何不展开进顶点缓冲，而是
// 铺成三张 SSBO（顶点池 / 局部索引 / 簇元数据）+ identity 索引缓冲 + indirect args，
// 单 drawIndexedIndirect 全簇全画。簇色由 shader 端 pcg(簇号) 算出，与 cluster 模式
// CPU 端 clusterColor() 同式，逐像素一致。
// M4.1（S4.1）：frustumCull=true 时加 cull.slang compute pass——簇包围球 SSBO +
// 可见列表 SSBO + compute pipeline，每线程 1 簇 5 平面球测试（bevy 蓝本），通过者
// append 簇号 + atomicAdd 写 args.instanceCount；VS 经可见列表取簇号。false 时
// 可见列表恒等映射、不建 compute 资源，行为与 M4.0 一致。

// 真拆多资产（2026-11-23）：init 前调用，只存资产规格（见 scene.hpp 注释）。
// nullptr/count=0 = 清空回单资产老路径；空 nmesh/glb 文件名直接拒收（fail-loud）。
void Scene::setNaniteAssets(const NaniteAssetDesc* assets, std::uint32_t count) {
    naniteAssets_.clear();
    if (!assets || count == 0) return;
    naniteAssets_.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        NaniteAssetSpec spec;
        spec.nmeshFile = assets[i].nmeshFile ? assets[i].nmeshFile : "";
        spec.glbFile = assets[i].glbFile ? assets[i].glbFile : "";
        if (spec.nmeshFile.empty() || spec.glbFile.empty()) {
            nl::core::log::warnCh("scene",
                "nanite assets: chain ", i, " has empty nmesh/glb name — rejected, ",
                "falling back to single-asset path");
            naniteAssets_.clear();
            return;
        }
        naniteAssets_.push_back(std::move(spec));
    }
}

bool Scene::initCull(nvrhi::IDevice* device, const char* shaderSuffix,
                     const char* vsEntry, const char* psEntry,
                     const char* nmeshFile, bool frustumCull, std::string& outError,
                     bool waterEnable) {
    shaderSuffix_ = shaderSuffix;   // M-P3：供 dbgLines_.ensure 定位 debug_line 字节码
    frustumCull_ = frustumCull;
    cullTimer_.setLabel("cull");   // M4.2：resolve 日志标明这是 cull pass 实例
    // ---- 1. shader 对（cull 专用入口 vsCull/psCull）。DX12 入口名被忽略，Vulkan 恒 main ----
    auto shaderPath = [shaderSuffix](const char* artifact) {
        return nl::core::paths::shaderDir() + "/model." + artifact + "." + shaderSuffix;
    };
    std::vector<std::uint8_t> vsBlob, psBlob;
    if (!readFileBytes(shaderPath("vscull").c_str(), vsBlob) ||
        !readFileBytes(shaderPath("pscull").c_str(), psBlob)) {
        outError = std::string("failed to load cull shaders (") + shaderSuffix +
                   ") from " + nl::core::paths::shaderDir();
        return false;
    }
    nvrhi::ShaderDesc vsDesc;
    vsDesc.setShaderType(nvrhi::ShaderType::Vertex).setEntryName(vsEntry);
    nvrhi::ShaderDesc psDesc;
    psDesc.setShaderType(nvrhi::ShaderType::Pixel).setEntryName(psEntry);
    vsCull_ = device->createShader(vsDesc, vsBlob.data(), vsBlob.size());
    psCull_ = device->createShader(psDesc, psBlob.data(), psBlob.size());
    if (!vsCull_ || !psCull_) { outError = "createShader failed for cull shaders"; return false; }

    // ---- 2. 读 .nmesh 资产 ----
    // 真拆多资产（2026-11-23）：naniteAssets_ 非空 = 并列注册各链 L0 nmesh，
    // 后续铺设段逐链拼接（cluster 号跨链连续、材质槽全局重映射）；空 = 单资产
    // 老路径逐字节不变。白名单已由 Renderer::create 校验，这里只做加载校验。
    naniteSubmeshCounts_.clear();
    std::vector<std::string> nmNames;                 // 报错/日志用文件名
    std::vector<nl::core::NMeshData> nms;             // 每链一份
    if (!naniteAssets_.empty()) {
        for (const auto& spec : naniteAssets_) {
            const std::string assetPath =
                std::string(nl::core::paths::meshletDir() + "/") + spec.nmeshFile;
            nl::core::NMeshData nm;
            std::string loadError;
            if (!nl::core::loadNMesh(assetPath.c_str(), nm, loadError)) {
                outError = spec.nmeshFile + ": " + loadError;
                return false;
            }
            if (nm.meshlets.empty() || nm.triangles.empty()) {
                outError = spec.nmeshFile + " has no meshlets"; return false;
            }
            nmNames.push_back(spec.nmeshFile);
            nms.push_back(std::move(nm));
        }
    } else {
        const std::string assetPath = std::string(nl::core::paths::meshletDir() + "/") + nmeshFile;
        nl::core::NMeshData nm;
        std::string loadError;
        if (!nl::core::loadNMesh(assetPath.c_str(), nm, loadError)) {
            outError = std::string(nmeshFile) + ": " + loadError;
            return false;
        }
        if (nm.meshlets.empty() || nm.triangles.empty()) {
            outError = std::string(nmeshFile) + " has no meshlets"; return false;
        }
        nmNames.push_back(nmeshFile);
        nms.push_back(std::move(nm));
    }
    // ---- 2b. 逐链铺设（BLAS 预建 + vertexPool / localIndices / clusterMeta）----
    // 多资产：每链跑一遍原铺设逻辑，cluster 号跨链连续，clusterMeta 槽 3 =
    // 全局材质槽（链基址 + NSUB 局部序号）。单资产 = 循环跑一遍，行为不变。
    std::vector<float> vertexPool;                 // #11：10 float/顶点，跨链连续
    std::vector<std::uint32_t> localIndices, clusterMeta;
    std::uint32_t clusterCount = 0;                // 跨链总簇数
    std::uint32_t maxTriCount = 0;                 // 跨链最大簇三角形数
    std::uint32_t submeshTotal = 0;                // 跨链材质槽总数（≤8 校验在 pulling 段）
    for (std::size_t a = 0; a < nms.size(); ++a) {
        nl::core::NMeshData& nm = nms[a];
        const char* assetName = nmNames[a].c_str();

        // M8.0：资产带 fallback 段（v3 lod0）时顺路预建 BLAS（S8-PLAN：S8 直接读
        // S3 的 fallback，不重新生成）。v1 base 资产在 initBlas 内跳过，零扰动。
        // M-spike：多 lod 资产把 BLAS 放在 lod0 子文件、入口 nmesh 本身无 fallback
        // 段（OcclScene1M/HizScene）；入口无 fallbackPresent 时回退加载 <stem>.lod0.nmesh
        // 建 BLAS，与 initDag 同口径——否则 filter 模式在这类资产上取不到 BLAS → segfault。
        // 多资产：每链各建各的（blasReady_ 只拦"已真建过 BLAS"的后续链；skip 分支
        // 不置位，不吞后面链的建链机会）。
        if (nm.fallbackPresent) {
            if (!initBlas(device, nm, assetName, outError)) return false;
        } else {
            const std::string stem = std::string(assetName).substr(
                0, std::string(assetName).rfind(".nmesh"));  // strip ".nmesh"
            const std::string lod0Path = stem + ".lod0.nmesh";
            const std::string lod0Full = std::string(nl::core::paths::meshletDir() + "/") + lod0Path;
            nl::core::NMeshData lod0nm;
            std::string lod0err;
            if (!nl::core::loadNMesh(lod0Full.c_str(), lod0nm, lod0err)) {
                nl::core::log::infoCh("scene", "blas: no fallback section in ", assetName,
                                      " and no ", lod0Path, " — skipped (probe trace disabled)");
            } else if (!initBlas(device, lod0nm, lod0Path.c_str(), outError)) {
                return false;
            }
        }

        // vertexPool：整份 nm.vertices 展平成 float（#11：10 float/顶点，与 MeshVertex 40B 布局一致）。
        // 簇 m 的顶点在池里的起址 = meshlet.vertexOffset（不重排，局部索引直接加偏移即得全局）。
        // 11-24 多链黑洞修复：vertexPool 是跨链拼接的全局池，但 meshlet.vertexOffset
        // 是链内局部号（每链从 0 起）。链 0 局部==全局恰好没事，链 1+ 的簇全去池头
        // 错拿链 0 顶点 → 几何变垃圾坐标整链不可见（gz-drive 三链 city 链蒸发案）。
        // 与 initDag「顶点/簇/组基址跨链累计」同口径：链基址 = 本链顶点入池前的池长。
        const std::uint32_t chainVertexBase =
            static_cast<std::uint32_t>(vertexPool.size() / 10u);   // #11
        vertexPool.reserve(vertexPool.size() + nm.vertices.size() * 10);
        for (const auto& mv : nm.vertices) {
            vertexPool.push_back(mv.pos[0]); vertexPool.push_back(mv.pos[1]); vertexPool.push_back(mv.pos[2]);
            vertexPool.push_back(mv.normal[0]); vertexPool.push_back(mv.normal[1]); vertexPool.push_back(mv.normal[2]);
            vertexPool.push_back(mv.uv[0]); vertexPool.push_back(mv.uv[1]);
            vertexPool.push_back(mv.uv1[0]); vertexPool.push_back(mv.uv1[1]);   // #11
        }

        // localIndices：每簇 3×triCount 个局部索引（范围 [0,vertexCount)），随簇连续铺。
        // clusterMeta：每簇 4 个 uint = [vertexBase, triCount, localBase, materialId]。
        // M7.2：槽 3 从 pad 升级为 materialId = 子网格序号（.nmesh NSUB 段约定，
        // D-M7.2-1 方案 A：归属构建期随簇记录）。单子网格文件无 NSUB 段恒 0，
        // cull/hiz/visbuf 光栅不读此槽（visbuf.slang 只读 0..2），老资产渲染零扰动。
        // 多资产：槽 3 = 全局材质槽（本链基址 + 局部序号），pulling 段材质表按
        // 同序拼接，两表天然对齐。
        const std::uint32_t assetClusterCount =
            static_cast<std::uint32_t>(nm.meshlets.size());
        std::vector<std::uint32_t> clusterMaterialId(assetClusterCount, 0);
        if (nm.submeshesPresent) {
            for (std::size_t s = 0; s < nm.submeshes.size(); ++s) {
                const auto& r = nm.submeshes[s];
                for (std::uint32_t c = 0; c < r.clusterCount; ++c)
                    clusterMaterialId[r.clusterFirst + c] = static_cast<std::uint32_t>(s);
            }
        }
        const std::uint32_t matBase = submeshTotal;
        submeshTotal += nm.submeshesPresent
                            ? static_cast<std::uint32_t>(nm.submeshes.size())
                            : 1u;
        naniteSubmeshCounts_.push_back(nm.submeshesPresent
                            ? static_cast<std::uint32_t>(nm.submeshes.size())
                            : 1u);   // pulling 段按链对账用（多资产路径消费）
        // M13.1（S13，拍板 A）：--cluster-blas 在 cull 链（rt/visbuf/probe 族）同样
        // 逐簇预建，供 TLAS 直挂。单层资产 = 1 层 levels 指针直传，与 initDag 同实现；
        // 用户显式开启的路径失败按硬错误拦路（M13.0 同口径）。多资产：每链一份。
        if (clusterBlasRequested_) {
            if (!initClusterBlas(device, &nm, 1, outError)) return false;
        }
        for (std::uint32_t m = 0; m < assetClusterCount; ++m) {
            const auto& meshlet = nm.meshlets[m];
            if (meshlet.triangleCount > maxTriCount) maxTriCount = meshlet.triangleCount;
            const std::uint32_t localBase = static_cast<std::uint32_t>(localIndices.size());
            const std::uint32_t base = meshlet.triangleOffset;
            for (std::uint32_t t = 0; t < meshlet.triangleCount; ++t) {
                for (int k = 0; k < 3; ++k) {
                    // nm.triangles 存簇内局部顶点号（[0,vertexCount)），与 cluster 模式展开一致；
                    // shader 里 gv = vertexBase + localIdx 所得即全局顶点号。
                    localIndices.push_back(nm.triangles[base + t * 3 + static_cast<std::uint32_t>(k)]);
                }
            }
            clusterMeta.push_back(chainVertexBase + meshlet.vertexOffset);   // vertexBase（多链重定基，11-24 黑洞案）
            clusterMeta.push_back(meshlet.triangleCount);  // triCount
            clusterMeta.push_back(localBase);               // localIndexBase
            clusterMeta.push_back(matBase + clusterMaterialId[m]);   // 全局材质槽
        }
        clusterCount += assetClusterCount;
    }
    clusterCount_ = clusterCount;
    meshClusterCount_ = clusterCount;   // M-FT2：水簇收缩基数（水簇此前不存在）

    // ---- M-WAT1（拍板 A）：水体伪 cluster 网格追加（waterEnable 时）----
    // 程序化网格：64×64 quad 覆盖 [-20,20]²（y=0 未位移平面，quad 0.625m），
    // 每 64 quad = 128 tri 一簇（triId 8 位上限内）；materialId = kWaterMaterialId
    // 保留标记（不占 GPUMaterial 表）。顶点邻簇重复存放：同 (xz,time) 位移一致
    // → 波面无裂缝；VS 侧 Gerstner 位移（visbuf.slang），光照侧 per-pixel 重算
    //（material.slang / direct.slang / ssr.slang 同一 waterGerstner）。
    // 缺省关 = 本块不执行，clusterCount_/各缓冲尺寸与既有模式逐字节同源。
    std::uint32_t waterClusterCount = 0;
    float waterMaxAmp = 0.0f;
    const float waterSphereR = 32.0f * (40.0f / 64.0f) * 1.5f;  // 64-quad 块半对角保守上界
    if (waterEnable) {
        constexpr float kHalf = 20.0f;                  // 覆盖 [-kHalf, kHalf]²
        constexpr std::uint32_t kTrisPerCluster = 128;  // = 64 quad / 簇
        const float step = (2.0f * kHalf) / 64.0f;      // 每边 64 quad，quad 0.625m
        const std::uint32_t quadsTotal = 64u * 64u;
        const std::uint32_t quadsPerCluster = kTrisPerCluster / 2;
        for (const auto& w : kWaterWaves) waterMaxAmp += w.amp;

        for (std::uint32_t q0 = 0; q0 < quadsTotal; q0 += quadsPerCluster) {
            const std::uint32_t vertexBase =
                static_cast<std::uint32_t>(vertexPool.size() / 10u);   // #11
            const std::uint32_t localBase =
                static_cast<std::uint32_t>(localIndices.size());
            for (std::uint32_t q = 0; q < quadsPerCluster; ++q) {
                const std::uint32_t quad = q0 + q;
                const std::uint32_t gx = quad % 64u;
                const std::uint32_t gz = quad / 64u;
                const float x0 = -kHalf + static_cast<float>(gx) * step;
                const float z0 = -kHalf + static_cast<float>(gz) * step;
                const float xs[2] = {x0, x0 + step};
                const float zs[2] = {z0, z0 + step};
                for (int j = 0; j < 2; ++j)
                    for (int i2 = 0; i2 < 2; ++i2) {
                        vertexPool.push_back(xs[i2]);   // pos（未位移，y=0）
                        vertexPool.push_back(0.0f);
                        vertexPool.push_back(zs[j]);
                        vertexPool.push_back(0.0f);     // normal (0,1,0)（水体分支不消费）
                        vertexPool.push_back(1.0f);
                        vertexPool.push_back(0.0f);
                        vertexPool.push_back(0.0f);     // uv0（水体分支不消费）
                        vertexPool.push_back(0.0f);
                        vertexPool.push_back(0.0f);     // uv1 #11（水体分支不消费）
                        vertexPool.push_back(0.0f);
                    }
                const std::uint32_t v = q * 4u;         // 簇内局部号
                // 两三角（CCW 于 +y 视角）；光栅 depth-test + atomicMin 兜序。
                localIndices.push_back(v + 0u); localIndices.push_back(v + 2u); localIndices.push_back(v + 3u);
                localIndices.push_back(v + 0u); localIndices.push_back(v + 3u); localIndices.push_back(v + 1u);
            }
            clusterMeta.push_back(vertexBase);
            clusterMeta.push_back(kTrisPerCluster);
            clusterMeta.push_back(localBase);
            clusterMeta.push_back(kWaterMaterialId);
            ++waterClusterCount;
        }
        // ---- M-WAT2：水下池底（验收 §6.2「水下物体折射扭曲可见」的参照物）。
        // y=-1.5 大平面 [-26,26]²（比水面 [-20,20]² 大 6m 环带——水面完全遮挡
        // 与其重叠的部分：vis 只记最近表面，环带才是 vis/bilateral 可达的池底
        // 像素 = UE 水塘边缘同构）。40×40 quad（3200 tri / 128 per cluster = 25
        // 簇），materialId = 0（Suzanne 材质 0 贴图 = 折射扭曲天然参照）。
        // waterEnable 时追加；关 = 零漂移。
        {
            constexpr std::uint32_t kFloorQuads = 40u;   // 平面参数用 kWaterFloorY/Half（单源）
            const float fstep = (2.0f * kWaterFloorHalf) / static_cast<float>(kFloorQuads);
            const std::uint32_t quadsPerClusterFloor = kTrisPerCluster / 2;
            for (std::uint32_t q0 = 0; q0 < kFloorQuads * kFloorQuads;
                 q0 += quadsPerClusterFloor) {
                const std::uint32_t vertexBase =
                    static_cast<std::uint32_t>(vertexPool.size() / 10u);   // #11
                const std::uint32_t localBase =
                    static_cast<std::uint32_t>(localIndices.size());
                for (std::uint32_t q = 0; q < quadsPerClusterFloor; ++q) {
                    const std::uint32_t quad = q0 + q;
                    const std::uint32_t gx = quad % kFloorQuads;
                    const std::uint32_t gz = quad / kFloorQuads;
                    const float x0 = -kWaterFloorHalf + static_cast<float>(gx) * fstep;
                    const float z0 = -kWaterFloorHalf + static_cast<float>(gz) * fstep;
                    const float xs[2] = {x0, x0 + fstep};
                    const float zs[2] = {z0, z0 + fstep};
                    for (int j = 0; j < 2; ++j)
                        for (int i2 = 0; i2 < 2; ++i2) {
                            vertexPool.push_back(xs[i2]);
                            vertexPool.push_back(kWaterFloorY);
                            vertexPool.push_back(zs[j]);
                            vertexPool.push_back(0.0f);      // normal (0,1,0)
                            vertexPool.push_back(1.0f);
                            vertexPool.push_back(0.0f);
                            vertexPool.push_back(xs[i2] * 0.25f);   // uv0 世界缩放（贴图重复）
                            vertexPool.push_back(zs[j] * 0.25f);
                            vertexPool.push_back(0.0f);              // uv1 #11（水体分支不消费）
                            vertexPool.push_back(0.0f);
                        }
                    const std::uint32_t v = q * 4u;
                    localIndices.push_back(v + 0u); localIndices.push_back(v + 2u); localIndices.push_back(v + 3u);
                    localIndices.push_back(v + 0u); localIndices.push_back(v + 3u); localIndices.push_back(v + 1u);
                }
                clusterMeta.push_back(vertexBase);
                clusterMeta.push_back(kTrisPerCluster);
                clusterMeta.push_back(localBase);
                clusterMeta.push_back(0u);                   // 材质槽 0
                ++waterClusterCount;
            }
        }
        if (maxTriCount < kTrisPerCluster) maxTriCount = kTrisPerCluster;
        clusterCount_ = clusterCount + waterClusterCount;
        waterClusterCount_ = waterClusterCount;   // M-FT2：运行时收缩计数
    }

    const std::uint32_t stride = maxTriCount * 3;       // identity 索引缓冲长度
    maxTriPerCluster_ = maxTriCount;                    // M7.0：visbuf triId 8 位断言
    nmeshSubmeshCount_ = submeshTotal;                  // M7.2：visbuf 材质数对账
                                                        // 多资产 = 各链材质槽总和（单链=原值）

    // M4.1：簇包围球（世界空间 center.xyz + radius.w，M1.0 Ritter 近似产物）。
    // 剔除开启时才需要；nm.bounds 与 nm.meshlets 一一对应。多资产逐链拼接。
    std::vector<float> clusterSpheres;
    if (frustumCull_) {
        clusterSpheres.reserve(clusterCount * 4);
        for (const auto& chain : nms) {
            for (const auto& b : chain.bounds) {
                clusterSpheres.push_back(b.sphere[0]);
                clusterSpheres.push_back(b.sphere[1]);
                clusterSpheres.push_back(b.sphere[2]);
                clusterSpheres.push_back(b.sphere[3]);
            }
        }
        // M-WAT1：水体簇球（半径含 maxAmp 膨胀——位移出锥防误剔）。仅
        // frustumCull 路径消费（pulling 链 frustumCull=false 不建 spheres）。
        // M-WAT2：[0,64) = 水面簇（y≈0 波面）；[64, waterClusterCount) =
        // 池底簇（y=-1.5，32×32 quad / 8×8 per cluster = 4×4 布局）。
        for (std::uint32_t w = 0; w < waterClusterCount; ++w) {
            if (w < 64u) {
                const std::uint32_t q0 = w * 64u;           // 簇首 quad
                const float stepW = 40.0f / 64.0f;
                const float cx = -20.0f + (static_cast<float>((q0 % 4096u) % 64u) + 32.0f) * stepW;
                const float cz = -20.0f + (static_cast<float>((q0 % 4096u) / 64u) + 1.0f) * stepW;
                clusterSpheres.push_back(cx);
                clusterSpheres.push_back(waterMaxAmp * 0.5f);
                clusterSpheres.push_back(cz);
                clusterSpheres.push_back(waterSphereR + waterMaxAmp);
            } else {
                const std::uint32_t f = w - 64u;            // 池底簇 5×5 布局
                const float fcx = -26.0f + (static_cast<float>(f % 5u) * 8.0f + 4.0f) * 1.3f;
                const float fcz = -26.0f + (static_cast<float>(f / 5u) * 8.0f + 4.0f) * 1.3f;
                clusterSpheres.push_back(fcx);
                clusterSpheres.push_back(-1.5f);
                clusterSpheres.push_back(fcz);
                clusterSpheres.push_back(waterSphereR);
            }
        }
    }

    // ---- 4. 建 GPU 资源：constants_ + 1x1 白占位 + sampler + 三张 SSBO +
    //        indirect args + identity 索引缓冲 + binding layout/set ----
    nvrhi::BufferDesc cbDesc;
    cbDesc.byteSize = sizeof(SceneConstants);
    cbDesc.isConstantBuffer = true;
    cbDesc.isVolatile = true;
    cbDesc.maxVersions = 16;
    cbDesc.debugName = "SceneConstants";
    constants_ = device->createBuffer(cbDesc);
    if (!constants_) { outError = "createBuffer failed for volatile constant buffer"; return false; }

    nvrhi::TextureDesc texDesc;
    texDesc.width = 1; texDesc.height = 1;
    texDesc.format = nvrhi::Format::RGBA8_UNORM;
    texDesc.debugName = "CullWhite1x1";
    texDesc.initialState = nvrhi::ResourceStates::ShaderResource;
    texDesc.keepInitialState = true;
    texture_ = device->createTexture(texDesc);
    if (!texture_) { outError = "createTexture failed for cull dummy texture"; return false; }

    nvrhi::SamplerDesc samplerDesc;
    samplerDesc.setAllFilters(true).setAllAddressModes(nvrhi::SamplerAddressMode::Wrap);
    sampler_ = device->createSampler(samplerDesc);
    if (!sampler_) { outError = "createSampler failed"; return false; }

    auto makeSsbo = [&](const char* name, std::uint32_t byteSize, nvrhi::BufferHandle& out) {
        nvrhi::BufferDesc d;
        d.byteSize = byteSize;
        d.structStride = 4;          // float/uint 各 4 字节 -> StructuredBuffer
        d.debugName = name;
        out = device->createBuffer(d);
        return out != nullptr;
    };
    if (!makeSsbo("CullVertexPool",
                  static_cast<std::uint32_t>(vertexPool.size() * sizeof(float)), vertexPool_))
        { outError = "createBuffer failed for cull vertex pool"; return false; }
    if (!makeSsbo("CullLocalIndices",
                  static_cast<std::uint32_t>(localIndices.size() * sizeof(std::uint32_t)), localIndices_))
        { outError = "createBuffer failed for cull local indices"; return false; }
    if (!makeSsbo("CullClusterMeta",
                  static_cast<std::uint32_t>(clusterMeta.size() * sizeof(std::uint32_t)), clusterMeta_))
        { outError = "createBuffer failed for cull cluster meta"; return false; }

    // M4.1：剔除路径的簇包围球 SSBO + 可见列表 SSBO。
    // visibleList 同时被 compute 写（UAV）和 VS 读（SRV），创建时必须声明
    // canHaveUAVs（NVRHI validation 实测抓出），permanent 态给 UnorderedAccess，
    // 帧内由 NVRHI 状态跟踪在 UAV/SRV 间插转换。
    if (frustumCull_) {
        if (!makeSsbo("CullClusterSpheres",
                      static_cast<std::uint32_t>(clusterSpheres.size() * sizeof(float)), clusterSpheres_))
            { outError = "createBuffer failed for cull cluster spheres"; return false; }
    }
    // M5.1 修潜伏 bug：visibleList 恒创建恒绑定。M4.1 起布局无条件声明 t4，但 set
    // 只在 frustum on 时绑 → --frustum off 一直 init 失败（viewer 默认 on，从未被
    // 用例踩到）。frustum off 时列表内容 = 恒等映射，VS 寻址与 M4.0 直通等价。
    {
        nvrhi::BufferDesc vlDesc;
        vlDesc.byteSize = clusterCount_ * sizeof(std::uint32_t);   // M-WAT1：含水体伪簇
        vlDesc.structStride = 4;
        vlDesc.canHaveUAVs = true;
        // keepInitialState：动态状态跟踪不跨命令列表，每条列表从 CopyDest 重新出发，
        // 帧内 UAV(compute 写)/SRV(VS 读) 动态晋升（NVRHI validation 指路的标准写法）。
        vlDesc.initialState = nvrhi::ResourceStates::CopyDest;
        vlDesc.keepInitialState = true;
        vlDesc.debugName = "CullVisibleList";
        visibleList_ = device->createBuffer(vlDesc);
        if (!visibleList_) { outError = "createBuffer failed for cull visible list"; return false; }
    }

    // indirect args 缓冲（isDrawIndirectArgs）。frustumCull=false 时 instanceCount 恒 =
    // 总簇数（M4.0 行为）；frustumCull=true 时 GPU 每帧经 compute atomicAdd 写 [1]。
    // structStride=4：同一块缓冲在 compute 里以 RWStructuredBuffer<uint> 视角访问
    // （NVRHI validation 要求 UAV 视角必须带 structStride）。
    nvrhi::BufferDesc iaDesc;
    iaDesc.byteSize = sizeof(nvrhi::DrawIndexedIndirectArguments);
    iaDesc.isDrawIndirectArgs = true;
    iaDesc.structStride = 4;
    // frustumCull=true 时 compute 以 RWStructuredBuffer 视角 atomicAdd 写 instanceCount，
    // canHaveUAVs 必须开（NVRHI validation 实测；false 时无害）。
    iaDesc.canHaveUAVs = true;
    iaDesc.debugName = "CullIndirectArgs";
    iaDesc.initialState = nvrhi::ResourceStates::CopyDest;
    // frustumCull 时同帧三态轮转（CopyDest→UAV→IndirectArgument），keepInitialState
    // 让每条命令列表从 CopyDest 重新出发；frustumCull=false 走 M4.0 的 permanent 路径。
    iaDesc.keepInitialState = frustumCull_;
    indirectArgs_ = device->createBuffer(iaDesc);
    if (!indirectArgs_) { outError = "createBuffer failed for cull indirect args"; return false; }

    // identity 索引缓冲：值 0..stride-1，SV_VertexID 即其索引号。
    std::vector<std::uint32_t> identity(stride);
    for (std::uint32_t i = 0; i < stride; ++i) identity[i] = i;
    nvrhi::BufferDesc ibDesc;
    ibDesc.byteSize = identity.size() * sizeof(std::uint32_t);
    ibDesc.isIndexBuffer = true;
    ibDesc.debugName = "CullIdentityIndex";
    ibDesc.initialState = nvrhi::ResourceStates::CopyDest;
    identityIndex_ = device->createBuffer(ibDesc);
    if (!identityIndex_) { outError = "createBuffer failed for cull identity index"; return false; }

    // 绑定布局：t0 占位贴图 + s0 sampler + b0 常量 + t1/t2/t3 三张 SSBO + t4 可见列表。
    // Vulkan 经 -fvk-t-shift 0 0 映射为 binding 1/2/3/4，DX12 为 SRV slot 1/2/3/4。
    nvrhi::BindingLayoutDesc layoutDesc;
    layoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::Sampler(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(4));
    cullBindingLayout_ = device->createBindingLayout(layoutDesc);
    if (!cullBindingLayout_) { outError = "createBindingLayout failed for cull"; return false; }

    nvrhi::BindingSetDesc setDesc;
    setDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(0, texture_))
           .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_))
           .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, vertexPool_))
           .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(2, localIndices_))
           .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(3, clusterMeta_));
    // M5.1：t4 恒绑定（见上方 visibleList 恒创建的注释）。
    setDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(4, visibleList_));
    cullBindingSet_ = device->createBindingSet(setDesc, cullBindingLayout_);
    if (!cullBindingSet_) { outError = "createBindingSet failed for cull"; return false; }

    // M4.1：cull.slang compute pipeline。binding 与 cull.slang 的寄存器一一对应：
    //   b0 volatile CB / t1 clusterMeta / t2 clusterSpheres / u0 visibleList / u1 args
    //   / u2 triCounter（M5.2 三角计数）。
    // compute pipeline 不依赖 framebuffer 格式，init 时一次建成（graphics pipeline
    // 仍留在 ensurePipelines）。
    if (frustumCull_) {
        // M5.2：GPU 原子三角计数器（1 uint）。与 args 同帧多态轮转（writeBuffer 清零
        // = CopyDest → compute atomicAdd = UAV → copyBuffer 回读 = CopySource），
        // keepInitialState 每条命令列表开头回到 CopyDest（dagGroupExpanded_ 同款纪律）。
        nvrhi::BufferDesc tDesc;
        tDesc.byteSize = sizeof(std::uint32_t);
        tDesc.structStride = sizeof(std::uint32_t);
        tDesc.canHaveUAVs = true;
        tDesc.initialState = nvrhi::ResourceStates::CopyDest;
        tDesc.keepInitialState = true;
        tDesc.debugName = "TriCounter";
        triCounter_ = device->createBuffer(tDesc);
        if (!triCounter_) { outError = "createBuffer failed for tri counter"; return false; }

        auto cullShaderPath = [shaderSuffix](const char* artifact) {
            return nl::core::paths::shaderDir() + "/cull." + artifact + "." + shaderSuffix;
        };
        std::vector<std::uint8_t> csBlob;
        if (!readFileBytes(cullShaderPath("cs").c_str(), csBlob)) {
            outError = std::string("failed to load cull compute shader (") + shaderSuffix +
                       ") from " + nl::core::paths::shaderDir();
            return false;
        }
        nvrhi::ShaderDesc csDesc;
        // 入口名传 "main"：SPIR-V 恒 main；DX12 完全忽略 setEntryName、直接用 blob
        // 唯一入口（编译期 -entry csCull 写入）——两后端都正确（§2.4 两阶段规则）。
        csDesc.setShaderType(nvrhi::ShaderType::Compute).setEntryName("main");
        csCull_ = device->createShader(csDesc, csBlob.data(), csBlob.size());
        if (!csCull_) { outError = "createShader failed for cull compute"; return false; }

        nvrhi::BindingLayoutDesc cLayoutDesc;
        cLayoutDesc.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(0))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(1))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(2));
        cullComputeLayout_ = device->createBindingLayout(cLayoutDesc);
        if (!cullComputeLayout_) { outError = "createBindingLayout failed for cull compute"; return false; }

        nvrhi::BindingSetDesc cSetDesc;
        cSetDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, clusterMeta_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(2, clusterSpheres_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(0, visibleList_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(1, indirectArgs_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(2, triCounter_));
        cullComputeSet_ = device->createBindingSet(cSetDesc, cullComputeLayout_);
        if (!cullComputeSet_) { outError = "createBindingSet failed for cull compute"; return false; }

        nvrhi::ComputePipelineDesc cpDesc;
        cpDesc.setComputeShader(csCull_).addBindingLayout(cullComputeLayout_);
        cullComputePSO_ = device->createComputePipeline(cpDesc);
        if (!cullComputePSO_) { outError = "createComputePipeline failed for cull"; return false; }

        // 回读环形（M5.2 起 8B）：每帧 compute 后 copyBuffer 两段——[0]=args[1]
        // （可见簇数）、[4]=triCounter[0]（可见三角数），pollCullStats 延迟两帧
        // map（cpuAccess=Read，map 内部等 lastUseFence）。
        for (auto& rb : cullReadback_) {
            nvrhi::BufferDesc rDesc;
            rDesc.byteSize = 2 * sizeof(std::uint32_t);
            rDesc.cpuAccess = nvrhi::CpuAccessMode::Read;
            rDesc.debugName = "CullCountReadback";
            rb = device->createBuffer(rDesc);
            if (!rb) { outError = "createBuffer failed for cull readback"; return false; }
        }
        // M13.1：可见簇列表回读环形（2 槽，每槽 = 全簇 id 列表 + 尾部 4B 可见数；
        // 拍板 A 的延迟消费源）。cull 链在 rt 模式下无剔除 dispatch（frustum 恒关）
        // → 恒无数据，TLAS 走全簇恒等列表；数据通路只在该链真正跑剔除时激活。
        if (clusterBlasRequested_) {
            vlListBytes_ = static_cast<std::uint64_t>(clusterCount_) * sizeof(std::uint32_t);
            for (auto& rb : vlReadback_) {
                nvrhi::BufferDesc rDesc;
                rDesc.byteSize = vlListBytes_ + sizeof(std::uint32_t);
                rDesc.cpuAccess = nvrhi::CpuAccessMode::Read;
                rDesc.debugName = "ClusterVlReadback";
                rb = device->createBuffer(rDesc);
                if (!rb) { outError = "createBuffer failed for cluster vl readback"; return false; }
            }
        }
    }

    // ---- 5. 一次性上传：白占位贴图 + 三张 SSBO + indirect args + identity 索引 ----
    nvrhi::CommandListHandle upload = device->createCommandList();
    upload->open();
    const std::uint8_t white[4] = { 255, 255, 255, 255 };
    upload->writeTexture(texture_, 0, 0, white, sizeof(white));

    upload->beginTrackingBufferState(vertexPool_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(vertexPool_, vertexPool.data(), vertexPool.size() * sizeof(float));
    upload->setPermanentBufferState(vertexPool_, nvrhi::ResourceStates::ShaderResource);
    upload->beginTrackingBufferState(localIndices_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(localIndices_, localIndices.data(), localIndices.size() * sizeof(std::uint32_t));
    upload->setPermanentBufferState(localIndices_, nvrhi::ResourceStates::ShaderResource);
    upload->beginTrackingBufferState(clusterMeta_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(clusterMeta_, clusterMeta.data(), clusterMeta.size() * sizeof(std::uint32_t));
    upload->setPermanentBufferState(clusterMeta_, nvrhi::ResourceStates::ShaderResource);

    // M4.1：包围球（只读 SRV）+ 可见列表（初始恒等映射；permanent 态 UnorderedAccess，
    // 帧内 compute 写 UAV、VS 读 SRV，NVRHI 状态跟踪负责插转换）。
    if (frustumCull_) {
        upload->beginTrackingBufferState(clusterSpheres_, nvrhi::ResourceStates::CopyDest);
        upload->writeBuffer(clusterSpheres_, clusterSpheres.data(),
                            clusterSpheres.size() * sizeof(float));
        upload->setPermanentBufferState(clusterSpheres_, nvrhi::ResourceStates::ShaderResource);
    }
    // M5.1：恒等列表恒上传——frustum off 时 VS 经它直通（M4.0 语义）。
    // M-WAT1：用成员 clusterCount_（= 网格簇 + 水体伪簇）——局部 clusterCount
    // 只有网格簇，水簇会被截掉不画（首拍实锤）。
    {
        std::vector<std::uint32_t> identityClusters(clusterCount_);
        for (std::uint32_t i = 0; i < clusterCount_; ++i) identityClusters[i] = i;
        // M4.1：可见列表不钉 permanent 态——同一帧内 compute 写 UAV、VS 读 SRV、
        // 由状态跟踪动态晋升（permanent 态会报 "doesn't have the right state bits"）。
        upload->beginTrackingBufferState(visibleList_, nvrhi::ResourceStates::CopyDest);
        upload->writeBuffer(visibleList_, identityClusters.data(),
                            identityClusters.size() * sizeof(std::uint32_t));
    }

    nvrhi::DrawIndexedIndirectArguments args;
    args.setIndexCount(stride)
        .setInstanceCount(frustumCull_ ? 0u : clusterCount_)
        .setStartIndexLocation(0)
        .setBaseVertexLocation(0)
        .setStartInstanceLocation(0);
    // M4.1：剔除开启时每帧用这份模板整体重写 args（instanceCount=0，atomicAdd 从零累加）。
    cullArgsReset_ = args;
    cullArgsReset_.setInstanceCount(0);
    visbufArgsFull_ = args;   // M-FT2：全量模板（r.water 过渡重写用）
    upload->beginTrackingBufferState(indirectArgs_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(indirectArgs_, &args, sizeof(args));
    if (frustumCull_) {
        // M4.1：args 同帧三态轮转（writeBuffer=CopyDest → compute=UAV → draw=
        // IndirectArgument），保持动态跟踪由状态跟踪插转换；钉 permanent 会报错。
        for (auto& rb : cullReadback_) {
            upload->beginTrackingBufferState(rb, nvrhi::ResourceStates::CopyDest);
            upload->setPermanentBufferState(rb, nvrhi::ResourceStates::CopyDest);
        }
        // M13.1：可见列表回读槽 permanent CopyDest（同 cullReadback_ 口径）。
        for (auto& rb : vlReadback_) {
            if (rb) {
                upload->beginTrackingBufferState(rb, nvrhi::ResourceStates::CopyDest);
                upload->setPermanentBufferState(rb, nvrhi::ResourceStates::CopyDest);
            }
        }
        // M5.2：三角计数器初始清零（动态跟踪，与 args 同款轮转）。
        const std::uint32_t triZero = 0;
        upload->beginTrackingBufferState(triCounter_, nvrhi::ResourceStates::CopyDest);
        upload->writeBuffer(triCounter_, &triZero, sizeof(triZero));
    } else if (waterClusterCount_ == 0) {
        // M4.0 路径：args 恒 IndirectArgument，钉 permanent 与历史行为一致。
        // M-FT2（Q5=A）：水场景不钉（r.water 运行时关/开需每帧重写 instance 数，
        // 走 draw() 头部受控三态写）；非水场景零改动。
        upload->setPermanentBufferState(indirectArgs_, nvrhi::ResourceStates::IndirectArgument);
    }

    upload->beginTrackingBufferState(identityIndex_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(identityIndex_, identity.data(), identity.size() * sizeof(std::uint32_t));
    upload->setPermanentBufferState(identityIndex_, nvrhi::ResourceStates::IndexBuffer);
    upload->close();
    device->executeCommandList(upload);

    cull_ = true;
    modelName_ = nmeshFile;
    // 全簇全画，总三角形 = 各簇 triCount 之和（与 cluster 模式的截图几何一致）。
    // 多资产 = 各链求和。
    std::uint32_t totalTri = 0;
    for (const auto& chain : nms)
        for (const auto& m : chain.meshlets) totalTri += m.triangleCount;
    triangleCount_ = totalTri;

    nl::core::log::infoCh("scene", "cull (vertex pulling) scene ready: ", nmeshFile,
                        " | chains=", nms.size(),
                        " | meshlets=", clusterCount,
                        " | triangles=", triangleCount_,
                        " | stride=", stride,
                        " | frustum=", frustumCull_ ? "on (compute cull pass)" : "off",
                        " | shader=", shaderSuffix);
    return true;
}

// M5.1（S5.1）：GPU DAG 遍历选层场景。声明见 scene.hpp。
// 图形侧与 M4.0/4.1 同构（SSBO vertex pulling + 可见列表 + indirect draw，vsCull/psCull
// 原样复用——多层拼接 meta 已重定基，VS 寻址 clusterId*4 不变），差异只在：
//   1) 数据 = 全部 .lodN.nmesh 层拼接（vertexBase/localBase 重定基）；
//   2) 新增 DAG 拍平 SSBO（误差/层级/生成组/组成员 CSR）；
//   3) compute 换 dag.slang csDag（显式栈遍历，输出仍是 u0/u1 同一接口）。
// 刻意不复用 initCull 的资源（M4 路径冻结保回归），样板代码重复是已接受的代价。
bool Scene::initDag(nvrhi::IDevice* device, const char* shaderSuffix,
                    const char* vsEntry, const char* psEntry,
                    const char* nmeshFile, std::string& outError) {
    shaderSuffix_ = shaderSuffix;   // M-P3：供 dbgLines_.ensure 定位 debug_line 字节码
    frustumCull_ = true;          // 复用 M4 的 indirect + 计时 + 回读路径开关
    cullTimer_.setLabel("dag");   // resolve 日志标明这是 dag 遍历实例

    // ---- 1. shader：vsCull/psCull 与 M4 同一份；compute 读 dag.cs.<suffix> ----
    auto shaderPath = [shaderSuffix](const char* artifact) {
        return nl::core::paths::shaderDir() + "/model." + artifact + "." + shaderSuffix;
    };
    std::vector<std::uint8_t> vsBlob, psBlob;
    if (!readFileBytes(shaderPath("vscull").c_str(), vsBlob) ||
        !readFileBytes(shaderPath("pscull").c_str(), psBlob)) {
        outError = std::string("failed to load cull shaders (") + shaderSuffix +
                   ") from " + nl::core::paths::shaderDir();
        return false;
    }
    nvrhi::ShaderDesc vsDesc;
    vsDesc.setShaderType(nvrhi::ShaderType::Vertex).setEntryName(vsEntry);
    nvrhi::ShaderDesc psDesc;
    psDesc.setShaderType(nvrhi::ShaderType::Pixel).setEntryName(psEntry);
    vsCull_ = device->createShader(vsDesc, vsBlob.data(), vsBlob.size());
    psCull_ = device->createShader(psDesc, psBlob.data(), psBlob.size());
    if (!vsCull_ || !psCull_) { outError = "createShader failed for dag graphics shaders"; return false; }

    // ---- 2. 逐层加载 + 拍平拼接 ----
    // 真拆多资产（2026-11-23）：链列表非空 = 每链独立加载 <stem>.lodN 层序列，
    // 多棵 DAG 并排拍平（顶点/簇/组基址跨链累计，血缘只在链内成立）；空 =
    // 单资产老路径逐字节不变。层号跨链连续编号（dag traverse 选层语义不变）。
    const std::string ext = ".nmesh";
    std::vector<std::string> chainStems;            // 各链 lod stem
    if (!naniteAssets_.empty()) {
        for (const auto& spec : naniteAssets_) {
            std::string stem = spec.nmeshFile;
            if (stem.size() < ext.size() ||
                stem.compare(stem.size() - ext.size(), ext.size(), ext) != 0) {
                outError = std::string("dag scene expects a .nmesh file, got '") + stem + "'";
                return false;
            }
            stem.resize(stem.size() - ext.size());
            chainStems.push_back(stem);
        }
    } else {
        std::string stem(nmeshFile ? nmeshFile : "");
        if (stem.size() < ext.size() ||
            stem.compare(stem.size() - ext.size(), ext.size(), ext) != 0) {
            outError = std::string("dag scene expects a .nmesh file, got '") + stem + "'";
            return false;
        }
        stem.resize(stem.size() - ext.size());
        chainStems.push_back(stem);
    }

    constexpr int kMaxLevels = 16;
    std::vector<std::vector<nl::core::NMeshData>> chainLevels(chainStems.size());
    for (std::size_t a = 0; a < chainStems.size(); ++a) {
        for (int L = 0; L < kMaxLevels; ++L) {
            const std::string path = std::string(nl::core::paths::meshletDir() + "/") +
                                     chainStems[a] + ".lod" + std::to_string(L) + ".nmesh";
            nl::core::NMeshData nm;
            std::string err;
            if (!nl::core::loadNMesh(path.c_str(), nm, err)) break;   // 连续层到此为止
            if (nm.meshlets.empty() || nm.triangles.empty()) break;
            chainLevels[a].push_back(std::move(nm));
        }
        if (chainLevels[a].size() < 2) {
            outError = chainStems[a] +
                       ": dag scene needs >= 2 consecutive <stem>.lodN.nmesh levels under " +
                       nl::core::paths::meshletDir();
            return false;
        }
        for (std::size_t L = 0; L < chainLevels[a].size(); ++L) {
            if (!chainLevels[a][L].lodMeta.dagPresent ||
                chainLevels[a][L].lodMeta.clusterGroup.size() !=
                    chainLevels[a][L].meshlets.size()) {
                outError = chainStems[a] + ".lod" + std::to_string(L) +
                           ".nmesh has no DAG lineage (meta version 2 required)";
                return false;
            }
        }
    }

    // M8.0：fallback 在链最细层 lod0 的 'NFLB' 段（S3 落定），用它预建 BLAS。
    // initHiz 走本函数，dag/hiz 两模式由此覆盖；无 fallback 的资产跳过不拦路。
    // 多资产：每链各建（blasReady_ 只拦已真建过 BLAS 的后续链；skip 分支不置位）。
    for (std::size_t a = 0; a < chainLevels.size(); ++a) {
        if (!initBlas(device, chainLevels[a][0],
                      (chainStems[a] + ".lod0.nmesh").c_str(), outError)) return false;
    }

    // 拼接目标数组（M4.0 同布局；vertexBase 重定基，vsCull 寻址不变；
    // localBase 逐簇取 localIndices.size()，天然就是全局地址，无需额外重定基）。
    std::vector<float>         vertexPool;
    std::vector<std::uint32_t> localIndices, clusterMeta;
    std::vector<float>         clusterSpheresF, clusterErrorsF;
    std::vector<float>         groupsF;          // 每组 2×float4：(cx,cy,cz,r),(err,first,count,0)
    std::vector<std::uint32_t> membersF, genGroupF, levelF;
    std::uint32_t gvBase = 0, gcBase = 0, ggBase = 0;
    std::uint32_t maxTriCount = 0, finestTri = 0;
    std::vector<std::uint32_t> levelClusterCount;

    std::uint32_t dagLevelCount = 0;                // 全局层总数（跨链连续编号）
    for (std::size_t a = 0; a < chainLevels.size(); ++a) {
        const std::uint32_t chainLevelCount =
            static_cast<std::uint32_t>(chainLevels[a].size());
        for (std::uint32_t L = 0; L < chainLevelCount; ++L, ++dagLevelCount) {
            const auto& nm = chainLevels[a][L];
            const std::uint32_t lc = static_cast<std::uint32_t>(nm.meshlets.size());
            levelClusterCount.push_back(lc);

            for (std::uint32_t c = 0; c < lc; ++c) {
                const auto& meshlet = nm.meshlets[c];
                if (meshlet.triangleCount > maxTriCount) maxTriCount = meshlet.triangleCount;
                const std::uint32_t localBase = static_cast<std::uint32_t>(localIndices.size());
                const std::uint32_t base = meshlet.triangleOffset;
                for (std::uint32_t t = 0; t < meshlet.triangleCount; ++t)
                    for (int k = 0; k < 3; ++k)
                        localIndices.push_back(nm.triangles[base + t * 3 +
                                                            static_cast<std::uint32_t>(k)]);
                clusterMeta.push_back(meshlet.vertexOffset + gvBase);
                clusterMeta.push_back(meshlet.triangleCount);
                clusterMeta.push_back(localBase);
                clusterMeta.push_back(0);
                const auto& b = nm.bounds[c];
                clusterSpheresF.insert(clusterSpheresF.end(), {b.sphere[0], b.sphere[1],
                                                               b.sphere[2], b.sphere[3]});
                clusterErrorsF.push_back(b.error);
                levelF.push_back(dagLevelCount);    // 全局层号（跨链连续）
            }
            for (const auto& mv : nm.vertices) {
                vertexPool.insert(vertexPool.end(),
                                  {mv.pos[0], mv.pos[1], mv.pos[2],
                                   mv.normal[0], mv.normal[1], mv.normal[2],
                                   mv.uv[0], mv.uv[1],
                                   mv.uv1[0], mv.uv1[1]});   // #11
            }

            // 组记录 + 成员 CSR。成员方向不保证连续（2026-11-08 资产实测 lod0 全部
            // 31 组非连续），所以拍成显式列表而非区间——bevy cull_bvh 节点同样显式存
            // child_offset+count，同因。
            for (std::uint32_t g = 0; g < nm.lodMeta.dagGroups.size(); ++g) {
                const auto& dg = nm.lodMeta.dagGroups[g];
                groupsF.insert(groupsF.end(), {dg.sphere[0], dg.sphere[1], dg.sphere[2], dg.sphere[3]});
                const std::uint32_t memberFirst = static_cast<std::uint32_t>(membersF.size());
                std::uint32_t memberCount = 0;
                for (std::uint32_t c = 0; c < lc; ++c) {
                    if (nm.lodMeta.clusterGroup[c] == g) {
                        membersF.push_back(gcBase + c);
                        ++memberCount;
                    }
                }
                // first/count 打包进 float：全局值 < 2^24，float 精确无损（324 量级）。
                groupsF.insert(groupsF.end(),
                               {dg.error, static_cast<float>(memberFirst),
                                static_cast<float>(memberCount), 0.f});
            }

            // 生成方向区间反转：链内 level L 的组（genFirst/genCount 指 L+1 层局部
            // 簇号，不变量实测：恰一生成组、无重叠无遗漏）→ L+1 层每簇的生成组
            // （全局组号）。多资产：血缘只在链内——L+1 引用同链下一层。
            if (L + 1 < chainLevelCount) {
                const std::uint32_t nextBase = gcBase + lc;
                for (std::uint32_t g = 0; g < nm.lodMeta.dagGroups.size(); ++g) {
                    const auto& dg = nm.lodMeta.dagGroups[g];
                    for (std::uint32_t c = 0; c < dg.genCount; ++c) {
                        const std::uint32_t globalC = nextBase + dg.genFirst + c;
                        if (genGroupF.size() <= globalC) genGroupF.resize(globalC + 1, 0);
                        genGroupF[globalC] = ggBase + g;
                    }
                }
            }
            if (L == 0)
                for (const auto& m : nm.meshlets) finestTri += m.triangleCount;

            gvBase += static_cast<std::uint32_t>(nm.vertices.size());
            gcBase += lc;
            ggBase += static_cast<std::uint32_t>(nm.lodMeta.dagGroups.size());
        }
    }
    genGroupF.resize(gcBase, 0);   // 叶层/未写项补 0（遍历只读有父簇的项）
    if (genGroupF.size() != gcBase) { outError = "dag: genGroup size mismatch"; return false; }

    const std::uint32_t totalClusters = gcBase;
    const std::uint32_t stride = maxTriCount * 3;   // identity 索引缓冲长度
    const std::uint32_t groupTotal = ggBase;
    // 根簇总数 = 各链最粗层簇数之和（拍平循环后、chainLevels 尚未 move 前算好；
    // 多链下根簇不再是连续区间，GPU 遍历 rootBase 单链假设的缺口见 dagRootCount_
    // 赋值处注记）。
    std::uint32_t dagRootTotal = 0;
    for (const auto& cl : chainLevels)
        if (!cl.empty()) dagRootTotal += static_cast<std::uint32_t>(cl.back().meshlets.size());
    // M5.0 投影球：各链最粗层（链尾）联合球。在 cluster-blas move 掉 chainLevels
    // 之前算完（球心 + 半径一次落定，落位段直接消费）。
    float sphereCx = 0.f, sphereCy = 0.f, sphereCz = 0.f, sphereR = 0.f;
    bool  sphereValid = false;
    {
        float minx = 1e30f, miny = 1e30f, minz = 1e30f;
        float maxx = -1e30f, maxy = -1e30f, maxz = -1e30f;
        for (const auto& cl : chainLevels) {
            if (cl.empty()) continue;
            for (const auto& mv : cl.back().vertices) {
                minx = std::min(minx, mv.pos[0]); maxx = std::max(maxx, mv.pos[0]);
                miny = std::min(miny, mv.pos[1]); maxy = std::max(maxy, mv.pos[1]);
                minz = std::min(minz, mv.pos[2]); maxz = std::max(maxz, mv.pos[2]);
            }
        }
        if (maxx >= minx) {
            const float cx = (minx + maxx) * 0.5f, cy = (miny + maxy) * 0.5f,
                        cz = (minz + maxz) * 0.5f;
            float r2 = 0.f;
            for (const auto& cl : chainLevels) {
                if (cl.empty()) continue;
                for (const auto& mv : cl.back().vertices) {
                    const float dx = mv.pos[0] - cx, dy = mv.pos[1] - cy, dz = mv.pos[2] - cz;
                    r2 = std::max(r2, dx * dx + dy * dy + dz * dz);
                }
            }
            sphereCx = cx; sphereCy = cy; sphereCz = cz;
            sphereR = std::sqrt(r2);
            sphereValid = true;
        }
    }

    // M13.0（S13）：--cluster-blas 时逐簇预建 BLAS（S13-PLAN M13.0）。专用 slab
    // 从 CPU 侧数据展开；用户显式开启的路径失败按硬错误拦路。多资产：把各链全部
    // 层按拍平顺序 move 进临时扁平数组（NMeshData move = 堆指针转移，零数据拷贝），
    // "层连续拼接"语义在全局层序下与单链一致。
    if (clusterBlasRequested_) {
        std::vector<nl::core::NMeshData> flatLevels;
        for (auto& cl : chainLevels)
            for (auto& l : cl) flatLevels.push_back(std::move(l));
        if (!initClusterBlas(device, flatLevels.data(), flatLevels.size(), outError)) return false;
    }

    // ---- 3. 建 GPU 资源：图形侧与 initCull 同构（M4.0 样板），DAG 侧另加 ----
    nvrhi::BufferDesc cbDesc;
    cbDesc.byteSize = sizeof(SceneConstants);
    cbDesc.isConstantBuffer = true;
    cbDesc.isVolatile = true;
    cbDesc.maxVersions = 16;
    cbDesc.debugName = "SceneConstants";
    constants_ = device->createBuffer(cbDesc);
    if (!constants_) { outError = "createBuffer failed for volatile constant buffer"; return false; }

    nvrhi::BufferDesc dcbDesc = cbDesc;
    dcbDesc.byteSize = 128;  // 4×float4 + float4x4：DagConstants（dag.slang b0）
                             //   M6.1 扩：g_dagHiz（开关/视口宽）+ g_dagView（球投影）
    dcbDesc.debugName = "DagConstants";
    dagConstants_ = device->createBuffer(dcbDesc);
    if (!dagConstants_) { outError = "createBuffer failed for dag constants"; return false; }

    // M6.1：dag.slang t8 占位纹理（1x1 R32F）。非 hiz 模式 / 金字塔未就绪时绑定
    // 它 + g_dagHiz.x=0，shader 侧直接跳过遮挡测试（分支预测友好，无采样代价风险）。
    nvrhi::TextureDesc hdtDesc;
    hdtDesc.width = 1; hdtDesc.height = 1;
    hdtDesc.format = nvrhi::Format::R32_FLOAT;
    hdtDesc.initialState = nvrhi::ResourceStates::ShaderResource;
    hdtDesc.keepInitialState = true;
    hdtDesc.debugName = "HizDummy1x1";
    hizDummyTex_ = device->createTexture(hdtDesc);
    if (!hizDummyTex_) { outError = "createTexture failed for hiz dummy"; return false; }

    nvrhi::TextureDesc texDesc;
    texDesc.width = 1; texDesc.height = 1;
    texDesc.format = nvrhi::Format::RGBA8_UNORM;
    texDesc.debugName = "DagWhite1x1";
    texDesc.initialState = nvrhi::ResourceStates::ShaderResource;
    texDesc.keepInitialState = true;
    texture_ = device->createTexture(texDesc);
    if (!texture_) { outError = "createTexture failed for dag dummy texture"; return false; }

    nvrhi::SamplerDesc samplerDesc;
    samplerDesc.setAllFilters(true).setAllAddressModes(nvrhi::SamplerAddressMode::Wrap);
    sampler_ = device->createSampler(samplerDesc);
    if (!sampler_) { outError = "createSampler failed"; return false; }

    auto makeSsbo = [&](const char* name, std::uint32_t byteSize, nvrhi::BufferHandle& out) {
        nvrhi::BufferDesc d;
        d.byteSize = byteSize;
        d.structStride = 4;
        d.debugName = name;
        out = device->createBuffer(d);
        return out != nullptr;
    };
    if (!makeSsbo("DagVertexPool",
                  static_cast<std::uint32_t>(vertexPool.size() * sizeof(float)), vertexPool_))
        { outError = "createBuffer failed for dag vertex pool"; return false; }
    if (!makeSsbo("DagLocalIndices",
                  static_cast<std::uint32_t>(localIndices.size() * sizeof(std::uint32_t)), localIndices_))
        { outError = "createBuffer failed for dag local indices"; return false; }
    if (!makeSsbo("DagClusterMeta",
                  static_cast<std::uint32_t>(clusterMeta.size() * sizeof(std::uint32_t)), clusterMeta_))
        { outError = "createBuffer failed for dag cluster meta"; return false; }
    if (!makeSsbo("DagClusterSpheres",
                  static_cast<std::uint32_t>(clusterSpheresF.size() * sizeof(float)), clusterSpheres_))
        { outError = "createBuffer failed for dag cluster spheres"; return false; }
    if (!makeSsbo("DagClusterErrors",
                  static_cast<std::uint32_t>(clusterErrorsF.size() * sizeof(float)), dagClusterErrors_))
        { outError = "createBuffer failed for dag cluster errors"; return false; }
    if (!makeSsbo("DagGroups",
                  static_cast<std::uint32_t>(groupsF.size() * sizeof(float)), dagGroups_))
        { outError = "createBuffer failed for dag groups"; return false; }
    if (!makeSsbo("DagMembers",
                  static_cast<std::uint32_t>(membersF.size() * sizeof(std::uint32_t)), dagMembers_))
        { outError = "createBuffer failed for dag members"; return false; }
    if (!makeSsbo("DagGenGroup",
                  static_cast<std::uint32_t>(genGroupF.size() * sizeof(std::uint32_t)), dagGenGroup_))
        { outError = "createBuffer failed for dag gen group"; return false; }
    if (!makeSsbo("DagClusterLevel",
                  static_cast<std::uint32_t>(levelF.size() * sizeof(std::uint32_t)), dagClusterLevel_))
        { outError = "createBuffer failed for dag cluster level"; return false; }
    // 组展开声明标志：每帧 writeBuffer(CopyDest) 清零 → compute UAV(atomicExchange)，
    // 状态由 NVRHI 动态跟踪插转换（visibleList 同款三态纪律）。
    {
        nvrhi::BufferDesc exDesc;
        exDesc.byteSize = groupTotal * sizeof(std::uint32_t);
        exDesc.structStride = 4;
        exDesc.canHaveUAVs = true;
        exDesc.initialState = nvrhi::ResourceStates::CopyDest;
        exDesc.keepInitialState = true;
        exDesc.debugName = "DagGroupExpanded";
        dagGroupExpanded_ = device->createBuffer(exDesc);
    }
    if (!dagGroupExpanded_) { outError = "createBuffer failed for dag group expanded"; return false; }

    // 可见列表：容量 = 全层簇总和（不变量：每簇至多被 emit 一次，不可能越界）。
    nvrhi::BufferDesc vlDesc;
    vlDesc.byteSize = totalClusters * sizeof(std::uint32_t);
    vlDesc.structStride = 4;
    vlDesc.canHaveUAVs = true;
    vlDesc.initialState = nvrhi::ResourceStates::CopyDest;
    vlDesc.keepInitialState = true;
    vlDesc.debugName = "DagVisibleList";
    visibleList_ = device->createBuffer(vlDesc);
    if (!visibleList_) { outError = "createBuffer failed for dag visible list"; return false; }

    nvrhi::BufferDesc iaDesc;
    iaDesc.byteSize = sizeof(nvrhi::DrawIndexedIndirectArguments);
    iaDesc.isDrawIndirectArgs = true;
    iaDesc.structStride = 4;
    iaDesc.canHaveUAVs = true;
    iaDesc.debugName = "DagIndirectArgs";
    iaDesc.initialState = nvrhi::ResourceStates::CopyDest;
    iaDesc.keepInitialState = true;    // 同帧三态轮转（M4.1 同款）
    indirectArgs_ = device->createBuffer(iaDesc);
    if (!indirectArgs_) { outError = "createBuffer failed for dag indirect args"; return false; }

    std::vector<std::uint32_t> identity(stride);
    for (std::uint32_t i = 0; i < stride; ++i) identity[i] = i;
    nvrhi::BufferDesc ibDesc;
    ibDesc.byteSize = identity.size() * sizeof(std::uint32_t);
    ibDesc.isIndexBuffer = true;
    ibDesc.debugName = "DagIdentityIndex";
    ibDesc.initialState = nvrhi::ResourceStates::CopyDest;
    identityIndex_ = device->createBuffer(ibDesc);
    if (!identityIndex_) { outError = "createBuffer failed for dag identity index"; return false; }

    // 图形绑定（t0 贴图 + s0 sampler + b0 常量 + t1/t2/t3 SSBO + t4 可见列表）——M4 同构。
    nvrhi::BindingLayoutDesc layoutDesc;
    layoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::Sampler(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(4));
    cullBindingLayout_ = device->createBindingLayout(layoutDesc);
    if (!cullBindingLayout_) { outError = "createBindingLayout failed for dag"; return false; }

    nvrhi::BindingSetDesc setDesc;
    setDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(0, texture_))
           .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_))
           .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, vertexPool_))
           .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(2, localIndices_))
           .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(3, clusterMeta_))
           .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(4, visibleList_));
    cullBindingSet_ = device->createBindingSet(setDesc, cullBindingLayout_);
    if (!cullBindingSet_) { outError = "createBindingSet failed for dag"; return false; }

    // DAG 遍历 compute 绑定（dag.slang 寄存器一一对应）：
    //   b0 DagConstants / t1 spheres / t2 errors / t3 groups / t4 members /
    //   t5 genGroup / t6 levels / t7 clusterMeta（M5.2）/ t8 hiz 金字塔（M6.1）/
    //   u0 visibleList / u1 args / u2 expanded / u3 triCounter（M5.2）。
    // M5.2：GPU 原子计数器（与 initCull 同款；dag 模式不调 initCull，各自建）。
    // M6.2：扩到 2 uint —— [0] = 可见三角数，[1] = 被 Hi-Z 剔除的簇节点数。
    nvrhi::BufferDesc tDesc;
    tDesc.byteSize = 2 * sizeof(std::uint32_t);
    tDesc.structStride = sizeof(std::uint32_t);
    tDesc.canHaveUAVs = true;
    tDesc.initialState = nvrhi::ResourceStates::CopyDest;
    tDesc.keepInitialState = true;
    tDesc.debugName = "DagTriCounter";
    triCounter_ = device->createBuffer(tDesc);
    if (!triCounter_) { outError = "createBuffer failed for dag tri counter"; return false; }

    nvrhi::BindingLayoutDesc dLayoutDesc;
    dLayoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(4))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(5))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(6))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(7))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(8))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(2))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(3));
    dagComputeLayout_ = device->createBindingLayout(dLayoutDesc);
    if (!dagComputeLayout_) { outError = "createBindingLayout failed for dag compute"; return false; }

    // 两个 set：关闭态（t8=dummy）与 hiz 态（t8=真金字塔，ensureHizTargets 建）。
    // §2.7：每管线单一 BindingSet——两个 set 内容互斥，每帧只绑一个，不并存。
    {
        nvrhi::BindingSetDesc dSetDesc;
        dSetDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, dagConstants_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, clusterSpheres_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(2, dagClusterErrors_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(3, dagGroups_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(4, dagMembers_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(5, dagGenGroup_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(6, dagClusterLevel_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(7, clusterMeta_))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(8, hizDummyTex_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(0, visibleList_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(1, indirectArgs_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(2, dagGroupExpanded_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(3, triCounter_));
        dagComputeSet_ = device->createBindingSet(dSetDesc, dagComputeLayout_);
        if (!dagComputeSet_) { outError = "createBindingSet failed for dag compute"; return false; }
    }

    {
        auto dagShaderPath = [shaderSuffix](const char* artifact) {
            return nl::core::paths::shaderDir() + "/dag." + artifact + "." + shaderSuffix;
        };
        std::vector<std::uint8_t> csBlob;
        if (!readFileBytes(dagShaderPath("cs").c_str(), csBlob)) {
            outError = std::string("failed to load dag compute shader (") + shaderSuffix +
                       ") from " + nl::core::paths::shaderDir();
            return false;
        }
        nvrhi::ShaderDesc csDesc;
        // 入口名 "main"：SPIR-V 恒 main；DX12 忽略（§2.4 两阶段规则，M4.1 同款）。
        csDesc.setShaderType(nvrhi::ShaderType::Compute).setEntryName("main");
        csDag_ = device->createShader(csDesc, csBlob.data(), csBlob.size());
        if (!csDag_) { outError = "createShader failed for dag compute"; return false; }
        nvrhi::ComputePipelineDesc cpDesc;
        cpDesc.setComputeShader(csDag_).addBindingLayout(dagComputeLayout_);
        dagComputePSO_ = device->createComputePipeline(cpDesc);
        if (!dagComputePSO_) { outError = "createComputePipeline failed for dag"; return false; }
    }

    // 回读环形（M4.1 同款，M5.2 起 8B；M6.2 起 16B：[0]=可见簇数 [4]=可见三角数
    // [8]=被 Hi-Z 剔除簇节点数，dag 遍历同样每帧回读；hiz 模式 ensureHizTargets
    // 重建时再加 [12]=金字塔最高 mip）。
    for (auto& rb : cullReadback_) {
        nvrhi::BufferDesc rDesc;
        rDesc.byteSize = 4 * sizeof(std::uint32_t);
        rDesc.cpuAccess = nvrhi::CpuAccessMode::Read;
        rDesc.debugName = "DagCountReadback";
        rb = device->createBuffer(rDesc);
        if (!rb) { outError = "createBuffer failed for dag readback"; return false; }
    }

    // M13.1：可见簇列表回读环形（2 槽，每槽 = 全簇 id 列表 + 尾部 4B 可见数；
    // 拍板 A 的延迟消费源——S5 遍历的动态 cut 列表整表拷入，pollClusterVisible
    // 延迟两帧消费）。
    if (clusterBlasRequested_) {
        vlListBytes_ = static_cast<std::uint64_t>(clusterCount_) * sizeof(std::uint32_t);
        for (auto& rb : vlReadback_) {
            nvrhi::BufferDesc rDesc;
            rDesc.byteSize = vlListBytes_ + sizeof(std::uint32_t);
            rDesc.cpuAccess = nvrhi::CpuAccessMode::Read;
            rDesc.debugName = "ClusterVlReadback";
            rb = device->createBuffer(rDesc);
            if (!rb) { outError = "createBuffer failed for dag vl readback"; return false; }
        }
    }

    // ---- 4. 一次性上传（M4.0 同款状态纪律）----
    nvrhi::CommandListHandle upload = device->createCommandList();
    upload->open();
    const std::uint8_t white[4] = { 255, 255, 255, 255 };
    upload->writeTexture(texture_, 0, 0, white, sizeof(white));

    upload->beginTrackingBufferState(vertexPool_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(vertexPool_, vertexPool.data(), vertexPool.size() * sizeof(float));
    upload->setPermanentBufferState(vertexPool_, nvrhi::ResourceStates::ShaderResource);
    upload->beginTrackingBufferState(localIndices_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(localIndices_, localIndices.data(), localIndices.size() * sizeof(std::uint32_t));
    upload->setPermanentBufferState(localIndices_, nvrhi::ResourceStates::ShaderResource);
    upload->beginTrackingBufferState(clusterMeta_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(clusterMeta_, clusterMeta.data(), clusterMeta.size() * sizeof(std::uint32_t));
    upload->setPermanentBufferState(clusterMeta_, nvrhi::ResourceStates::ShaderResource);
    upload->beginTrackingBufferState(clusterSpheres_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(clusterSpheres_, clusterSpheresF.data(),
                        clusterSpheresF.size() * sizeof(float));
    upload->setPermanentBufferState(clusterSpheres_, nvrhi::ResourceStates::ShaderResource);
    upload->beginTrackingBufferState(dagClusterErrors_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(dagClusterErrors_, clusterErrorsF.data(),
                        clusterErrorsF.size() * sizeof(float));
    upload->setPermanentBufferState(dagClusterErrors_, nvrhi::ResourceStates::ShaderResource);
    upload->beginTrackingBufferState(dagGroups_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(dagGroups_, groupsF.data(), groupsF.size() * sizeof(float));
    upload->setPermanentBufferState(dagGroups_, nvrhi::ResourceStates::ShaderResource);
    upload->beginTrackingBufferState(dagMembers_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(dagMembers_, membersF.data(), membersF.size() * sizeof(std::uint32_t));
    upload->setPermanentBufferState(dagMembers_, nvrhi::ResourceStates::ShaderResource);
    upload->beginTrackingBufferState(dagGenGroup_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(dagGenGroup_, genGroupF.data(), genGroupF.size() * sizeof(std::uint32_t));
    upload->setPermanentBufferState(dagGenGroup_, nvrhi::ResourceStates::ShaderResource);
    upload->beginTrackingBufferState(dagClusterLevel_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(dagClusterLevel_, levelF.data(), levelF.size() * sizeof(std::uint32_t));
    upload->setPermanentBufferState(dagClusterLevel_, nvrhi::ResourceStates::ShaderResource);
    std::vector<std::uint32_t> expandedZeros(groupTotal, 0);
    upload->beginTrackingBufferState(dagGroupExpanded_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(dagGroupExpanded_, expandedZeros.data(), expandedZeros.size() * sizeof(std::uint32_t));

    std::vector<std::uint32_t> identityClusters(totalClusters);
    for (std::uint32_t i = 0; i < totalClusters; ++i) identityClusters[i] = i;
    upload->beginTrackingBufferState(visibleList_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(visibleList_, identityClusters.data(),
                        identityClusters.size() * sizeof(std::uint32_t));

    nvrhi::DrawIndexedIndirectArguments args;
    args.setIndexCount(stride)
        .setInstanceCount(0u)
        .setStartIndexLocation(0)
        .setBaseVertexLocation(0)
        .setStartInstanceLocation(0);
    cullArgsReset_ = args;   // dag 遍历每帧同款重写（instanceCount 由 GPU atomicAdd 重建）
    upload->beginTrackingBufferState(indirectArgs_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(indirectArgs_, &args, sizeof(args));
    for (auto& rb : cullReadback_) {
        upload->beginTrackingBufferState(rb, nvrhi::ResourceStates::CopyDest);
        upload->setPermanentBufferState(rb, nvrhi::ResourceStates::CopyDest);
    }
    // M13.1：可见列表回读槽 permanent CopyDest（同 cullReadback_ 口径）。
    for (auto& rb : vlReadback_) {
        if (rb) {
            upload->beginTrackingBufferState(rb, nvrhi::ResourceStates::CopyDest);
            upload->setPermanentBufferState(rb, nvrhi::ResourceStates::CopyDest);
        }
    }
    // M5.2：三角计数器初始清零（动态跟踪，writeBuffer/UAV/CopySource 轮转）。
    // M6.2：两个槽（tris + occluded）一起清。
    const std::uint32_t dagTriZero[2] = {0, 0};
    upload->beginTrackingBufferState(triCounter_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(triCounter_, dagTriZero, sizeof(dagTriZero));

    upload->beginTrackingBufferState(identityIndex_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(identityIndex_, identity.data(), identity.size() * sizeof(std::uint32_t));
    upload->setPermanentBufferState(identityIndex_, nvrhi::ResourceStates::IndexBuffer);
    upload->close();
    device->executeCommandList(upload);

    // ---- 5. 状态落位 ----
    cull_ = true;
    dag_ = true;
    clusterCount_ = totalClusters;
    // 根簇数 = 各链最粗层簇数之和。⚠️ 多链缺口（2026-11-23，如实挂账）：GPU 遍历
    // DagConstants[9] 的根簇基址 = clusterCount_ − rootCount 依赖"最粗层拼在最后"
    // 的单链连续区间假设，多链下根簇分属各链尾、不连续——多链 DAG GPU 遍历需要
    // 根段表（dag.slang + DagConstants 扩展）。当前 nanite 城主路径 = visbuf
    // pulling 链（不消费 dag 遍历），多链遍历消费在 RT/选层里程碑落地。
    dagRootCount_ = dagRootTotal;
    dagLevelCount_ = dagLevelCount;
    dagGroupCount_ = groupTotal;
    modelName_ = nmeshFile;
    triangleCount_ = finestTri;
    // M5.0 投影球：dag 模式给最粗层联合球（HUD s5 err 行的数据源口径不变；
    // 多链 = 各链最粗层的联合 bbox，已在拼接段预计算）。
    if (sphereValid) {
        assetSphere_[0] = sphereCx; assetSphere_[1] = sphereCy;
        assetSphere_[2] = sphereCz; assetSphere_[3] = sphereR;
    }

    nl::core::log::infoCh("scene", "dag (traversal) scene ready: ", chainStems.front(),
                        ".lod0..lod", dagLevelCount - 1,
                        " | chains=", chainStems.size(),
                        " | levels=", dagLevelCount,
                        " | clusters=", totalClusters,
                        " | groups=", groupTotal,
                        " | roots=", dagRootCount_,
                        " | triangles(finest)=", triangleCount_,
                        " | stride=", stride,
                        " | shader=", shaderSuffix);
    return true;
}

// M6.0（S6.0）：Hi-Z 深度预通道 + 金字塔（M6.1 拍板：max 最远表面口径）。
// 声明见 scene.hpp。
bool Scene::initHiz(nvrhi::IDevice* device, const char* shaderSuffix,
                    const char* vsEntry, const char* psEntry,
                    const char* nmeshFile, std::string& outError) {
    shaderSuffix_ = shaderSuffix;   // M-P3：供 dbgLines_.ensure 定位 debug_line 字节码
    // S5 遍历场景原样建好——hiz 深度 pass 就画它的 indirect 输出（S6-PLAN 底线：
    // 第二遍剔除的输入接口 = S4 indirect buffer，不另起炉灶）。
    if (!initDag(device, shaderSuffix, vsEntry, psEntry, nmeshFile, outError)) return false;
    hiz_ = true;
    hizDevice_ = device;
    cullTimer_.setLabel("hiz");   // 计时段 = 遍历 + 深度预通道 + 金字塔（resolve 日志区分）

    auto hizPath = [shaderSuffix](const char* artifact) {
        return nl::core::paths::shaderDir() + "/hiz." + artifact + "." + shaderSuffix;
    };
    auto loadShader = [&](const char* artifact, nvrhi::ShaderType type,
                          nvrhi::ShaderHandle& out) -> bool {
        std::vector<std::uint8_t> blob;
        if (!readFileBytes(hizPath(artifact).c_str(), blob)) {
            outError = std::string("failed to load hiz shader ") + artifact +
                       " (" + shaderSuffix + ") from " + nl::core::paths::shaderDir();
            return false;
        }
        nvrhi::ShaderDesc desc;
        // 入口名 "main"：SPIR-V 恒 main；DX12 忽略 setEntryName（§2.4 两阶段规则）。
        desc.setShaderType(type).setEntryName("main");
        out = device->createShader(desc, blob.data(), blob.size());
        if (!out) outError = std::string("createShader failed for hiz ") + artifact;
        return out != nullptr;
    };
    if (!loadShader("vshizdepth", nvrhi::ShaderType::Vertex, vsHizDepth_) ||
        !loadShader("pshizdepth", nvrhi::ShaderType::Pixel, psHizDepth_) ||
        !loadShader("vshizviz", nvrhi::ShaderType::Vertex, vsHizViz_) ||
        !loadShader("pshizviz", nvrhi::ShaderType::Pixel, psHizViz_) ||
        !loadShader("cs", nvrhi::ShaderType::Compute, csHizDown_) ||
        !loadShader("cstop", nvrhi::ShaderType::Compute, csHizTop_)) {
        return false;
    }

    // HizConstants（hiz.slang b1，48B）。每帧写入次数 = 预通道 1 + 金字塔逐级
    // （≤10）+ top 1 + 可视化 1 ≈ 13 次，× frame-in-flight 2 → maxVersions 64 富余。
    nvrhi::BufferDesc hcDesc;
    hcDesc.byteSize = 48;
    hcDesc.isConstantBuffer = true;
    hcDesc.isVolatile = true;
    hcDesc.maxVersions = 64;
    hcDesc.debugName = "HizConstants";
    hizConstants_ = device->createBuffer(hcDesc);
    if (!hizConstants_) { outError = "createBuffer failed for hiz constants"; return false; }

    // 金字塔最高 mip 值落 4B 计数器：每帧 CPU 清零（0xFFFFFFFF=asfloat NaN）→
    // csHizTop 覆写 → copyBuffer 进回读环形槽位偏移 8（pollCullStats 延迟两帧）。
    // 状态口径与 triCounter_（M5.2）完全同款：永久 CopyDest，UAV/CopySource 用途
    // 不做状态迁移——双后端验证过的模式，勿改动态跟踪（会报 Unknown prior state）。
    nvrhi::BufferDesc htDesc;
    htDesc.byteSize = sizeof(std::uint32_t);
    htDesc.structStride = sizeof(std::uint32_t);
    htDesc.canHaveUAVs = true;
    htDesc.initialState = nvrhi::ResourceStates::CopyDest;
    htDesc.keepInitialState = true;
    htDesc.debugName = "HizTopCounter";
    hizTop_ = device->createBuffer(htDesc);
    if (!hizTop_) { outError = "createBuffer failed for hiz top counter"; return false; }

    // 预通道绑定集（单一 set，覆盖 vsHizDepth/psHizDepth 的全部资源需求）：
    // b0 SceneConstants（mvp）+ b1 HizConstants + t1..t4 vertex pulling SSBO。
    // 【教训】本项目 slangc 统一把资源编进 vk set 0（-fvk-b-shift 256 0），而
    // NVRHI Vulkan 的 legacy 模式会把多个 BindingLayout 拆成多个 vk descriptor
    // set——prepass 若拆两套（cullBindingSet_ + b1），b1 落在 vk set 1 而 shader
    // 在 set 0 找它 → 未绑定描述符读出 NaN（M6.0 首跑 mip0 模型像素 = NaN 的根因；
    // DX12 无 set 概念侥幸不炸）。管线要用几个 NVRHI 绑定集，必须保证资源都
    // 归进一个 set（本项目口径：每管线单 set）。
    nvrhi::BindingLayoutDesc hpLayoutDesc;
    hpLayoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(4));
    hizPrepassLayout_ = device->createBindingLayout(hpLayoutDesc);
    if (!hizPrepassLayout_) { outError = "createBindingLayout failed for hiz prepass"; return false; }
    {
        nvrhi::BindingSetDesc hpSetDesc;
        hpSetDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_))
                 .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, hizConstants_))
                 .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, vertexPool_))
                 .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(2, localIndices_))
                 .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(3, clusterMeta_))
                 .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(4, visibleList_));
        hizPrepassSet_ = device->createBindingSet(hpSetDesc, hizPrepassLayout_);
    }
    if (!hizPrepassSet_) { outError = "createBindingSet failed for hiz prepass"; return false; }

    // 金字塔降采样 compute：SRV(0) = mip L-1 单 mip 子资源 + UAV(0) = mip L + b1。
    // 绑定集依赖纹理（尺寸随视口），在 ensureHizTargets 懒建；layout/PSO 此处建。
    nvrhi::BindingLayoutDesc chLayoutDesc;
    chLayoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1));
    chainLayout_ = device->createBindingLayout(chLayoutDesc);
    if (!chainLayout_) { outError = "createBindingLayout failed for hiz chain"; return false; }
    {
        nvrhi::ComputePipelineDesc chPsoDesc;
        chPsoDesc.setComputeShader(csHizDown_).addBindingLayout(chainLayout_);
        chainPSO_ = device->createComputePipeline(chPsoDesc);
    }
    if (!chainPSO_) { outError = "createComputePipeline failed for hiz chain"; return false; }

    // top 回读 compute：SRV(0) = 最高 mip + StructuredBuffer_UAV(0) = 计数器 + b1。
    nvrhi::BindingLayoutDesc tpLayoutDesc;
    tpLayoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1));
    topLayout_ = device->createBindingLayout(tpLayoutDesc);
    if (!topLayout_) { outError = "createBindingLayout failed for hiz top"; return false; }
    {
        nvrhi::ComputePipelineDesc tpPsoDesc;
        tpPsoDesc.setComputeShader(csHizTop_).addBindingLayout(topLayout_);
        topPSO_ = device->createComputePipeline(tpPsoDesc);
    }
    if (!topPSO_) { outError = "createComputePipeline failed for hiz top"; return false; }

    // 可视化绑定：SRV(0) 全 mip（psHizViz 用绝对 mip 号 Load）+ b1。
    nvrhi::BindingLayoutDesc vzLayoutDesc;
    vzLayoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1));
    vizLayout_ = device->createBindingLayout(vzLayoutDesc);
    if (!vizLayout_) { outError = "createBindingLayout failed for hiz viz"; return false; }
    // 可视化绑定集也依赖纹理 → ensureHizTargets 懒建。

    // 回读环形槽位扩到 16B（M6.2）：[0]=可见簇数 [4]=三角数 [8]=被 Hi-Z 剔除簇
    // 节点数 [12]=asuint(最高 mip 距离)。initDag 已建同尺寸版（M6.2 起 4 uint），
    // 这里重建（旧句柄引用计数释放）。重建的是新 NVRHI 对象，必须补状态：永久
    // CopyDest（只当拷贝目标 + CPU 读，与 initDag 老缓冲的 setPermanentBufferState
    // 同语义）——Vulkan 侧拷贝/回读同步依赖状态跟踪。
    for (auto& rb : cullReadback_) {
        nvrhi::BufferDesc rDesc;
        rDesc.byteSize = 4 * sizeof(std::uint32_t);
        rDesc.cpuAccess = nvrhi::CpuAccessMode::Read;
        rDesc.initialState = nvrhi::ResourceStates::CopyDest;
        rDesc.keepInitialState = true;
        rDesc.debugName = "DagCountReadback";
        rb = device->createBuffer(rDesc);
        if (!rb) { outError = "createBuffer failed for hiz readback"; return false; }
    }

    nl::core::log::infoCh("scene", "hiz scene ready (dag traversal + depth pre-pass + max pyramid)",
                        " | shader=", shaderSuffix);
    return true;
}

// M4.1：消费两帧前提交的 instanceCount 回读（frame-in-flight=2 的延迟窗口——
// 本帧绘制会在同一个环形槽写入新值，但那发生在本函数读完成之后，无竞争）。
// mapBuffer 内部等待 lastUseFence（DX12 d3d12-buffer.cpp / Vulkan 同构），两帧
// 延迟下正常零等待，不构成主循环里的等待型 map。
// ============================================================================
// M7.0（S7.0）：visibility buffer 打包写入 + 可视化。
// initCull 的 .nmesh / vertex pulling 全套资源原样复用（frustum 恒关 = 全簇全画，
// 遮挡关系交给硬件深度测试 + 64 位 atomicMin），这里只追加：
//   visbuf.slang 四入口 / u64 vis buffer（宽×高）/ 16B VisConstants / 两个绑定布局。
// 尺寸相关的 buffer + binding set 与两条 PSO 分别在 ensureVisbufTargets /
// ensurePipelines 里建；每帧三段式 pass 编排在 draw() 的 visbuf 分支。
// ============================================================================
bool Scene::initVisbuf(nvrhi::IDevice* device, const char* shaderSuffix,
                       const char* vsEntry, const char* psEntry,
                       const char* nmeshFile, bool pulling, std::string& outError,
                       bool waterEnable) {
    waterEnable_ = waterEnable;
    if (!initCull(device, shaderSuffix, vsEntry, psEntry, nmeshFile, false, outError,
                  waterEnable))
        return false;
    visbuf_ = true;
    visbufDevice_ = device;

    // 打包格式的硬前提（S7-PLAN §1）：triId 8 位、clusterId 24 位。
    if (maxTriPerCluster_ > 256u) {
        outError = "visbuf: a cluster has " + std::to_string(maxTriPerCluster_) +
                   " triangles, packing allows 256 (triId is 8 bits)";
        return false;
    }
    if (clusterCount_ >= (1u << 24)) {
        outError = "visbuf: cluster count " + std::to_string(clusterCount_) +
                   " exceeds the 24-bit clusterId field";
        return false;
    }

    auto visPath = [shaderSuffix](const char* artifact) {
        return nl::core::paths::shaderDir() + "/visbuf." + artifact + "." + shaderSuffix;
    };
    auto loadVisShader = [&](const char* artifact, nvrhi::ShaderType type,
                             nvrhi::ShaderHandle& out) -> bool {
        std::vector<std::uint8_t> blob;
        if (!readFileBytes(visPath(artifact).c_str(), blob)) {
            outError = std::string("failed to load visbuf shader ") + artifact +
                       " (" + shaderSuffix + ") from " + nl::core::paths::shaderDir();
            return false;
        }
        nvrhi::ShaderDesc desc;
        // 入口名 "main"：SPIR-V 恒 main；DX12 忽略 setEntryName（§2.4 两阶段规则）。
        desc.setShaderType(type).setEntryName("main");
        out = device->createShader(desc, blob.data(), blob.size());
        if (!out) outError = std::string("createShader failed for visbuf ") + artifact;
        return out != nullptr;
    };
    // M-MS0：visbuf_ms.slang 产物带 <src>.<suffix> 全名（visbuf_ms.msvis.*），前缀
    // 不同，单独一个小 lambda（复用同一读取/建 shader 体，只换拼名）。
    auto loadVisMsShader = [&](const char* artifact, nvrhi::ShaderType type,
                               nvrhi::ShaderHandle& out) -> bool {
        std::vector<std::uint8_t> blob;
        const std::string path = nl::core::paths::shaderDir() + "/visbuf_ms." + artifact + "." + shaderSuffix;
        if (!readFileBytes(path.c_str(), blob)) {
            outError = std::string("failed to load visbuf_ms shader ") + artifact +
                       " (" + shaderSuffix + ") from " + nl::core::paths::shaderDir();
            return false;
        }
        nvrhi::ShaderDesc desc;
        desc.setShaderType(type).setEntryName("main");
        out = device->createShader(desc, blob.data(), blob.size());
        if (!out) outError = std::string("createShader failed for visbuf_ms ") + artifact;
        return out != nullptr;
    };
    if (!loadVisShader("vsvisraster", nvrhi::ShaderType::Vertex, vsVisRaster_) ||
        !loadVisShader("psvisraster", nvrhi::ShaderType::Pixel, psVisRaster_) ||
        !loadVisShader("vsvisviz", nvrhi::ShaderType::Vertex, vsVisViz_) ||
        !loadVisShader("psvisviz", nvrhi::ShaderType::Pixel, psVisViz_))
        return false;
    // M-EFF1：visbuf 链登记（entry 恒 main——DX12 忽略 entryName，两后端统一）。
    hotShaderRegister("visbuf.vsvisraster", nvrhi::ShaderType::Vertex, "main", vsVisRaster_);
    hotShaderRegister("visbuf.psvisraster", nvrhi::ShaderType::Pixel, "main", psVisRaster_);
    hotShaderRegister("visbuf.vsvisviz", nvrhi::ShaderType::Vertex, "main", vsVisViz_);
    hotShaderRegister("visbuf.psvisviz", nvrhi::ShaderType::Pixel, "main", psVisViz_);
    hotPsoLink("visbuf.vsvisraster", visRasterPSO_);
    hotPsoLink("visbuf.psvisraster", visRasterPSO_);
    hotPsoLink("visbuf.vsvisviz", visVizPSO_);
    hotPsoLink("visbuf.psvisviz", visVizPSO_);
    // M-MS0：mesh shader 硬件光栅入口（--mesh-raster 才消费）。DXIL 侧 blob =
    // lib_6_6 库字节码（[shader("mesh")] 导出），DX12 忽略 setEntryName；
    // SPIR-V 侧入口恒 "main"（slangc 重命名，链路同款口径）。加载失败 = init
    // 失败（与四个软件路径入口同纪律——产物恒建，blob 缺失是构建链坏了）。
    // 注：不入 M-EFF1 热更账本（mesh PSO 走 ensureVisMeshRaster 懒建，账本槽位
    // 表只覆盖 graphics PSO 直链路径；热更 mesh 光栅属后续增量）。
    if (!loadVisMsShader("msvis", nvrhi::ShaderType::Mesh, msVisRaster_) ||
        !loadVisMsShader("psvisms", nvrhi::ShaderType::Pixel, psVisRasterMs_))
        return false;

    // VisConstants（visbuf.slang b1，16B）：(width, height, vizMode, unused)。
    // 每帧写一次，volatile CB 避免 frame-in-flight 相互覆盖。
    nvrhi::BufferDesc vcDesc;
    vcDesc.byteSize = 16;
    vcDesc.isConstantBuffer = true;
    vcDesc.isVolatile = true;
    vcDesc.maxVersions = 16;
    vcDesc.debugName = "VisConstants";
    visConstants_ = device->createBuffer(vcDesc);
    if (!visConstants_) { outError = "createBuffer failed for vis constants"; return false; }

    // M-WAT1：WaterConstants（288B volatile，见 water_common.slangh 头注布局规范）。
    // 恒建恒绑恒写：DX12 root signature 要求 shader 声明的 CB 槽位在 layout 全绑定
    //（漏槽 = CreateGraphicsPipelineState 失败，首拍实锤）；--water 关 = 无水簇
    // 分支不进 + CB 内容不消费（writeWaterConstants 照写），全链 bytes 保形。
    {
        nvrhi::BufferDesc wcDesc;
        wcDesc.byteSize = 432;   // M-AA1：352 → 432（wcH=(taaFlag,prevTime) + wcI/wcJ=prevVP jittered，ecs/water velocity）
        wcDesc.isConstantBuffer = true;
        wcDesc.isVolatile = true;
        wcDesc.maxVersions = 16;
        wcDesc.debugName = "WaterConstants";
        waterConstants_ = device->createBuffer(wcDesc);
        if (!waterConstants_) { outError = "createBuffer failed for water constants"; return false; }
        if (waterEnable_)
            nl::core::log::infoCh("scene", "water: gerstner grid ready (8 waves, 64x64 quads, 64 clusters)");
    }

    // §2.7：每条管线必须单一 BindingSet。raster = b0+b1+t1..t4+u0，
    // viz = b1+t0（同一块 u64 buffer 的 SRV 视角），各自一个 set。
    // Vulkan 下 b→256、t→0、u→384 的 shift 由 CMake 编译参数保证。
    nvrhi::BindingLayoutDesc rDesc;
    rDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(4))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(0));
    rDesc.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(2));   // M-WAT1：水体 CB 恒绑（DX12 漏槽 = PSO 建败）
    visRasterLayout_ = device->createBindingLayout(rDesc);
    if (!visRasterLayout_) { outError = "createBindingLayout failed for vis raster"; return false; }

    nvrhi::BindingLayoutDesc vDesc;
    vDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(0));
    visVizLayout_ = device->createBindingLayout(vDesc);
    if (!visVizLayout_) { outError = "createBindingLayout failed for vis viz"; return false; }

    // M7.1（S7.1）：材质反解 pass 初始化。复用 vis 簇资源（vertexPool/localIndices/
    // clusterMeta 来自 initCull），额外从同源 .glb 加载 PBR 贴图（initCull 只建
    // 了 1x1 白占位 + sampler，故这里替换 texture_、新建 mrTexture_/lightConstants_，
    // 并复用 initCull 的 sampler_），再建材质管线所需常量/布局/绑定集。
    if (pulling) {
        pulling_ = true;

        // 资产约定：.nmesh 与 .glb 同 stem（Suzanne.nmesh ⟷ Suzanne.glb）。
        // 真拆多资产（2026-11-23）：链列表非空 = 按列表同序加载各链 glb，材质槽
        // 全局重映射（链基址 = 前面链的材质数之和）；空 = 单资产老路径（glb 由
        // nmesh 同 stem 推导）。两路共用同一铺设循环。
        std::vector<std::string> chainGlb;              // 各链 glb 文件名
        std::vector<std::uint32_t> chainSubmeshes;      // 各链 NSUB 数（对账用）
        if (!naniteAssets_.empty()) {
            if (naniteAssets_.size() != naniteSubmeshCounts_.size()) {
                outError = "nanite chains: asset list (" +
                           std::to_string(naniteAssets_.size()) +
                           ") / submesh counts (" +
                           std::to_string(naniteSubmeshCounts_.size()) +
                           ") mismatch (initCull ran with a different list)";
                return false;
            }
            for (std::size_t a = 0; a < naniteAssets_.size(); ++a) {
                chainGlb.push_back(naniteAssets_[a].glbFile);
                chainSubmeshes.push_back(naniteSubmeshCounts_[a]);
            }
        } else {
            std::string glb = std::string(nmeshFile);
            const std::string kNm(".nmesh");
            if (glb.size() >= kNm.size() &&
                glb.compare(glb.size() - kNm.size(), kNm.size(), kNm) == 0)
                glb.replace(glb.size() - kNm.size(), kNm.size(), ".glb");
            else
                glb += ".glb";
            chainGlb.push_back(glb);
            chainSubmeshes.push_back(nmeshSubmeshCount_);
        }

        // ---- M7.2：多材质间接表（D-M7.2-1 方案 A）。每个 primitive 一个材质，
        // 数量与各链 .nmesh NSUB 段对账（错配 = 资产配对坏了，宁可显式失败也不
        // 静默错材质）。全局槽 g = 链基址 + 局部序号：基色 t4+g、MR t8+g、因子进
        // GPUMaterial[g]；clusterMeta 槽 3（initCull 铺设）写的就是全局槽。
        std::uint32_t materialTotal = 0;
        for (const std::uint32_t c : chainSubmeshes) materialTotal += c;
        if (materialTotal > kMaxVisMaterials) {
            outError = "nanite chains have " + std::to_string(materialTotal) +
                       " materials in total, visbuf material path allows " +
                       std::to_string(kMaxVisMaterials);
            return false;
        }

        std::vector<nl::core::SceneMeshData> chainMeshes(chainGlb.size());
        for (std::size_t a = 0; a < chainGlb.size(); ++a) {
            const std::string glbPath =
                std::string(nl::core::paths::assetDir() + "/") + chainGlb[a];
            std::string loadWarning;
            if (!nl::core::loadGltfScene(glbPath.c_str(), chainMeshes[a], loadWarning)) {
                outError = chainGlb[a] + std::string(": ") + loadWarning;
                return false;
            }
            if (!loadWarning.empty()) nl::core::log::debugCh("scene", loadWarning);
            if (chainMeshes[a].meshes.empty()) {
                outError = chainGlb[a] + std::string(" has no mesh primitive");
                return false;
            }
            if (chainMeshes[a].meshes.size() != chainSubmeshes[a]) {
                outError = chainGlb[a] + std::string(" has ") +
                           std::to_string(chainMeshes[a].meshes.size()) +
                           " materials but its nmesh has " +
                           std::to_string(chainSubmeshes[a]) +
                           " submeshes (.nmesh/glb pairing broken)";
                return false;
            }
        }

        std::vector<GPUMaterial> matTable(materialTotal);
        std::uint32_t slotBase = 0;
        for (std::size_t a = 0; a < chainMeshes.size(); ++a) {
            const nl::core::SceneMeshData& meshData = chainMeshes[a];
            const std::string& glb = chainGlb[a];
            for (std::size_t i = 0; i < meshData.meshes.size(); ++i) {
                const std::uint32_t g = slotBase + static_cast<std::uint32_t>(i);
                const nl::core::PrimitiveMesh& prim = meshData.meshes[i];
                // M-spike：无基色贴图时 fallback 到 1x1 白纹理（与下方 MR dummy
                // 同构），让无基色资产（遮挡/层级深度场景）的几何与光照管线（含
                // filter GI dump）可用；base color 不参与 GI 计算，基色因子仍取自 glb。
                const bool hasBC = prim.hasBaseColor;
                // 基色贴图（RGBA8_UNORM，无 SRGB 视图；srgbToLinear 在 shader 内）。
                {
                    const std::string texName =
                        glb + "BaseColor" + std::to_string(g);
                    nvrhi::TextureDesc texDesc;
                    texDesc.width = hasBC ? prim.texWidth : 1;
                    texDesc.height = hasBC ? prim.texHeight : 1;
                    texDesc.format = nvrhi::Format::RGBA8_UNORM;
                    texDesc.debugName = texName.c_str();
                    texDesc.initialState = nvrhi::ResourceStates::ShaderResource;
                    texDesc.keepInitialState = true;
                    // M-GAME-FACADE（2026-11-22）：pulling 材质表贴图此前单 mip——
                    // M-SC-MIP 只修了 ECS batch 路径，本路径漏修：远处窗户 SampleGrad
                    // 无 lod 可退（高频摩尔纹晃眼根因），fade 的顶 mip 均值色也无处
                    // 可采（SampleLevel 钳到 mip0 = 原图 → fade 无效）。1×1 dummy
                    // 链长 =1 与旧行为一致。
                    texDesc.setMipLevels(mipChainCount(texDesc.width, texDesc.height));
                    matBaseColor_[g] = device->createTexture(texDesc);
                    if (!matBaseColor_[g]) {
                        outError = "createTexture failed for material base color " +
                                   std::to_string(g);
                        return false;
                    }
                }
                // MR 贴图（无则 1x1 dummy：roughness=1, metallic=0）。
                {
                    const std::string mrName =
                        glb + "MetallicRoughness" + std::to_string(g);
                    nvrhi::TextureDesc mrDesc;
                    mrDesc.format = nvrhi::Format::RGBA8_UNORM;
                    mrDesc.initialState = nvrhi::ResourceStates::ShaderResource;
                    mrDesc.keepInitialState = true;
                    if (prim.hasMR) {
                        mrDesc.width = prim.mrWidth;
                        mrDesc.height = prim.mrHeight;
                    } else {
                        mrDesc.width = 1;
                        mrDesc.height = 1;
                    }
                    mrDesc.debugName = mrName.c_str();
                    matMR_[g] = device->createTexture(mrDesc);
                    if (!matMR_[g]) {
                        outError = "createTexture failed for material MR " +
                                   std::to_string(g);
                        return false;
                    }
                }
                GPUMaterial& m = matTable[g];
                std::memcpy(m.baseColorFactor, prim.baseColorFactor, sizeof(m.baseColorFactor));
                m.mrFactor[0] = prim.metallicFactor;
                m.mrFactor[1] = prim.roughnessFactor;
                m.baseColorSlot = g;
                m.mrSlot = g;
            }
            slotBase += static_cast<std::uint32_t>(meshData.meshes.size());
        }
        // 材质 0 句柄沿用 texture_/mrTexture_ 老 fields（既有消费者语义不变）；
        // 因子 fields 保留材质 0 值（仅日志/兼容用途，shader 已改走材质表）。
        texture_ = matBaseColor_[0];
        mrTexture_ = matMR_[0];
        std::memcpy(pbrBaseColorFactor_, matTable[0].baseColorFactor,
                    sizeof(pbrBaseColorFactor_));
        pbrMetallicFactor_  = matTable[0].mrFactor[0];
        pbrRoughnessFactor_ = matTable[0].mrFactor[1];

        // 材质间接表 SSBO（t12）：静态上传一次，逐帧只读。
        {
            nvrhi::BufferDesc mtDesc;
            mtDesc.byteSize = static_cast<std::uint32_t>(matTable.size() *
                                                         sizeof(GPUMaterial));
            mtDesc.structStride = sizeof(GPUMaterial);
            mtDesc.debugName = "VisMaterialTable";
            materialTable_ = device->createBuffer(mtDesc);
            if (!materialTable_) {
                outError = "createBuffer failed for vis material table";
                return false;
            }
        }

        // 空槽填充：贴图数组槽位是固定 4 个，未用槽绑 dummy（白基色 / 中性 MR），
        // 否则 NVRHI 拒绝空句柄纹理绑定；shader 侧 NonUniformResourceIndex 只会
        // 命中 [0, materialTotal)（clusterMeta 槽 3 由各链 NSUB 对账保证）。
        for (std::size_t i = materialTotal; i < kMaxVisMaterials; ++i) {
            nvrhi::TextureDesc dDesc;
            dDesc.width = 1;
            dDesc.height = 1;
            dDesc.format = nvrhi::Format::RGBA8_UNORM;
            dDesc.debugName = "VisMaterialDummy";
            dDesc.initialState = nvrhi::ResourceStates::ShaderResource;
            dDesc.keepInitialState = true;
            matBaseColor_[i] = device->createTexture(dDesc);
            matMR_[i] = matBaseColor_[i];
            if (!matBaseColor_[i]) {
                outError = "createTexture failed for material dummy";
                return false;
            }
        }

        // b1 LightConstants（材质 pass 的 PBR 直光用；initCull 未建，这里新建）。
        if (!lightConstants_) {
            nvrhi::BufferDesc lcDesc;
            lcDesc.byteSize = sizeof(LightConstants);
            lcDesc.isConstantBuffer = true;
            lcDesc.isVolatile = true;
            lcDesc.maxVersions = 16;
            lcDesc.debugName = "LightConstants";
            lightConstants_ = device->createBuffer(lcDesc);
            if (!lightConstants_) { outError = "createBuffer failed for material light constants"; return false; }
        }

        auto matPath = [shaderSuffix](const char* artifact) {
            return nl::core::paths::shaderDir() + "/material." + artifact + "." + shaderSuffix;
        };
        auto loadMatShader = [&](const char* artifact, nvrhi::ShaderType type,
                                 nvrhi::ShaderHandle& out) -> bool {
            std::vector<std::uint8_t> blob;
            if (!readFileBytes(matPath(artifact).c_str(), blob)) {
                outError = std::string("failed to load material shader ") + artifact +
                           " (" + shaderSuffix + ") from " + nl::core::paths::shaderDir();
                return false;
            }
            nvrhi::ShaderDesc desc;
            desc.setShaderType(type).setEntryName("main");   // SPIR-V 恒 main；DX12 忽略
            out = device->createShader(desc, blob.data(), blob.size());
            if (!out) outError = std::string("createShader failed for material ") + artifact;
            return out != nullptr;
        };
        if (!loadMatShader("vsmatresolve", nvrhi::ShaderType::Vertex, vsMatResolve_) ||
            !loadMatShader("psmatresolve", nvrhi::ShaderType::Pixel, psMatResolve_))
            return false;
        // M-ASG2：--gtao MRT2 变体入口（matResolveLayout_ 共用；blob 恒加载，
        // 管线/draw 侧按 params.gtao 门控——gtao 关 = 既有 matResolve 路径零扰动）。
        if (!loadMatShader("psmatresolvegtao", nvrhi::ShaderType::Pixel, psMatResolveGtao_))
            return false;
        // M-EFF1：material resolve 链登记（vsMatResolve_ 同时喂两条 PSO）。
        hotShaderRegister("material.vsmatresolve", nvrhi::ShaderType::Vertex, "main", vsMatResolve_);
        hotShaderRegister("material.psmatresolve", nvrhi::ShaderType::Pixel, "main", psMatResolve_);
        hotShaderRegister("material.psmatresolvegtao", nvrhi::ShaderType::Pixel, "main", psMatResolveGtao_);
        hotPsoLink("material.vsmatresolve", matResolvePSO_);
        hotPsoLink("material.vsmatresolve", matResolveGtaoPSO_);
        hotPsoLink("material.psmatresolve", matResolvePSO_);
        hotPsoLink("material.psmatresolvegtao", matResolveGtaoPSO_);

        // b2 MatResolveConstants（16B）：(width, height, _, _)。
        nvrhi::BufferDesc mrcDesc;
        mrcDesc.byteSize = 16;
        mrcDesc.isConstantBuffer = true;
        mrcDesc.isVolatile = true;
        mrcDesc.maxVersions = 16;
        mrcDesc.debugName = "MatResolveConstants";
        matResolveConstants_ = device->createBuffer(mrcDesc);
        if (!matResolveConstants_) { outError = "createBuffer failed for mat resolve constants"; return false; }

        // M-WEA2：b4 RasterFog（32B volatile）——raster matResolve 直光雾专用
        // 新 buffer（纯 graphics 绑定，无跨阶段；fogA/fogB 与 compute b3 雾同源）。
        nvrhi::BufferDesc rfcDesc;
        rfcDesc.byteSize = 32;
        rfcDesc.isConstantBuffer = true;
        rfcDesc.isVolatile = true;
        rfcDesc.maxVersions = 16;
        rfcDesc.debugName = "RasterFogConstants";
        rasterFogCB_ = device->createBuffer(rfcDesc);
        if (!rasterFogCB_) { outError = "createBuffer failed for raster fog constants"; return false; }

        // 材质 pass 布局（§2.7 单一 BindingSet）：槽位表抽进 addResolveLayoutItems，
        // 与 M9.0 direct.slang 的 compute 管线共用同一份定义（§2.18）。
        nvrhi::BindingLayoutDesc mDesc;
        addResolveLayoutItems(mDesc);
        // M-WEA2：matResolve 专属 b4 RasterFog（共享槽位表不加——volatile CB
        // 上限 6 约束，2026-11-14 实测；纯 graphics 无 M10.3 跨阶段前科面）。
        mDesc.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(4));
        mDesc.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(5));   // M-WAT1：水体 CB 恒绑（5 槽 ≤ 6 上限）
        matResolveLayout_ = device->createBindingLayout(mDesc);
        if (!matResolveLayout_) { outError = "createBindingLayout failed for mat resolve"; return false; }

        // 贴图与材质表上传（每材质 baseColor + MR，MR 无则 dummy）。
        // 多资产：双层循环（链 × 局部材质），下标用全局槽 g。
        nvrhi::CommandListHandle upload = device->createCommandList();
        upload->open();
        std::uint32_t upSlotBase = 0;
        for (std::size_t a = 0; a < chainMeshes.size(); ++a) {
            const nl::core::SceneMeshData& meshData = chainMeshes[a];
            for (std::size_t i = 0; i < meshData.meshes.size(); ++i) {
                const std::size_t g = upSlotBase + i;
                const nl::core::PrimitiveMesh& prim = meshData.meshes[i];
                // M-SPIKE-FIX：无基色贴图（遮挡/层级深度资产，如 OcclScene1M）的 baseColorRGBA
                // 为空、texWidth=0，若仍按原路径 writeTexture(.., data(), texW*4) 会喂空指针 →
                // SEGV。纹理本身已在上方建为 1x1 白占位，这里上传同尺寸白 dummy，占位语义一致。
                // hasBC=true 的资产（Suzanne-materials 等 s12 基线）走原路径不变，保形字节级基线。
                if (prim.hasBaseColor) {
                    // M-GAME-FACADE：全链 mip 逐级上传（sRGB 语义 gamma 正确滤波，
                    // 与 M-SC-MIP ECS 路径同式；单 mip 旧行为见上方 texDesc 注）。
                    const auto mipChain = buildMipChainRGBA8(
                        prim.baseColorRGBA.data(), prim.texWidth, prim.texHeight,
                        /*srgb=*/true);
                    std::fprintf(stderr, "scene: bc-mip slot=%zu chain=%u tex=%ux%u\n",
                                 g, static_cast<unsigned>(mipChain.size()),
                                 prim.texWidth, prim.texHeight);
                    for (std::uint32_t m = 0; m < mipChain.size(); ++m) {
                        const std::uint32_t mw = std::max(1u, prim.texWidth >> m);
                        upload->writeTexture(matBaseColor_[g], 0, m, mipChain[m].data(),
                                             static_cast<size_t>(mw) * 4u);
                    }
                } else {
                    const std::uint8_t dummyBC[4] = {255u, 255u, 255u, 255u};   // 白基色
                    upload->writeTexture(matBaseColor_[g], 0, 0, dummyBC, 4u);
                }
                if (prim.hasMR) {
                    upload->writeTexture(matMR_[g], 0, 0, prim.metallicRoughnessRGBA.data(),
                                         static_cast<size_t>(prim.mrWidth) * 4u);
                } else {
                    const std::uint8_t dummyMR[4] = {0u, 255u, 0u, 255u};   // roughness=1, metallic=0
                    upload->writeTexture(matMR_[g], 0, 0, dummyMR, 4u);
                }
            }
            upSlotBase += static_cast<std::uint32_t>(meshData.meshes.size());
        }
        upload->beginTrackingBufferState(materialTable_, nvrhi::ResourceStates::CopyDest);
        upload->writeBuffer(materialTable_, matTable.data(),
                            matTable.size() * sizeof(GPUMaterial));
        upload->setPermanentBufferState(materialTable_, nvrhi::ResourceStates::ShaderResource);
        upload->close();
        device->executeCommandList(upload);

        nl::core::log::infoCh("scene", "visbuf material resolve ready: ", chainGlb.front(),
                            " | chains=", chainGlb.size(),
                            " | materials=", materialTotal,
                            " | baseColor ", chainMeshes[0].meshes[0].texWidth, "x",
                            chainMeshes[0].meshes[0].texHeight,
                            " | shader=", shaderSuffix);
    }
    return true;
}
bool Scene::ensureVisMeshRaster(nvrhi::IFramebuffer* framebuffer, float viewportW, float viewportH,
                                std::string& outError) {
    const std::uint32_t w = static_cast<std::uint32_t>(viewportW + 0.5f);
    const std::uint32_t h = static_cast<std::uint32_t>(viewportH + 0.5f);
    if (w == 0 || h == 0) { outError = "vis mesh: zero viewport"; return false; }
    if (meshVisPipeline_ && meshVisW_ == w && meshVisH_ == h) return true;
    if (!visbufDevice_) { outError = "vis mesh: device not ready"; return false; }

    nvrhi::MeshletPipelineDesc mDesc;
    mDesc.setPrimType(nvrhi::PrimitiveType::TriangleList)
         .setMeshShader(msVisRaster_)
         .setPixelShader(psVisRasterMs_)
         .addBindingLayout(visRasterLayout_);
    mDesc.renderState.rasterState
        .setFrontCounterClockwise(true)
        .setFillMode(nvrhi::RasterFillMode::Solid)
        .setCullMode(nvrhi::RasterCullMode::Back);
    mDesc.renderState.depthStencilState.enableDepthTest().enableDepthWrite();
    meshVisPipeline_ = visbufDevice_->createMeshletPipeline(mDesc, framebuffer->getFramebufferInfo());
    if (!meshVisPipeline_) { outError = "createMeshletPipeline failed for vis raster"; return false; }
    meshVisW_ = w;
    meshVisH_ = h;
    return true;
}

bool Scene::ensurePipelines(nvrhi::IDevice* device, const nvrhi::FramebufferInfo& info,
                            std::string& outError) {
    // T0：所有模式都会经后端 init 走到这里——存 device 供 raster 主路径在 draw()
    // 里懒建 ensureRtTargets（Scene 不存通用 device，rtDevice_ 只在 rt 系模式赋值）。
    t0Device_ = device;
    // M-P3：物理调试线框管线（LINE_LIST）。与主管线共用 framebuffer 格式，只建一次，
    // 默认不画；debugLines 关闭时零开销（S7.0 渲染基线字节不变）。
    // 入口名传 "main"：SPIR-V 恒 main（NVRHI Vulkan 把 desc.entryName 写进
    // pName，传 vsMain 会令 vkCreateGraphicsPipelines 以 VK_ERROR_UNKNOWN 失败）；
    // DX12 完全忽略 setEntryName、直接用 blob（§2.4 两阶段规则，compute 同款先例）。
    if (!dbgLines_.ensure(device, info, shaderSuffix_.c_str(), "main", "main", outError))
        return false;

    // T0 T2：场景主 pass 改渲到离屏 HDR（RGBA16_FLOAT + D32）后再经 tonemap 直通
    // 合成到 swapchain（Q-H3=UE 口径）。PSO 与渲染目标格式锁定，场景管线必须按
    // hdr 格式建——照 hiz prepassInfo 先例直接按格式构造 FramebufferInfo，不依赖
    // 真实纹理（hdrSceneFb_ 随视口在 ensureRtTargets 懒建）。swapchain RGBA8 的
    // info 仍用于 dbgLines_/visRaster（overlay 画在 tonemap 输出之上）。
    nvrhi::FramebufferInfo hdrInfo;
    hdrInfo.addColorFormat(nvrhi::Format::RGBA32_FLOAT);
    hdrInfo.setDepthFormat(nvrhi::Format::D32);

    // M-E1b.0：ECS 场景 pipeline（vsScene_/psScene_/sceneInputLayout_）。
    // 深度/格式/fillMode/cullMode 与既有 pipeline 建法完全同款（2×2 组合）。
    if (sceneMode_) {
        if (pipelineSceneBack_ && pipelineSceneNone_ && pipelineSceneWireBack_ && pipelineSceneWireNone_ &&
            pipelineSceneBlend_ && pipelineSkyBg_ && pipelineOutlineScene_) {
            // M-RD-RENDER（并链）：混合渲染（--nanite-city）还需 visbuf/pulling
            // 管线——未就绪则不在此 return，落到下方 visbuf 段（自带幂等闸）。
            if (!(visbuf_ && pulling_ && (!visRasterPSO_ || !matResolvePSO_)))
                return true;
        }
        pipelineSceneBack_ = nullptr;
        pipelineSceneNone_ = nullptr;
        pipelineSceneWireBack_ = nullptr;
        pipelineSceneWireNone_ = nullptr;
        pipelineSceneBlend_ = nullptr;
        for (int wire = 0; wire < 2; ++wire) {
            for (int i = 0; i < 2; ++i) {
                nvrhi::GraphicsPipelineDesc desc;
                desc.setPrimType(nvrhi::PrimitiveType::TriangleList)
                    .setInputLayout(sceneInputLayout_)
                    .setVertexShader(vsScene_)
                    .setFragmentShader(psScene_)
                    .addBindingLayout(sceneBindingLayout_);
                // 正面朝向口径与既有 pipeline 一致（init 处注释：CCW 指定为正面）。
                desc.renderState.rasterState
                    .setFrontCounterClockwise(true)
                    .setFillMode(wire ? nvrhi::RasterFillMode::Wireframe
                                      : nvrhi::RasterFillMode::Solid)
                    .setCullMode(i == 0 ? nvrhi::RasterCullMode::Back : nvrhi::RasterCullMode::None);
                desc.renderState.depthStencilState.enableDepthTest().enableDepthWrite();
                auto pipeline = device->createGraphicsPipeline(desc, hdrInfo);
                if (!pipeline) { outError = "createGraphicsPipeline failed for ecs scene"; return false; }
                if (wire == 0)
                    (i == 0 ? pipelineSceneBack_ : pipelineSceneNone_) = pipeline;
                else
                    (i == 0 ? pipelineSceneWireBack_ : pipelineSceneWireNone_) = pipeline;
            }
        }
        // G8 足球：alpha BLEND 管线（球网网面）——cull None（网面双面）+ 深度
        // 测试开/写入关（互透不排序）+ SrcAlpha/InvSrcAlpha（psSceneBlend 入口
        // 透传 base.a；psScene_ 本体 alpha 恒 1.0f，历史基线保形）。
        {
            nvrhi::GraphicsPipelineDesc bDesc;
            bDesc.setPrimType(nvrhi::PrimitiveType::TriangleList)
                 .setInputLayout(sceneInputLayout_)
                 .setVertexShader(vsScene_)
                 .setFragmentShader(psSceneBlend_)
                 .addBindingLayout(sceneBindingLayout_);
            bDesc.renderState.rasterState
                .setFrontCounterClockwise(true)
                .setFillMode(nvrhi::RasterFillMode::Solid)
                .setCullMode(nvrhi::RasterCullMode::None);
            bDesc.renderState.depthStencilState.enableDepthTest().disableDepthWrite();
            auto& rt = bDesc.renderState.blendState.targets[0];
            rt.enableBlend()
              .setSrcBlend(nvrhi::BlendFactor::SrcAlpha)
              .setDestBlend(nvrhi::BlendFactor::InvSrcAlpha)
              .setBlendOp(nvrhi::BlendOp::Add)
              .setSrcBlendAlpha(nvrhi::BlendFactor::One)
              .setDestBlendAlpha(nvrhi::BlendFactor::InvSrcAlpha)
              .setBlendOpAlpha(nvrhi::BlendOp::Add);
            pipelineSceneBlend_ = device->createGraphicsPipeline(bDesc, hdrInfo);
            if (!pipelineSceneBlend_) { outError = "createGraphicsPipeline failed for ecs scene blend"; return false; }
        }
        // M-NL2-C：天穹背景 PSO——全屏大三角无顶点输入（SV_VertexID，无 inputLayout），
        // 独立 skyBgLayout_（b0 volatile，与 scene 布局槽位不同）。cull=None（视口 Y
        // 翻转朝向坑见 init 注释），深度测试/写入全关（背景在几何前画，不碰后端永驻
        // 态 depth，t0Depth_ 永驻态注释同口径）。
        {
            nvrhi::GraphicsPipelineDesc sDesc;
            sDesc.setPrimType(nvrhi::PrimitiveType::TriangleList)
                 .setVertexShader(vsSkyBg_)
                 .setFragmentShader(psSkyBg_)
                 .addBindingLayout(skyBgLayout_);
            sDesc.renderState.rasterState
                .setFrontCounterClockwise(true)
                .setFillMode(nvrhi::RasterFillMode::Solid)
                .setCullMode(nvrhi::RasterCullMode::None);
            sDesc.renderState.depthStencilState.disableDepthTest().disableDepthWrite();
            pipelineSkyBg_ = device->createGraphicsPipeline(sDesc, hdrInfo);
            if (!pipelineSkyBg_) { outError = "createGraphicsPipeline failed for sky bg"; return false; }
        }
        // M-ASG1 §0：ECS 描边壳 PSO——背面外扩（RasterCullMode::Front，SHADER-
        // CONVENTIONS §2 约定同 glTF 描边），深度测试+写（先画壳占深度，正常面
        // 后画盖内侧只露轮廓）。shader/layout 在 initScene 建（随场景重载重建）。
        {
            nvrhi::GraphicsPipelineDesc oDesc;
            oDesc.setPrimType(nvrhi::PrimitiveType::TriangleList)
                 .setInputLayout(sceneInputLayout_)
                 .setVertexShader(vsOutlineScene_)
                 .setFragmentShader(psOutlineScene_)
                 .addBindingLayout(outlineSceneBindingLayout_);
            oDesc.renderState.rasterState
                .setFrontCounterClockwise(true)
                .setFillMode(nvrhi::RasterFillMode::Solid)
                .setCullMode(nvrhi::RasterCullMode::Front);
            oDesc.renderState.depthStencilState.enableDepthTest().enableDepthWrite();
            pipelineOutlineScene_ = device->createGraphicsPipeline(oDesc, hdrInfo);
            if (!pipelineOutlineScene_) {
                outError = "createGraphicsPipeline failed for ecs outline"; return false;
            }
        }
        // M-RD-RENDER（并链）：纯 ECS 到此为止（原 return true 口径）；混合渲染
        // 继续落到下方 visbuf 段建 visRaster（swapchain 格式）/matResolve（HDR
        // 格式）——swapchain `info` 与 hdrInfo 此处都已在作用域内。
        if (!(visbuf_ && pulling_))
            return true;
    }
    // M6.0：hiz 管线。预通道 FramebufferInfo 直接按格式构造（R32F + D32），
    // 不依赖真实纹理——纹理/帧缓冲/绑定集随视口尺寸在 ensureHizTargets 懒建。
    if (hiz_ && !prepassPSO_) {
        nvrhi::FramebufferInfo prepassInfo;
        prepassInfo.addColorFormat(nvrhi::Format::R32_FLOAT);
        prepassInfo.setDepthFormat(nvrhi::Format::D32);
        nvrhi::GraphicsPipelineDesc pDesc;
        pDesc.setPrimType(nvrhi::PrimitiveType::TriangleList)
             .setVertexShader(vsHizDepth_)
             .setFragmentShader(psHizDepth_)
             .addBindingLayout(hizPrepassLayout_);
        pDesc.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setFillMode(nvrhi::RasterFillMode::Solid)
            .setCullMode(nvrhi::RasterCullMode::Back);
        pDesc.renderState.depthStencilState.enableDepthTest().enableDepthWrite();
        prepassPSO_ = device->createGraphicsPipeline(pDesc, prepassInfo);
        if (!prepassPSO_) { outError = "createGraphicsPipeline failed for hiz prepass"; return false; }

        nvrhi::GraphicsPipelineDesc vDesc;
        vDesc.setPrimType(nvrhi::PrimitiveType::TriangleStrip)
             .setVertexShader(vsHizViz_)
             .setFragmentShader(psHizViz_)
             .addBindingLayout(vizLayout_);
        vDesc.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setFillMode(nvrhi::RasterFillMode::Solid)
            .setCullMode(nvrhi::RasterCullMode::None);
        // 深度测试/写入实际未关（NVRHI DepthStencilState 缺省 depthTestEnable=
        // true + Less，nvrhi.h:1250 实锤）——靠 VS z=0.0 过清屏深度 1.0 才工作
        //（M-NL2-C 勘误；覆盖层画在主场景之上，只读金字塔）。
        vizPSO_ = device->createGraphicsPipeline(vDesc, hdrInfo);
        if (!vizPSO_) { outError = "createGraphicsPipeline failed for hiz viz"; return false; }
    }
    // M7.0（S7.0）：visbuf 两条管线。必须排在 cull 分支之前——visbuf 复用 cull_
    // 的资源通路，但那四套 (fill×cull) 管线在 visbuf 下完全用不上。
    if (visbuf_) {
        // M9.0：shadow 链不用 matResolvePSO_；放行条件改查 directPSO_，否则
        // material PSO 建失败会连 vis raster 一起被跳过 → 全屏黑。
        if (visRasterPSO_ && visVizPSO_ &&
            (shadow_ ? (directPSO_ != nullptr)
                     : (!pulling_ || (matResolvePSO_ && matResolveGtaoPSO_)))) return true;
        // 簇光栅：无顶点输入（VS 只读 SV_InstanceID/SV_VertexID + SSBO），
        // 深度测试照旧；PS 的 SV_Target 只是占位，真正产物是 u0 的 atomicMin。
        nvrhi::GraphicsPipelineDesc rDesc;
        rDesc.setPrimType(nvrhi::PrimitiveType::TriangleList)
             .setVertexShader(vsVisRaster_)
             .setFragmentShader(psVisRaster_)
             .addBindingLayout(visRasterLayout_);
        rDesc.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setFillMode(nvrhi::RasterFillMode::Solid)
            .setCullMode(nvrhi::RasterCullMode::Back);
        rDesc.renderState.depthStencilState.enableDepthTest().enableDepthWrite();
        visRasterPSO_ = device->createGraphicsPipeline(rDesc, info);
        if (!visRasterPSO_) { outError = "createGraphicsPipeline failed for vis raster"; return false; }

        // 全屏可视化：三条顶点的大三角形，深度测试/写入关（缺省即关），
        // 整屏覆盖光栅 pass 的占位色。M7.1 会在这里换成 material pass。
        nvrhi::GraphicsPipelineDesc vDesc;
        vDesc.setPrimType(nvrhi::PrimitiveType::TriangleList)
             .setVertexShader(vsVisViz_)
             .setFragmentShader(psVisViz_)
             .addBindingLayout(visVizLayout_);
        vDesc.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setFillMode(nvrhi::RasterFillMode::Solid)
            .setCullMode(nvrhi::RasterCullMode::None);
        visVizPSO_ = device->createGraphicsPipeline(vDesc, hdrInfo);
        if (!visVizPSO_) { outError = "createGraphicsPipeline failed for vis viz"; return false; }

        // M7.1（S7.1）：材质反解全屏 pass（pulling 模式替换 viz）。全屏三角形，
        // cull none——与 viz 同款屏幕覆盖（深度同为「未关靠 z=0 过 Less」口径，
        // 见 vizPSO 处勘误），只是片元改走材质着色。
        if (pulling_) {
            nvrhi::GraphicsPipelineDesc mDesc;
            mDesc.setPrimType(nvrhi::PrimitiveType::TriangleList)
                 .setVertexShader(vsMatResolve_)
                 .setFragmentShader(psMatResolve_)
                 .addBindingLayout(matResolveLayout_);
            mDesc.renderState.rasterState
                .setFrontCounterClockwise(true)
                .setFillMode(nvrhi::RasterFillMode::Solid)
                .setCullMode(nvrhi::RasterCullMode::None);
            // M-RD-RENDER：SV_Depth/深度写已整体回退（2026-11-18 二分实锤：加
            // SV_Depth 后 pulling 链 viewer/game 全帧只剩清屏色；ECS 遮挡改走
            // 后续方案，见 M-RD-RENDER 台账）。matResolve 保持无深度态。

            matResolvePSO_ = device->createGraphicsPipeline(mDesc, hdrInfo);
            if (!matResolvePSO_) { outError = "createGraphicsPipeline failed for mat resolve"; return false; }

            // M-ASG2：--gtao MRT2 变体管线（psMatResolveGtao + 双 color fb info；
            // gtaoFb_ 随视口懒建——PSO 按格式构造 info 不依赖真实纹理，hdrInfo
            // 同款先例）。第二 color = 法线 RT（R16G16B16A16F）；无深度附件。
            nvrhi::FramebufferInfo gtaoInfo;
            gtaoInfo.addColorFormat(nvrhi::Format::RGBA32_FLOAT);           // hdrSceneColor_
            gtaoInfo.addColorFormat(nvrhi::Format::RGBA16_FLOAT);     // gtaoNormal_
            nvrhi::GraphicsPipelineDesc mgDesc;
            mgDesc.setPrimType(nvrhi::PrimitiveType::TriangleList)
                  .setVertexShader(vsMatResolve_)
                  .setFragmentShader(psMatResolveGtao_)
                  .addBindingLayout(matResolveLayout_);
            mgDesc.renderState.rasterState
                .setFrontCounterClockwise(true)
                .setFillMode(nvrhi::RasterFillMode::Solid)
                .setCullMode(nvrhi::RasterCullMode::None);
            // NVRHI DepthStencilState 默认 depthTest/Write=true（nvrhi.h:1250）；
            // gtaoFb_ 无深度附件 → 必须显式全关，否则 createGraphicsPipeline
            // 校验拒绝（"framebuffer info has no depth format"）。反解 pass
            // 不需要深度读写。
            mgDesc.renderState.depthStencilState.disableDepthTest().disableDepthWrite();
            matResolveGtaoPSO_ = device->createGraphicsPipeline(mgDesc, gtaoInfo);
            if (!matResolveGtaoPSO_) { outError = "createGraphicsPipeline failed for mat resolve gtao"; return false; }
        }
        return true;
    }
    // M4.0（S4.0）：cull 模式走 vertex pulling——pipeline 无顶点输入。
    if (cull_) {
        if (pipelineCullBack_ && pipelineCullNone_ && pipelineCullWireBack_ && pipelineCullWireNone_)
            return true;
        pipelineCullBack_ = nullptr;
        pipelineCullNone_ = nullptr;
        pipelineCullWireBack_ = nullptr;
        pipelineCullWireNone_ = nullptr;
        for (int wire = 0; wire < 2; ++wire) {
            for (int i = 0; i < 2; ++i) {
                nvrhi::GraphicsPipelineDesc desc;
                // 输入布局故意为 null：VS 只读 SV_InstanceID/SV_VertexID + SSBO，无顶点属性。
                desc.setPrimType(nvrhi::PrimitiveType::TriangleList)
                    .setVertexShader(vsCull_)
                    .setFragmentShader(psCull_)
                    .addBindingLayout(cullBindingLayout_);
                desc.renderState.rasterState
                    .setFrontCounterClockwise(true)
                    .setFillMode(wire ? nvrhi::RasterFillMode::Wireframe
                                      : nvrhi::RasterFillMode::Solid)
                    .setCullMode(i == 0 ? nvrhi::RasterCullMode::Back : nvrhi::RasterCullMode::None);
                desc.renderState.depthStencilState.enableDepthTest().enableDepthWrite();
                auto pipeline = device->createGraphicsPipeline(desc, hdrInfo);
                if (!pipeline) { outError = "createGraphicsPipeline failed for cull"; return false; }
                if (wire == 0)
                    (i == 0 ? pipelineCullBack_ : pipelineCullNone_) = pipeline;
                else
                    (i == 0 ? pipelineCullWireBack_ : pipelineCullWireNone_) = pipeline;
            }
        }
        return true;
    }

    if (pipelineBack_ && pipelineNone_ && pipelineWireBack_ && pipelineWireNone_
        && pipelineOutline_) return true;
    pipelineBack_ = nullptr;
    pipelineNone_ = nullptr;
    pipelineWireBack_ = nullptr;
    pipelineWireNone_ = nullptr;
    // M-RF5 第三刀补时序闸（2026-12-04 回归 s2.0/s3.2/s5.0 AV 实证）：本段管线
    // 的 ps（model.ps）静态引用材质 SSBO(t16) 与 ResourceDescriptorHeap
    // （set1/binding2），addBindingLayout(modelBindlessLayout_) 要求 layout 非空。
    // model 链 initModelMaterials 已 ensure 则复用；cluster 链（lod/dag/pulling）
    // 不走 model 材质域（binding set 无 b1/t16，shading=normal 不进 pbr 分支，
    // SSBO/heap 运行期不被访问），这里懒建空表保管线创建合法。
    std::string bindlessErr;
    if (!ensureModelBindless(device, bindlessErr)) {
        outError = bindlessErr;
        return false;
    }
    // M0.8：2×2 组合——fill(solid/wireframe) × cull(back/none)。着色模式走 cbuffer，
    // 不进 pipeline；四套共用同一对 shader。
    for (int wire = 0; wire < 2; ++wire) {
        for (int i = 0; i < 2; ++i) {
            nvrhi::GraphicsPipelineDesc desc;
            desc.setPrimType(nvrhi::PrimitiveType::TriangleList)
                .setInputLayout(inputLayout_)
                .setVertexShader(vs_)
                .setFragmentShader(ps_)
                .addBindingLayout(bindingLayout_)
                // M-RF5 第三刀：psMain 的 shadePbr 引用 ResourceDescriptorHeap
                //（set1/binding2）。bindless layout 排在常规 layout 之后，与
                // GraphicsState 的 addBindingSet 顺序一一对应（draw 侧补 table）。
                .addBindingLayout(modelBindlessLayout_);
            // glTF 外表面是 CCW（NDC），视口 Y 向下后 framebuffer 里为 CW；但 Slang 生成的
            // DXIL/SPIR-V 与 NVRHI 的 Vulkan 视口换算叠加后，实测外表面被判成 back-face
            // （cull=back 会剔掉正脸、只剩内壁）。故统一把 CCW 指定为正面，两后端一致。
            desc.renderState.rasterState
                .setFrontCounterClockwise(true)
                .setFillMode(wire ? nvrhi::RasterFillMode::Wireframe
                                  : nvrhi::RasterFillMode::Solid)
                .setCullMode(i == 0 ? nvrhi::RasterCullMode::Back : nvrhi::RasterCullMode::None);
            desc.renderState.depthStencilState.enableDepthTest().enableDepthWrite();
            auto pipeline = device->createGraphicsPipeline(desc, hdrInfo);
            if (!pipeline) { outError = "createGraphicsPipeline failed for model"; return false; }
            if (wire == 0)
                (i == 0 ? pipelineBack_ : pipelineNone_) = pipeline;
            else
                (i == 0 ? pipelineWireBack_ : pipelineWireNone_) = pipeline;
        }
    }

    // toon 穿插项：描边壳管线（背面外扩）。b0-only 绑定布局/绑定集独立建——
    // vsOutline 只引用 SceneConstants(b0)，与 init(t0/b1/s0)、cluster(SSBO) 两路
    // 绑定集不兼容也无妨，描边 draw 只用自己的 set。outlineWidth 缺省 0 = 不画
    // （draw 侧闸门），管线照常建，缺省零开销。
    if (!pipelineOutline_) {
        if (!vsOutline_ || !psOutline_) {
            auto outlinePath = [this](const char* stage) {
                return nl::core::paths::shaderDir() + "/model." + stage + "." + shaderSuffix_;
            };
            std::vector<std::uint8_t> ovs, ops;
            if (!readFileBytes(outlinePath("vsoutline").c_str(), ovs) ||
                !readFileBytes(outlinePath("psoutline").c_str(), ops)) {
                outError = "failed to load model outline shader (" + shaderSuffix_ + ")";
                return false;
            }
            nvrhi::ShaderDesc ovsDesc;
            // 入口名传 "main"（§2.4 同款纪律）：SPIR-V 恒 main；DX12 完全忽略
            // setEntryName 直接用 blob。传别名在 Vulkan 侧 SPIR-V 入口查找失败，
            // createGraphicsPipeline 经 CHECK_VK_FAIL 静默返 nullptr。
            ovsDesc.setShaderType(nvrhi::ShaderType::Vertex).setEntryName("main");
            nvrhi::ShaderDesc opsDesc;
            opsDesc.setShaderType(nvrhi::ShaderType::Pixel).setEntryName("main");
            vsOutline_ = device->createShader(ovsDesc, ovs.data(), ovs.size());
            psOutline_ = device->createShader(opsDesc, ops.data(), ops.size());
            if (!vsOutline_ || !psOutline_) { outError = "createShader failed for outline"; return false; }
        }
        nvrhi::BindingLayoutDesc oLayout;
        oLayout.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1));   // M-ASG0：b1 描边色
        outlineBindingLayout_ = device->createBindingLayout(oLayout);
        if (!outlineBindingLayout_) { outError = "createBindingLayout failed for outline"; return false; }
        // M-ASG0：描边色 volatile CB（16B，先写后绑纪律）。句柄持久——只建一次，
        // resize/invalidate 重建 set 时复用。
        if (!outlineColorCB_) {
            nvrhi::BufferDesc ocDesc;
            ocDesc.byteSize = 16;
            ocDesc.isConstantBuffer = true;
            ocDesc.isVolatile = true;
            ocDesc.maxVersions = 16;
            ocDesc.debugName = "OutlineColor";
            outlineColorCB_ = device->createBuffer(ocDesc);
            if (!outlineColorCB_) { outError = "createBuffer failed for outline color"; return false; }
        }
        nvrhi::BindingSetDesc oSet;
        oSet.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_))
            .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, outlineColorCB_));
        outlineBindingSet_ = device->createBindingSet(oSet, outlineBindingLayout_);
        if (!outlineBindingSet_) { outError = "createBindingSet failed for outline"; return false; }
        nvrhi::GraphicsPipelineDesc oDesc;
        oDesc.setPrimType(nvrhi::PrimitiveType::TriangleList)
            .setInputLayout(inputLayout_)
            .setVertexShader(vsOutline_)
            .setFragmentShader(psOutline_)
            .addBindingLayout(outlineBindingLayout_);
        // 剔除方向约定（SHADER-CONVENTIONS §2，反直觉）：CCW 指定为正面 → 外表面
        // 被判 back；描边壳要画背面，取 RasterCullMode::Front（先球体验证再上硬边）。
        // 深度测试+写：outline 先画写深度，正常面后画盖掉内侧，只露轮廓。
        oDesc.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setFillMode(nvrhi::RasterFillMode::Solid)
            .setCullMode(nvrhi::RasterCullMode::Front);
        oDesc.renderState.depthStencilState.enableDepthTest().enableDepthWrite();
        pipelineOutline_ = device->createGraphicsPipeline(oDesc, hdrInfo);
        if (!pipelineOutline_) { outError = "createGraphicsPipeline failed for outline"; return false; }
    }
    return true;
}

void Scene::invalidatePipelines() {
    // M-P3：调试管线随主管线一起重建（格式不变，重 ensure 即重建同格式 PSO）。
    dbgLines_.invalidate();
    // M-PT0：粒子管线随主管线一起重建（实例缓冲/模拟状态不清，draw 下帧懒建）。
    particles_.invalidate();
    // M6.0：hiz 管线随主管线一起重建（纹理/绑定集按视口尺寸懒建，不受影响）。
    prepassPSO_ = nullptr;
    vizPSO_ = nullptr;
    // M7.0：visbuf 两条管线同样随 framebuffer 格式重建；
    // vis buffer / 两个 binding set 按视口尺寸懒建，不在这里清。
    visRasterPSO_ = nullptr;
    visVizPSO_ = nullptr;
    // M-MS0：mesh 光栅管线随 framebuffer 格式重建（懒建闸 keyed by 尺寸，
    // resize 后必须失效让下一帧按新 fbinfo 重建）。
    meshVisPipeline_ = nullptr;
    meshVisW_ = meshVisH_ = 0;
    pipelineSceneBack_ = nullptr;      // M-E1b.0：ECS 场景四套随 resize 一起重建
    pipelineSceneNone_ = nullptr;
    pipelineSceneWireBack_ = nullptr;
    pipelineSceneWireNone_ = nullptr;
    pipelineOutlineScene_ = nullptr;   // M-ASG1 §0：ECS 描边壳随 resize 重建
    pipelineSkyBg_ = nullptr;          // M-NL2-C：天穹背景 PSO 同格式锁定随重建
    pipelineBack_ = nullptr;
    pipelineNone_ = nullptr;
    pipelineWireBack_ = nullptr;
    pipelineWireNone_ = nullptr;
    pipelineOutline_ = nullptr;      // toon：描边壳随主管线一起重建（含 b0-only set）
    outlineBindingSet_ = nullptr;
    outlineBindingLayout_ = nullptr;
    vsOutline_ = nullptr;
    psOutline_ = nullptr;
    pipelineCullBack_ = nullptr;
    pipelineCullNone_ = nullptr;
    pipelineCullWireBack_ = nullptr;
    pipelineCullWireNone_ = nullptr;
}
void Scene::pollCullTimer(nvrhi::IDevice* device, HudFrame* hud) {
    if (!cull_ || !frustumCull_ || !hud) return;
    // M4.2：cull pass 计时轮询。必须在 hud_.build() 之前调用（viewer 每帧重建
    // HudFrame，晚于 build 写标志 = 永远显示不出来，M4.2 实测踩坑）。
    if (cullTimer_.ensure(device)) {
        float cullMs = 0.0f;
        if (!hud->deterministic && cullTimer_.poll(cullMs)) hud->cullMs = cullMs;
        hud->cullTimingAvailable = true;
    }
}

// M-PERF1：per-pass 计时轮询 + 每 pass 首次 resolve 日志锚。backend beginFrame
// 每帧无条件调用（gpuTimer_ poll 同款「移出 HUD 块」口径——--no-hud 截图回归
// 也要能出可断言锚），hud 可空。--pass-timing 关 = passTimingWanted_ 恒 false
// = 直返，query 一个都没建（Q-P5 零基线扰动）。deterministic 模式 valid 照置
// （面板有行）但 ms 不写真实值（cullMs 固定样本同款纪律，保截图 MD5 稳定）。
void Scene::pollPassTimers(nvrhi::IDevice* device, HudFrame* hud) {
    if (!passTimingWanted_) return;
    if (!passTimers_.available() && !passTimers_.ensure(device)) return;
    float ms[PassTimers::kPassCount] = {};
    bool  valid[PassTimers::kPassCount] = {};
    if (!passTimers_.poll(ms, valid)) return;
    for (int p = 0; p < PassTimers::kPassCount; ++p) {
        if (!valid[p]) continue;
        if (!passTimingLogged_[p]) {
            passTimingLogged_[p] = true;
            // 日志锚：通道 pass-timing + pass 名固定前缀，验收用例按前缀断言
            //（ms 值逐机不同，不进锚文本匹配段）。
            nl::core::log::infoCh("pass-timing", PassTimers::name(p),
                                  " first resolve: ", ms[p], " ms");
        }
        if (hud) {
            if (!hud->deterministic) hud->passTimingMs[p] = ms[p];
            hud->passTimingValid[p] = true;
        }
    }
}
void Scene::pollCullStats(nvrhi::IDevice* device) {
    if (!cull_ || !frustumCull_) return;
    if (cullSubmitted_ < 2) return;                       // 窗口未填满，尚无数据
    const std::uint32_t ready = cullSubmitted_ - 2;
    if (cullPolledSlot_ >= 0 && static_cast<std::uint32_t>(cullPolledSlot_) >= ready) return;
    const std::uint32_t slot = ready & 1u;
    void* p = device->mapBuffer(cullReadback_[slot], nvrhi::CpuAccessMode::Read);
    if (p) {
        // M5.2：槽位 8B —— [0]=可见簇数（args[1]）、[4]=可见三角数（triCounter[0]）。
        // M6.2：dag 模式 [8]=被 Hi-Z 剔除簇节点数（triCounter[1]，整树语义：被遮
        // 父簇的子树未访问不计入）。cull 模式回读环形仍 2 uint，不读 [8]。
        const auto* vals = static_cast<const std::uint32_t*>(p);
        cullVisibleCount_ = static_cast<int>(vals[0]);
        visibleTriangles_ = static_cast<int>(vals[1]);
        hizOccluded_ = dag_ ? static_cast<int>(vals[2]) : -1;
        // M6.0：金字塔最高 mip 的 asuint 位模式（仅 hiz 模式写入；M6.2 起槽位 [12]）。
        // M6.1：top 语义 = 全屏最远表面径向距离（max 口径，hiz.slang 文件头）。
        // 三态：v ∈ [0,1e8) = 真实最远表面距离；v ≥ 1e8 = 画面有清屏背景像素
        // （max 口径下合法值，返回 -2 = 背景主导哨兵）；NaN（0xFFFFFFFF 清零值）
        // = 尚无数据，返回 -1。
        if (hiz_) {
            float v;
            std::memcpy(&v, &vals[3], sizeof(v));
            if (v >= 0.0f && v < 1e8f)     hizTopFar_ = v;
            else if (v >= 1e8f && v < 2e9f) hizTopFar_ = -2.0f;
            else                            hizTopFar_ = -1.0f;
        } else {
            hizTopFar_ = -1.0f;
        }
        device->unmapBuffer(cullReadback_[slot]);
    } else {
        cullVisibleCount_ = -1;   // map 失败如实上报，不静默沿用旧值
        visibleTriangles_ = -1;
        hizOccluded_ = -1;
    }
    cullPolledSlot_ = static_cast<int>(ready);
}

// M13.1（S13，拍板 A）：可见簇列表回读消费。窗口与 pollCullStats 完全同款
// （ready = submitted-2，2 槽环形；mapBuffer 内部等 lastUseFence，两帧延迟下
// 正常零等待）。每槽 = 全簇 id 列表（vlListBytes_）+ 尾部 4B 可见数（拷自
// indirectArgs_[1]）。rt 链（frustum 恒关）无剔除 dispatch → cullSubmitted_
// 不增长 → 本函数恒无数据，buildClusterTlasFrame 走全簇恒等列表。
void Scene::pollClusterVisible(nvrhi::IDevice* device) {
    if (!clusterBlasRequested_ || !vlReadback_[0]) return;
    if (cullSubmitted_ < 2) return;                       // 窗口未填满，尚无数据
    const std::uint32_t ready = cullSubmitted_ - 2;
    if (clusterVlFrame_ >= 0 && static_cast<std::uint32_t>(clusterVlFrame_) >= ready) return;
    const std::uint32_t slot = ready & 1u;
    void* p = device->mapBuffer(vlReadback_[slot], nvrhi::CpuAccessMode::Read);
    if (!p) return;                                       // map 失败沿用上一份数据
    const auto* base = static_cast<const std::uint32_t*>(p);
    std::uint32_t count = base[vlListBytes_ / sizeof(std::uint32_t)];
    // 防御钳位：可见数由 GPU atomicAdd 累加，理论上不越界（每簇至多 emit 一次）。
    if (count > clusterBlas_.size()) count = static_cast<std::uint32_t>(clusterBlas_.size());
    clusterVlIds_.assign(base, base + count);
    clusterVlFrame_ = static_cast<int>(ready);
    device->unmapBuffer(vlReadback_[slot]);
}

// M2.3/M3.2 共用：把一份 .nmesh 展开成 ClusterVertex/索引。include 非空时只
// 展开掩码为 1 的簇（dag cut 用）；簇色按**本层内**的簇号烘（两后端同一 CPU
// hash，逐字节一致）。三角形展开用 triangleOffset+t*3 —— 它是字节偏移不是
// 三角号（M3.1 踩坑，meshlet.hpp 已钉死注释）。
//
// M3.2 踩坑：索引基址不能用 meshlet.vertexOffset——那是**文件内**偏移，只在
// 「全部簇按序全量展开」时恰好等于缓冲位置（M2.3 的唯一路径，所以一直没炸）。
// dag cut 的掩码跳簇后两者分叉：被跳簇之后的每个簇索引全部错位（M3.2 实测
// kept 簇整个消失）。基址必须取本簇顶点**入缓冲时**的实际位置。
void expandClusterData(const nl::core::NMeshData& nm, const std::vector<char>* include,
                       std::vector<ClusterVertex>& vertices,
                       std::vector<std::uint32_t>& indices) {
    for (std::size_t m = 0; m < nm.meshlets.size(); ++m) {
        if (include && !(*include)[m]) continue;
        const auto& meshlet = nm.meshlets[m];
        const std::uint32_t clusterBase = static_cast<std::uint32_t>(vertices.size());
        float color[3];
        clusterColor(static_cast<std::uint32_t>(m), color);
        for (std::uint32_t i = 0; i < meshlet.vertexCount; ++i) {
            const auto& mv = nm.vertices[meshlet.vertexOffset + i];
            ClusterVertex cv;
            cv.v = { mv.pos[0], mv.pos[1], mv.pos[2],
                     mv.normal[0], mv.normal[1], mv.normal[2],
                     mv.uv[0], mv.uv[1],
                     mv.uv1[0], mv.uv1[1] };   // #11
            cv.color[0] = color[0]; cv.color[1] = color[1]; cv.color[2] = color[2];
            vertices.push_back(cv);
        }
        const std::uint32_t base = meshlet.triangleOffset;
        for (std::uint32_t t = 0; t < meshlet.triangleCount; ++t) {
            for (int k = 0; k < 3; ++k) {
                indices.push_back(clusterBase +
                                  nm.triangles[base + t * 3 + static_cast<std::uint32_t>(k)]);
            }
        }
    }
}

// M2.3：读一份 .nmesh（原位层或分层资产）→ 展开成顶点/索引 → 新建 VB/IB 并上传，
// 最后才替换句柄。切层和首次加载走同一条路径，保证「L0 直读」与「滑条切到 L0」
// 的画面完全一致；失败时旧层的 buffer / 计数原封不动。
bool Scene::uploadClusterMesh(nvrhi::IDevice* device, const char* nmeshFile,
                              std::string& outError) {
    // ---- 1. 读 .nmesh 资产（M1.2 的 loadNMesh 已校验 magic/版本/截断/窗口越界）----
    const std::string assetPath = std::string(nl::core::paths::meshletDir() + "/") + nmeshFile;
    nl::core::NMeshData nm;
    std::string loadError;
    if (!nl::core::loadNMesh(assetPath.c_str(), nm, loadError)) {
        outError = std::string(nmeshFile) + ": " + loadError;
        return false;
    }
    if (nm.meshlets.empty() || nm.triangles.empty()) {
        outError = std::string(nmeshFile) + " has no meshlets"; return false;
    }

    // ---- 2. 展开成渲染数据（全簇）----
    std::vector<ClusterVertex> vertices;
    vertices.reserve(nm.vertices.size());
    std::vector<std::uint32_t> indices;
    indices.reserve(nm.triangles.size());
    expandClusterData(nm, nullptr, vertices, indices);

    // ---- 3. 新建 VB/IB 上传并替换句柄 ----
    if (!uploadClusterData(device, vertices, indices, nmeshFile,
                           nm.lodMeta.present ? static_cast<int>(nm.lodMeta.level) : 0,
                           nm.lodMeta.present ? nm.lodMeta.maxError : 0.0f, outError)) {
        return false;
    }
    dagGroup_ = -1;          // 纯层加载：无下钻状态
    dagGroupError_ = 0.0f;
    dagGroupSphere_[0] = dagGroupSphere_[1] = dagGroupSphere_[2] = dagGroupSphere_[3] = 0.0f;
    nl::core::log::debugCh("scene", "cluster mesh uploaded: ", nmeshFile,
                         " vertices=", vertices.size(),
                         " triangles=", triangleCount_,
                         " meshlets=", nm.meshlets.size(),
                         " lodLevel=", lodLevel_,
                         " maxError=", lodMaxError_);
    return true;
}

// M3.2：dag-top 的组原子下钻。详见 scene.hpp 注释。
bool Scene::setDagCut(nvrhi::IDevice* device, const char* topFile, const char* childFile,
                      int drillGroup, std::string& outError) {
    const auto load = [&outError](const char* file, nl::core::NMeshData& out) -> bool {
        const std::string path = std::string(nl::core::paths::meshletDir() + "/") + file;
        std::string err;
        if (!nl::core::loadNMesh(path.c_str(), out, err)) {
            outError = std::string(file) + ": " + err;
            return false;
        }
        if (out.meshlets.empty() || out.triangles.empty()) {
            outError = std::string(file) + " has no meshlets";
            return false;
        }
        return true;
    };
    nl::core::NMeshData top, child;
    if (!load(topFile, top) || !load(childFile, child)) return false;

    // ---- 校验 DAG 血缘：没有血缘 / 组号越界 / gen 区间越界一律显式失败 ----
    if (!child.lodMeta.dagPresent || child.lodMeta.dagGroups.empty()) {
        outError = std::string(childFile) + " has no DAG lineage (meta version 2)";
        return false;
    }
    if (drillGroup < 0 ||
        static_cast<std::size_t>(drillGroup) >= child.lodMeta.dagGroups.size()) {
        outError = "dag drill group " + std::to_string(drillGroup) + " out of range 0.." +
                   std::to_string(child.lodMeta.dagGroups.size() - 1) + " (" + childFile + ")";
        return false;
    }
    const auto& group = child.lodMeta.dagGroups[static_cast<std::size_t>(drillGroup)];
    if (group.genCount == 0) {
        outError = "dag drill group " + std::to_string(drillGroup) + " is terminal (genCount=0)";
        return false;
    }
    if (group.genFirst + group.genCount > top.meshlets.size()) {
        outError = "dag drill group " + std::to_string(drillGroup) + " gen range [" +
                   std::to_string(group.genFirst) + ", " +
                   std::to_string(group.genFirst + group.genCount) + ") exceeds " +
                   topFile + " (" + std::to_string(top.meshlets.size()) + " clusters)";
        return false;
    }
    if (child.lodMeta.clusterGroup.size() != child.meshlets.size()) {
        outError = std::string(childFile) + " clusterGroup table size mismatch";
        return false;
    }

    // ---- 顶层：挖掉该组生成的父簇；子层：只取该组成员簇 ----
    std::vector<char> topInclude(top.meshlets.size(), 1);
    for (std::uint32_t i = 0; i < group.genCount; ++i)
        topInclude[group.genFirst + i] = 0;
    std::vector<char> childInclude(child.meshlets.size(), 0);
    for (std::size_t m = 0; m < child.meshlets.size(); ++m)
        if (child.lodMeta.clusterGroup[m] == static_cast<std::uint32_t>(drillGroup))
            childInclude[m] = 1;

    std::vector<ClusterVertex> vertices;
    std::vector<std::uint32_t> indices;
    expandClusterData(top, &topInclude, vertices, indices);
    expandClusterData(child, &childInclude, vertices, indices);
    if (indices.empty()) {
        outError = "dag cut produced an empty mesh"; return false;
    }

    // 顶层元数据照旧上报（HUD 的 lod N/M 与 maxErr 描述的是被 cut 的顶层）。
    const int topLevel = top.lodMeta.present ? static_cast<int>(top.lodMeta.level) : 0;
    const float topError = top.lodMeta.present ? top.lodMeta.maxError : 0.0f;
    if (!uploadClusterData(device, vertices, indices, topFile, topLevel, topError, outError)) {
        return false;
    }
    dagGroup_ = drillGroup;
    dagGroupError_ = group.error;
    for (int i = 0; i < 4; ++i) dagGroupSphere_[i] = group.sphere[i];
    nl::core::log::infoCh("scene", "dag cut: ", topFile, " minus parents [", group.genFirst, ", ",
                        group.genFirst + group.genCount, ") <- ", childFile,
                        " group ", drillGroup,
                        " (error=", group.error, ") | triangles=", triangleCount_);
    return true;
}

// M2.3/M3.2 共用：建新 VB/IB 上传并替换句柄与计数。老句柄此刻还在用；替换后
// 由 NVRHI 引用计数延迟释放。失败时旧 buffer / 计数原封不动（先成功后替换）。
bool Scene::uploadClusterData(nvrhi::IDevice* device,
                              const std::vector<ClusterVertex>& vertices,
                              const std::vector<std::uint32_t>& indices,
                              const char* modelName, int lodLevel, float maxError,
                              std::string& outError) {
    nvrhi::BufferDesc vbDesc;
    vbDesc.byteSize = vertices.size() * sizeof(ClusterVertex);
    vbDesc.isVertexBuffer = true;
    vbDesc.debugName = "ClusterVB";
    vbDesc.initialState = nvrhi::ResourceStates::CopyDest;
    nvrhi::BufferHandle vb = device->createBuffer(vbDesc);
    nvrhi::BufferDesc ibDesc;
    ibDesc.byteSize = indices.size() * sizeof(std::uint32_t);
    ibDesc.isIndexBuffer = true;
    ibDesc.debugName = "ClusterIB";
    ibDesc.initialState = nvrhi::ResourceStates::CopyDest;
    nvrhi::BufferHandle ib = device->createBuffer(ibDesc);
    if (!vb || !ib) { outError = "createBuffer failed for cluster VB/IB"; return false; }

    nvrhi::CommandListHandle upload = device->createCommandList();
    upload->open();
    upload->beginTrackingBufferState(vb, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(vb, vertices.data(), vertices.size() * sizeof(ClusterVertex));
    upload->setPermanentBufferState(vb, nvrhi::ResourceStates::VertexBuffer);
    upload->beginTrackingBufferState(ib, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(ib, indices.data(), indices.size() * sizeof(std::uint32_t));
    upload->setPermanentBufferState(ib, nvrhi::ResourceStates::IndexBuffer);
    upload->close();
    device->executeCommandList(upload);

    vertexBuffer_ = vb;
    indexBuffer_ = ib;
    indexCount_ = static_cast<std::uint32_t>(indices.size());
    triangleCount_ = indexCount_ / 3;
    modelName_ = modelName;
    lodLevel_ = lodLevel;
    lodMaxError_ = maxError;

    // M5.0：显示几何的联合包围球（模型空间 == 世界空间，model 恒为单位阵）。
    // 中心 = 包围盒中心、半径 = 中心到最远顶点；S5 屏幕误差投影的默认球数据源
    //（下钻时 viewer 优先用组记录球 dagGroupSphere_，更贴组原子 cut 语义）。
    if (!vertices.empty()) {
        float minX = vertices[0].v.px, minY = vertices[0].v.py, minZ = vertices[0].v.pz;
        float maxX = minX, maxY = minY, maxZ = minZ;
        for (const auto& v : vertices) {
            if (v.v.px < minX) minX = v.v.px;
            if (v.v.py < minY) minY = v.v.py;
            if (v.v.pz < minZ) minZ = v.v.pz;
            if (v.v.px > maxX) maxX = v.v.px;
            if (v.v.py > maxY) maxY = v.v.py;
            if (v.v.pz > maxZ) maxZ = v.v.pz;
        }
        const float cx = 0.5f * (minX + maxX);
        const float cy = 0.5f * (minY + maxY);
        const float cz = 0.5f * (minZ + maxZ);
        float r2 = 0.0f;
        for (const auto& v : vertices) {
            const float dx = v.v.px - cx, dy = v.v.py - cy, dz = v.v.pz - cz;
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 > r2) r2 = d2;
        }
        assetSphere_[0] = cx;
        assetSphere_[1] = cy;
        assetSphere_[2] = cz;
        assetSphere_[3] = std::sqrt(r2);
    } else {
        assetSphere_[0] = assetSphere_[1] = assetSphere_[2] = assetSphere_[3] = 0.0f;
    }
    return true;
}

bool Scene::setClusterLevel(nvrhi::IDevice* device, const char* nmeshFile,
                            std::string& outError) {
    return uploadClusterMesh(device, nmeshFile, outError);
}

// M6.0：金字塔/预通道帧缓冲/各级绑定集按视口尺寸懒建（FramebufferInfo 只有格式
// 没有尺寸）。resize 后尺寸变化 → 整组重建；失败置 hizFailed_ 后续帧跳过 hiz。
bool Scene::ensureHizTargets(nvrhi::IDevice* device, float viewportW, float viewportH,
                             std::string& outError) {
    const std::uint32_t w = static_cast<std::uint32_t>(viewportW + 0.5f);
    const std::uint32_t h = static_cast<std::uint32_t>(viewportH + 0.5f);
    if (w == 0 || h == 0) { outError = "hiz: zero viewport"; return false; }
    // 尺寸向上取 2 的幂（UE 的 HZB 同款 POT 口径）。D3D12/Vulkan 都限制
    // mipLevels ≤ floor(log2(maxdim))+1——非 POT 视口的 ceil 对半链（640 宽
    // 要 11 层，上限只有 10）直接超规格：DX12 debug layer 报错、Vulkan 驱动
    // 静默建坏（SRV/UAV 全踩坑，M6.0 首跑白剪影 + top pending 的根因）。
    // POT 化后链长恰 = log2+1，ceil 对半保守性成立；mip0 视口外区域每帧
    // 清 1e9，不遮挡（保守方向正确）。
    std::uint32_t pw = 1, ph = 1;
    while (pw < w) pw <<= 1;
    while (ph < h) ph <<= 1;
    if (hizPyramid_ && hizW_ == pw && hizH_ == ph) return true;   // 懒建判据按 POT 尺寸
    hizW_ = pw;
    hizH_ = ph;
    hizJustCreated_ = true;   // 帧内 cmd 补全 mip 清屏（draw 里消费后复位）

    // mip 层数：逐级 ceil 对半直至 1 texel（最高层 = 全屏最近距离）。POT 尺寸
    // 下 ceil 对半链长 == log2+1，与 D3D12/Vulkan mip 上限规则精确一致。
    hizMipCount_ = 1;
    std::uint32_t m = std::max(hizW_, hizH_);
    while (m > 1) { m = (m + 1) / 2; ++hizMipCount_; }

    // 金字塔：R32F 全 mip；mip0 兼任深度预通道颜色 RT，mip>=1 compute 写。
    nvrhi::TextureDesc pDesc;
    pDesc.width = hizW_;
    pDesc.height = hizH_;
    pDesc.format = nvrhi::Format::R32_FLOAT;
    pDesc.mipLevels = hizMipCount_;
    pDesc.isRenderTarget = true;
    pDesc.isUAV = true;
    pDesc.initialState = nvrhi::ResourceStates::ShaderResource;
    pDesc.keepInitialState = true;
    // 优化 clear value = mip0 每帧清的 1e9（D3D12 要求 RT 创建时带 clear value，
    // 否则 ClearRenderTargetView 每帧报 info message 被计入 deviceErrors）。
    pDesc.setClearValue(nvrhi::Color(1e9f, 1e9f, 1e9f, 1e9f));
    pDesc.debugName = "HizPyramid";
    hizPyramid_ = device->createTexture(pDesc);
    if (!hizPyramid_) { outError = "createTexture failed for hiz pyramid"; return false; }

    // 预通道专用 D32 附件（硬件 less 测试保证 mip0 每像素存最近表面）。
    // 尺寸随金字塔 POT 化（Vulkan 帧缓冲要求附件等尺寸）；视口只有 w×h，
    // 视口外深度清 1.0 不参与。
    nvrhi::TextureDesc dDesc;
    dDesc.width = hizW_;
    dDesc.height = hizH_;
    dDesc.format = nvrhi::Format::D32;
    dDesc.isRenderTarget = true;
    dDesc.initialState = nvrhi::ResourceStates::DepthWrite;
    dDesc.keepInitialState = true;
    dDesc.setClearValue(nvrhi::Color(1.0f));
    dDesc.debugName = "HizPrepassDepth";
    hizDepth_ = device->createTexture(dDesc);
    if (!hizDepth_) { outError = "createTexture failed for hiz prepass depth"; return false; }

    {
        nvrhi::FramebufferDesc fbDesc;
        fbDesc.addColorAttachment(hizPyramid_, nvrhi::TextureSubresourceSet(0, 1, 0,
            nvrhi::TextureSubresourceSet::AllArraySlices));
        fbDesc.setDepthAttachment(hizDepth_);
        prepassFramebuffer_ = device->createFramebuffer(fbDesc);
    }
    if (!prepassFramebuffer_) { outError = "createFramebuffer failed for hiz prepass"; return false; }

    // 各级降采样绑定集：SRV(0)=mip L-1 单 mip（Load LOD 相对视图基 mip）+
    // UAV(0)=mip L + b1。索引 = 层号 L（[0] 未用）。
    chainSets_.assign(hizMipCount_, nullptr);
    for (std::uint32_t L = 1; L < hizMipCount_; ++L) {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, hizPyramid_,
            nvrhi::Format::UNKNOWN,
            nvrhi::TextureSubresourceSet(L - 1, 1, 0,
                                         nvrhi::TextureSubresourceSet::AllArraySlices)))
           .addItem(nvrhi::BindingSetItem::Texture_UAV(0, hizPyramid_,
            nvrhi::Format::R32_FLOAT,
            nvrhi::TextureSubresourceSet(L, 1, 0,
                                         nvrhi::TextureSubresourceSet::AllArraySlices)))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, hizConstants_));
        chainSets_[L] = device->createBindingSet(sd, chainLayout_);
        if (!chainSets_[L]) { outError = "createBindingSet failed for hiz chain level"; return false; }
    }

    // top 回读绑定集：SRV = 最高 mip（1 texel）+ UAV = 计数器。
    {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, hizPyramid_,
            nvrhi::Format::UNKNOWN,
            nvrhi::TextureSubresourceSet(hizMipCount_ - 1, 1, 0,
                                         nvrhi::TextureSubresourceSet::AllArraySlices)))
           .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(0, hizTop_))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, hizConstants_));
        topSet_ = device->createBindingSet(sd, topLayout_);
    }
    if (!topSet_) { outError = "createBindingSet failed for hiz top"; return false; }

    // 可视化绑定集：SRV 全 mip（绝对 mip 号 Load）+ b1。
    {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, hizPyramid_))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, hizConstants_));
        vizSet_ = device->createBindingSet(sd, vizLayout_);
    }
    if (!vizSet_) { outError = "createBindingSet failed for hiz viz"; return false; }

    // M6.1：dag 遍历的 hiz 态绑定集（t8 = 真金字塔全 mip SRV）。布局与
    // dagComputeSet_ 同一个（§2.7 互斥使用，不并存）。
    {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, dagConstants_))
          .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, clusterSpheres_))
          .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(2, dagClusterErrors_))
          .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(3, dagGroups_))
          .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(4, dagMembers_))
          .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(5, dagGenGroup_))
          .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(6, dagClusterLevel_))
          .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(7, clusterMeta_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(8, hizPyramid_))
          .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(0, visibleList_))
          .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(1, indirectArgs_))
          .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(2, dagGroupExpanded_))
          .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(3, triCounter_));
        dagHizSet_ = device->createBindingSet(sd, dagComputeLayout_);
    }
    if (!dagHizSet_) { outError = "createBindingSet failed for dag hiz set"; return false; }

    // 新建/重建金字塔的全 mip 清屏放到**帧内 cmd**（draw 里 hizJustCreated_ 消费；
    // 此处处于已打开的帧命令列表作用域，NVRHI 禁止再开第二个 immediate 列表）。
    // 下一帧遍历读到「全部不遮挡」的保守缺省，避免首帧未定义数据造成假剔除。
    hizReady_ = true;   // 下一帧起遍历可开遮挡测试（本帧遍历已跑完，天然一帧延迟）
    return true;
}

// ============================================================================
// M9.0：material.slang（全屏 PS）与 direct.slang（compute CS）共用同一份绑定
// 槽位表 / 常量写入，避免两条链各写一份而漂移。§2.18 以本函数为实读结论。
// ============================================================================

bool Scene::ensureVisbufTargets(nvrhi::IDevice* device, float viewportW, float viewportH,
                                std::string& outError) {
    const std::uint32_t w = static_cast<std::uint32_t>(viewportW + 0.5f);
    const std::uint32_t h = static_cast<std::uint32_t>(viewportH + 0.5f);
    if (w == 0 || h == 0) { outError = "visbuf: zero viewport"; return false; }
    if (visBuffer_ && visW_ == w && visH_ == h && visRasterSet_ && visVizSet_
        && (!pulling_ || matResolveSet_)) return true;
    visW_ = w;
    visH_ = h;

    // 每像素一个 u64：高 32 = asuint(deviceZ)，低 32 = clusterId<<8 | triId。
    // structStride=8 是 RWStructuredBuffer<uint64_t> 的 UAV 视角要求；
    // canHaveUAVs 同时让 NVRHI 能建 DX12 的 R32_UINT typed clear UAV
    // （clearBufferUInt(0xFFFFFFFF) → 每个 u32 全 1 → u64 = VIS_EMPTY）。
    // keepInitialState：每条命令列表从 CopyDest 出发，帧内由状态跟踪动态晋升
    // clear(CopyDest/UAV) → raster(UAV) → viz(ShaderResource)，visibleList_ 同款。
    nvrhi::BufferDesc bd;
    bd.byteSize = static_cast<std::uint64_t>(w) * h * sizeof(std::uint64_t);
    bd.structStride = 8;
    bd.canHaveUAVs = true;
    bd.initialState = nvrhi::ResourceStates::CopyDest;
    bd.keepInitialState = true;
    bd.debugName = "VisBufferU64";
    visBuffer_ = device->createBuffer(bd);
    if (!visBuffer_) { outError = "createBuffer failed for vis buffer"; return false; }

    nvrhi::BindingSetDesc rSet;
    rSet.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_))
        .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, visConstants_))
        .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, vertexPool_))
        .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(2, localIndices_))
        .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(3, clusterMeta_))
        .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(4, visibleList_))
        .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(0, visBuffer_));
    rSet.addItem(nvrhi::BindingSetItem::ConstantBuffer(2, waterConstants_));   // M-WAT1 恒绑
    visRasterSet_ = device->createBindingSet(rSet, visRasterLayout_);
    if (!visRasterSet_) { outError = "createBindingSet failed for vis raster"; return false; }

    // viz set 把同一块 buffer 绑成 SRV(t0)：与 raster 的 UAV(u0) 只是两个视图，
    // 不涉及拷贝。§2.7 单 BindingSet 指每条管线一个 set，不是全场只能有一个。
    nvrhi::BindingSetDesc vSet;
    vSet.addItem(nvrhi::BindingSetItem::ConstantBuffer(1, visConstants_))
        .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(0, visBuffer_));
    visVizSet_ = device->createBindingSet(vSet, visVizLayout_);
    if (!visVizSet_) { outError = "createBindingSet failed for vis viz"; return false; }

    // M7.1 / M9.0：材质反解与 compute 直光共用同一份槽位表。visBuffer_ 换对象
    // 时 directComputeSet_ 也必须重建（drawShadow 另有尺寸版本闸兜底）。
    directComputeSet_ = nullptr;
    directVsmSet_ = nullptr;   // M15.1：csDirectVsm set 同款兜底
    if (pulling_) {
        nvrhi::BindingSetDesc mSet;
        addResolveSetItems(mSet);
        mSet.addItem(nvrhi::BindingSetItem::ConstantBuffer(4, rasterFogCB_));   // M-WEA2 raster 直光雾
        mSet.addItem(nvrhi::BindingSetItem::ConstantBuffer(5, waterConstants_));   // M-WAT1 恒绑
        matResolveSet_ = device->createBindingSet(mSet, matResolveLayout_);
        if (!matResolveSet_) { outError = "createBindingSet failed for mat resolve"; return false; }
    }
    return true;
}

// ---- M-EFF1：shader 热更账本（实现；设计注释见 scene.hpp HotShaderEntry）----
void Scene::hotShaderRegister(const char* file, nvrhi::ShaderType type, const char* entry,
                              nvrhi::ShaderHandle& slot) {
    for (auto& h : hotShaders_) {
        if (h.file == file) { h.slot = std::addressof(slot); h.type = type; h.entry = entry; return; }
    }
    HotShaderEntry e;
    e.file  = file;
    e.type  = type;
    e.entry = entry;
    e.slot  = std::addressof(slot);
    hotShaders_.push_back(std::move(e));
}

void Scene::hotPsoLink(const char* file, nvrhi::GraphicsPipelineHandle& pso) {
    for (auto& h : hotShaders_) {
        if (h.file == file) {
            // 幂等（M-TOOL2）：同一 (file, PSO) 重复 link 只记一次。
            for (auto* q : h.gPsoSlots) if (q == std::addressof(pso)) return;
            h.gPsoSlots.push_back(std::addressof(pso)); return;
        }
    }
    // 顺序错误（link 先于 register）：登记面缺口，热更时该 PSO 不参与重建。
    nl::core::log::warnCh("scene", "hot reload: pso link before register: ", file);
}

void Scene::hotPsoLinkC(const char* file, nvrhi::ComputePipelineHandle& pso) {
    for (auto& h : hotShaders_) {
        if (h.file == file) {
            for (auto* q : h.cPsoSlots) if (q == std::addressof(pso)) return;
            h.cPsoSlots.push_back(std::addressof(pso)); return;
        }
    }
    nl::core::log::warnCh("scene", "hot reload: pso link before register: ", file);
}

bool Scene::hotReloadShader(nvrhi::IDevice* device, const char* fileStem, std::string& outError) {
    for (auto& h : hotShaders_) {
        if (h.file != fileStem || h.slot == nullptr) continue;
        const std::string path =
            nl::core::paths::shaderDir() + "/" + fileStem + "." + shaderSuffix_;
        std::vector<std::uint8_t> blob;
        // 失败保旧（w-slang 铁律）：读失败/建失败都不动槽位与 PSO，画面停在旧态。
        if (!readFileBytes(path.c_str(), blob)) {
            outError = "hot reload: read failed: " + path;
            return false;
        }
        nvrhi::ShaderDesc desc;
        desc.setShaderType(h.type).setEntryName(h.entry);
        nvrhi::ShaderHandle fresh = device->createShader(desc, blob.data(), blob.size());
        if (!fresh) {
            outError = std::string("hot reload: createShader failed: ") + fileStem;
            return false;
        }
        *h.slot = fresh;                            // 原位替换（旧 handle 由存活 PSO 保活）
        for (auto* p : h.gPsoSlots) *p = nullptr;   // 下一帧 ensurePipelines 懒建重建
        for (auto* p : h.cPsoSlots) *p = nullptr;
        nl::core::log::infoCh("scene", "hot reload: ", fileStem, " -> ",
                              h.gPsoSlots.size() + h.cPsoSlots.size(), " PSO invalidated");
        return true;
    }
    outError = "hot reload: unregistered shader (restart to apply): " + std::string(fileStem);
    return false;
}

// ---- M-EFF1.2：png/ktx2 纹理热重载（范围与机制见 scene.hpp 声明处注释）----
bool Scene::hotReloadTexture(nvrhi::IDevice* device, const char* path, std::string& outError) {
    const std::string p(path);
    // 粒子贴图：路径尾段 == 当前 nfx basename → 重跑 ensureTexture（重读 png →
    // CPU 缓存更新 → texturePendingUpload_ = true → 下一帧 draw writeTexture 原位上传）。
    if (particles_.nfxActive() && !particles_.textureBasename().empty() &&
        p.size() >= particles_.textureBasename().size() &&
        p.compare(p.size() - particles_.textureBasename().size(),
                  particles_.textureBasename().size(),
                  particles_.textureBasename()) == 0) {
        if (particles_.ensureTexture(device, outError)) {
            nl::core::log::infoCh("scene", "hot reload: particle texture ", path);
            return true;
        }
        outError = "hot reload: particle texture failed: " + outError;
        return false;
    }
#if NL_WITH_DEMO
    // --ktx2 参考图：与登记路径一致 → 重跑 loadCompareImage + binding 置 null
    // （compareSet_ 懒建持有旧纹理 SRV，必须重建；PSO 不依赖纹理保留）。
    if (!comparePath_.empty() && p == comparePath_) {
        if (loadCompareImage(path, outError)) {
            compareSet_ = nullptr;   // 下一帧 drawCompareImage 懒建段用新纹理重建
            for (auto& s : compareCubeSets_) s = nullptr;   // M-TOOL2：cube 逐面 set 同步失效
            nl::core::log::infoCh("scene", "hot reload: compare image ", path);
            return true;
        }
        outError = "hot reload: compare image failed: " + outError;
        return false;
    }
#endif // NL_WITH_DEMO
    outError = "hot reload: unregistered texture (not watched): " + p;
    return false;
}

// ---- M-TOOL2：shadow 主 PSO 懒建化 ----
// 原为 initScene 一次性建（无重建路径，热更置空即永久失效）。抽成方法后：
// initScene 首建 + draw 位点检测 null 重建（热更置空 → 下一帧自动恢复，
// 与 blit/tonemap/bloom/god 全族同款懒建纪律）。renderState 逐字保持原样
// （cull=None + R32F MIN 混合 + 无深度测试，M-E1b.4 口径）。

// ---- M-TOOL2：shadow/present 链热更账本登记（幂等，bool 闸）----
// normal 模式不走 initScene（验收卡实测：unregistered shader）——登记只依赖
// 成员槽位地址，任何模式第一次进 draw 前调一次即可。场景模式在 initScene 调，
// normal 模式由 drawCompareImage 懒建路径兜底。
void Scene::ensureHotLedger() {
    if (hotLedgerDone_) return;
    hotLedgerDone_ = true;
    auto regPS = [this](const char* stem, nvrhi::ShaderType t, nvrhi::ShaderHandle& slot) {
        hotShaderRegister(stem, t, "main", slot);
    };
    // rt.present 族（文件 rt.<stem>.<suffix>）
    regPS("rt.vsrtpresent",   nvrhi::ShaderType::Vertex, vsRtPresent_);
    regPS("rt.psrtpresent",   nvrhi::ShaderType::Pixel,  psRtPresent_);
    regPS("rt.psblittohdr",   nvrhi::ShaderType::Pixel,  psBlitToHdr_);
    regPS("rt.pstonemap",     nvrhi::ShaderType::Pixel,  psTonemap_);
    regPS("rt.psbloomextract",nvrhi::ShaderType::Pixel,  psBloomExtract_);
    regPS("rt.psbloomblurh",  nvrhi::ShaderType::Pixel,  psBloomBlurH_);
    regPS("rt.psbloomblurv",  nvrhi::ShaderType::Pixel,  psBloomBlurV_);
    regPS("rt.psrefpresent",  nvrhi::ShaderType::Pixel,  psRefPresent_);
    regPS("rt.psmirror",      nvrhi::ShaderType::Pixel,  psMirror_);
    regPS("rt.pscompare",     nvrhi::ShaderType::Pixel,  psCompare_);
    // godrays 族（文件 godrays.<stem>.<suffix>）
    regPS("godrays.psgodraysblack", nvrhi::ShaderType::Pixel,  psGodraysBlack_);
    regPS("godrays.vsgodraysquad",  nvrhi::ShaderType::Vertex, vsGodraysQuad_);
    regPS("godrays.psgodraysquad",  nvrhi::ShaderType::Pixel,  psGodraysQuad_);
    regPS("godrays.vsgodraysfull",  nvrhi::ShaderType::Vertex, vsGodraysFull_);
    regPS("godrays.psgodraysradial",nvrhi::ShaderType::Pixel,  psGodraysRadial_);
    // vsshadow/psshadow 在 initScene 登记（shader 创建处）；此处补登记兜底
    // normal 模式（槽位 null 时热更 = 直接新建 shader，PSO 槽位恒 null 无需失效）。
    regPS("vsshadow", nvrhi::ShaderType::Vertex, vsShadow_);
    regPS("psshadow", nvrhi::ShaderType::Pixel,  psShadow_);
    // PSO link（vsRtPresent_ 被九条全屏 pass 共用；godOccl 双依赖）
    hotPsoLink("rt.vsrtpresent",    blitPSO_);
    hotPsoLink("rt.vsrtpresent",    tonemapPSO_);
    hotPsoLink("rt.vsrtpresent",    bloomExtractPSO_);
    hotPsoLink("rt.vsrtpresent",    bloomBlurHPSO_);
    hotPsoLink("rt.vsrtpresent",    bloomBlurVPSO_);
    hotPsoLink("rt.vsrtpresent",    refPresentPSO_);
    hotPsoLink("rt.vsrtpresent",    mirrorPresentPSO_);
    hotPsoLink("rt.vsrtpresent",    pipPresentPSO_);
    hotPsoLink("rt.vsrtpresent",    comparePSO_);
    hotPsoLink("rt.psblittohdr",    blitPSO_);
    hotPsoLink("rt.pstonemap",      tonemapPSO_);
    hotPsoLink("rt.psbloomextract", bloomExtractPSO_);
    hotPsoLink("rt.psbloomblurh",   bloomBlurHPSO_);
    hotPsoLink("rt.psbloomblurv",   bloomBlurVPSO_);
    hotPsoLink("rt.psrefpresent",   refPresentPSO_);
    hotPsoLink("rt.psmirror",       mirrorPresentPSO_);
    hotPsoLink("rt.psmirror",       pipPresentPSO_);
    hotPsoLink("rt.pscompare",      comparePSO_);
    hotPsoLink("godrays.psgodraysblack", godOcclPSO_);
    hotPsoLink("godrays.vsgodraysquad",  godQuadPSO_);
    hotPsoLink("godrays.psgodraysquad",  godQuadPSO_);
    hotPsoLink("godrays.vsgodraysfull",  godRadialPSO_);
    hotPsoLink("godrays.psgodraysradial",godRadialPSO_);
    hotPsoLink("vsshadow", pipelineShadow_);
    hotPsoLink("vsshadow", godOcclPSO_);
    hotPsoLink("psshadow", pipelineShadow_);
}

// M-MS0：mesh shader 硬件光栅管线懒建（--mesh-raster 首帧触发）。绑定布局与
// visRasterLayout_ 同构（MS 消费 b0/t1..t4/b2，PS 消费 b1/u0），直接复用
// visRasterSet_。渲染态逐字照抄 visRasterPSO_（CCW 正面 + Back 剔除 + 深度
// 测试/写入）——两条光栅路径对拍的前提就是除光栅器本体外的全部状态一致。
// 尺寸变化（窗口 resize）重建：mesh PSO 与 fb 格式锁定，ensureVisbufTargets
// 同款纪律。Feature::Meshlets 不支持 → 失败锁存 + 回落软件光栅（对拍工具
// 语义，不 fatal）。

// ---- M-A5：CPU 蒙皮场景（口径见 scene.hpp initSkin 注释）----
bool Scene::initSkin(nvrhi::IDevice* device, const char* shaderSuffix,
                     const char* vsEntry, const char* psEntry,
                     const char* modelFile, std::string& outError) {
    shaderSuffix_ = shaderSuffix;   // M-P3：供 dbgLines_.ensure 定位 debug_line 字节码
    skinMode_ = true;

    // ---- 1. 同一份 model.slang 字节码：CPU 蒙皮后的顶点就是普通 POS/NORM/UV 流，
    //         管线/常量布局与 init 完全共用，不新增 shader（一份 .slang 单源纪律）----
    auto shaderPath = [shaderSuffix](const char* stage) {
        return nl::core::paths::shaderDir() + "/model." + stage + "." + shaderSuffix;
    };
    std::vector<std::uint8_t> vsBlob, psBlob;
    if (!readFileBytes(shaderPath("vs").c_str(), vsBlob) ||
        !readFileBytes(shaderPath("ps").c_str(), psBlob)) {
        outError = std::string("failed to load model shader (") + shaderSuffix +
                   ") from " + nl::core::paths::shaderDir();
        return false;
    }
    nvrhi::ShaderDesc vsDesc;
    vsDesc.setShaderType(nvrhi::ShaderType::Vertex).setEntryName(vsEntry);
    nvrhi::ShaderDesc psDesc;
    psDesc.setShaderType(nvrhi::ShaderType::Pixel).setEntryName(psEntry);
    vs_ = device->createShader(vsDesc, vsBlob.data(), vsBlob.size());
    ps_ = device->createShader(psDesc, psBlob.data(), psBlob.size());
    if (!vs_ || !ps_) { outError = "createShader failed for model shaders"; return false; }

    // ---- 2. rigged GLB：骨架 + clips + 绑定 + bind 空间网格（nl::anim 纯逻辑层）----
    const std::string modelPath = std::string(nl::core::paths::assetDir() + "/") + modelFile;
    nl::anim::SkinnedMeshData meshData;
    std::string err;
    if (!nl::anim::loadGltfSkinnedModel(modelPath, skinSkeleton_, skinClips_,
                                        meshData, skinBinding_, err)) {
        outError = std::string(modelFile) + ": " + err;
        return false;
    }
    if (skinClips_.empty()) {
        outError = std::string(modelFile) + ": rigged model has no animation clip";
        return false;
    }
    const std::size_t vertexCount = meshData.positions.size();
    skinBasePos_ = meshData.positions;
    skinBaseNrm_ = meshData.normals;

    // M-A5：蒙皮输出包围盒中心——rigged 资产的网格在 bind 空间（中心≈原点），
    // 但骨骼动画采样后输出站姿（如 CesiumMan 站在 y=0、身高 1.4），而
    // OrbitCamera target 硬编码 (0,0,0)。init 时先做一次 t=0 蒙皮，取其输出
    // 包围盒中心作为逐帧后蒙皮刚体平移量（不碰蒙皮数学），模型居中于原点。
    skinCenter_ = {0.0f, 0.0f, 0.0f};
    skinPos_.resize(vertexCount);
    skinNrm_.resize(vertexCount);
    if (!skinClips_.empty() && vertexCount > 0) {
        skinLocal_.resize(skinSkeleton_.boneCount());
        skinModel_.resize(skinSkeleton_.boneCount());
        const nl::anim::AnimClip& probe = skinClips_[0];
        if (nl::anim::sampleClip(probe, 0.0f, skinLocal_) &&
            nl::anim::localToModel(skinLocal_, skinSkeleton_, skinModel_)) {
            nl::anim::computePalette(skinPalette_, skinModel_, skinBinding_.inverseBind);
            nl::anim::skinPositions(skinPos_, skinBasePos_, skinPalette_, skinBinding_);
            nl::anim::Vec3 mn = skinPos_.front(), mx = skinPos_.front();
            for (const auto& p : skinPos_) {
                mn.x = std::min(mn.x, p.x); mn.y = std::min(mn.y, p.y); mn.z = std::min(mn.z, p.z);
                mx.x = std::max(mx.x, p.x); mx.y = std::max(mx.y, p.y); mx.z = std::max(mx.z, p.z);
            }
            skinCenter_ = {(mn.x + mx.x) * 0.5f, (mn.y + mx.y) * 0.5f, (mn.z + mx.z) * 0.5f};
            // t=0 蒙皮输出半径（最大顶点到中心距离）：供 viewer 按资产尺度自动取景
            //（Fox.glb 等资产单位远大于 1m，固定缺省距离会把相机放进模型肚子里）。
            skinRadius_ = 0.0f;
            for (const auto& p : skinPos_) {
                const float dx = p.x - skinCenter_.x, dy = p.y - skinCenter_.y,
                            dz = p.z - skinCenter_.z;
                skinRadius_ = std::max(skinRadius_, std::sqrt(dx * dx + dy * dy + dz * dz));
            }
        }
    }

    skinVertices_.resize(vertexCount);
    for (std::size_t i = 0; i < vertexCount; ++i) {
        skinVertices_[i] = { skinBasePos_[i].x, skinBasePos_[i].y, skinBasePos_[i].z,
                             skinBaseNrm_[i].x, skinBaseNrm_[i].y, skinBaseNrm_[i].z,
                             0.0f, 0.0f };
    }
    indexCount_ = static_cast<std::uint32_t>(meshData.indices.size());

    // ---- 3. GPU 资源：VB 走 hud.cpp 同款动态模式（CopyDest + keepInitialState，
    //         每帧 draw 内 writeBuffer 重写）；IB/贴图/采样/布局与 init 同构 ----
    const std::string vbName = std::string(modelFile) + "SkinVB";
    const std::string ibName = std::string(modelFile) + "SkinIB";
    nvrhi::BufferDesc vbDesc;
    vbDesc.byteSize = skinVertices_.size() * sizeof(SceneVertex);
    vbDesc.isVertexBuffer = true;
    vbDesc.debugName = vbName.c_str();
    vbDesc.initialState = nvrhi::ResourceStates::CopyDest;
    vbDesc.keepInitialState = true;    // 每帧命令列表开头自动回到 CopyDest → 可反复 writeBuffer
    vertexBuffer_ = device->createBuffer(vbDesc);
    nvrhi::BufferDesc ibDesc;
    ibDesc.byteSize = meshData.indices.size() * sizeof(std::uint32_t);
    ibDesc.isIndexBuffer = true;
    ibDesc.debugName = ibName.c_str();
    ibDesc.initialState = nvrhi::ResourceStates::CopyDest;
    indexBuffer_ = device->createBuffer(ibDesc);
    if (!vertexBuffer_ || !indexBuffer_) { outError = "createBuffer failed for skin VB/IB"; return false; }

    nvrhi::BufferDesc cbDesc;
    cbDesc.byteSize = sizeof(SceneConstants);
    cbDesc.isConstantBuffer = true;
    cbDesc.isVolatile = true;
    cbDesc.maxVersions = 16;
    cbDesc.debugName = "SceneConstants";
    constants_ = device->createBuffer(cbDesc);
    if (!constants_) { outError = "createBuffer failed for volatile constant buffer"; return false; }

    nvrhi::TextureDesc texDesc;
    texDesc.width = 1;
    texDesc.height = 1;
    texDesc.format = nvrhi::Format::RGBA8_UNORM;
    texDesc.debugName = "SkinWhiteTex";
    texDesc.initialState = nvrhi::ResourceStates::ShaderResource;
    texDesc.keepInitialState = true;
    texture_ = device->createTexture(texDesc);
    if (!texture_) { outError = "createTexture failed for skin white texture"; return false; }

    // pbr-direct：skin 场景的 MR 贴图也是 1x1 dummy（rigged 资产暂不解析 PBR
    // 材质）：roughness=1、metallic=0，psMain 的 pbr 分支绑定面必须齐（§2.7）。
    {
        nvrhi::TextureDesc mrDesc = texDesc;
        mrDesc.debugName = "SkinDummyMR";
        mrTexture_ = device->createTexture(mrDesc);
        if (!mrTexture_) { outError = "createTexture failed for skin dummy MR"; return false; }
        nvrhi::BufferDesc lcDesc;
        lcDesc.byteSize = sizeof(LightConstants);
        lcDesc.isConstantBuffer = true;
        lcDesc.isVolatile = true;
        lcDesc.maxVersions = 16;
        lcDesc.debugName = "LightConstants";
        lightConstants_ = device->createBuffer(lcDesc);
        if (!lightConstants_) { outError = "createBuffer failed for skin light constants"; return false; }
    }

    nvrhi::SamplerDesc samplerDesc;
    samplerDesc.setAllFilters(true).setAllAddressModes(nvrhi::SamplerAddressMode::Wrap);
    sampler_ = device->createSampler(samplerDesc);
    if (!sampler_) { outError = "createSampler failed"; return false; }

    // M-ASG0：toon ramp LUT（skin 同走 psMain，t5 绑定面与 init 同款）。
    if (!ensureToonRampTexture(device, outError)) return false;

    // M-IBL0：skin 同走 psMain（t6/t7 绑定面齐；skin 不接 --env，纹理黑占位）。
    if (!ensureEnvResources(device, outError)) return false;

    nvrhi::BindingLayoutDesc layoutDesc;
    layoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))    // pbr-direct：psMain 引用 t1
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))    // psMain 恒引用 t2（normal）
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))    // occlusion
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(4))    // emissive
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(5))    // M-ASG0：toon ramp LUT
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(6))    // M-IBL0：prefilter（恒绑定面）
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(7))    // M-IBL0：BRDF LUT（恒绑定面）
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(8))    // M-IBL1：irradiance
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(9))    // clearcoat mask
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(10))   // transmission bg
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(11))   // charlie atlas
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(12))   // Babylon MSBRDF LUT（set 绑定面）
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(13))   // 真 TextureCube（set 绑定面）
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(16))   // M-RF5：材质 SSBO
        .addItem(nvrhi::BindingLayoutItem::Sampler(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1));   // b1 LightConstants
    bindingLayout_ = device->createBindingLayout(layoutDesc);
    if (!bindingLayout_) { outError = "createBindingLayout failed"; return false; }

    // M-RF5 第三刀：skin 同走 psMain（materialId=0），建 1 条目 SSBO + bindless
    // 表，避免 g_modelMaterials[0] 索引空缓冲。skin 从不走 mode 5（pbr），
    // 参数值不参与着色；8 张贴图绑现有 1x1 dummy 即可。
    {
        std::vector<nl::core::PrimitiveMesh> skinMesh(1);
        std::vector<nvrhi::TextureHandle> one(1, texture_), oneMr(1, mrTexture_);
        if (!buildModelMaterialTable(device, skinMesh,
                                     one, oneMr, one, one, one, one, one, one,
                                     one, one, one, one, one, outError))  // +irid/iridThick/ccNormal dummy
            return false;
    }

    nvrhi::BindingSetDesc setDesc;
    setDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(0, texture_))
           .addItem(nvrhi::BindingSetItem::Texture_SRV(1, mrTexture_))
           .addItem(nvrhi::BindingSetItem::Texture_SRV(2, texture_))
           .addItem(nvrhi::BindingSetItem::Texture_SRV(3, texture_))
           .addItem(nvrhi::BindingSetItem::Texture_SRV(4, texture_))
           .addItem(nvrhi::BindingSetItem::Texture_SRV(5, toonRampTex_))
           .addItem(nvrhi::BindingSetItem::Texture_SRV(6, envGgxAtlas_))
           .addItem(nvrhi::BindingSetItem::Texture_SRV(13, envGgxCube_))
           .addItem(nvrhi::BindingSetItem::Texture_SRV(7, brdfLut_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(12, babylonBrdfLut_))
           .addItem(nvrhi::BindingSetItem::Texture_SRV(8, envLambertAtlas_))
           .addItem(nvrhi::BindingSetItem::Texture_SRV(9, texture_))
           .addItem(nvrhi::BindingSetItem::Texture_SRV(10, texture_))
           .addItem(nvrhi::BindingSetItem::Texture_SRV(11,
               envCharlieAtlas_ ? envCharlieAtlas_ : texture_))
           .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(16, modelMaterialTable_))  // M-RF5
           .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, lightConstants_));
    bindingSet_ = device->createBindingSet(setDesc, bindingLayout_);
    if (!bindingSet_) { outError = "createBindingSet failed"; return false; }

    // #11：TEXCOORD arraySize=2（uv0@24 / uv1@32）；D3D12 语义名不能以数字结尾。
    nvrhi::VertexAttributeDesc attrs[3] = {
        nvrhi::VertexAttributeDesc().setName("POSITION")
            .setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(0)
            .setBufferIndex(0).setElementStride(sizeof(SceneVertex)),
        nvrhi::VertexAttributeDesc().setName("NORMAL")
            .setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(12)
            .setBufferIndex(0).setElementStride(sizeof(SceneVertex)),
        nvrhi::VertexAttributeDesc().setName("TEXCOORD")
            .setFormat(nvrhi::Format::RG32_FLOAT).setOffset(24).setArraySize(2)
            .setBufferIndex(0).setElementStride(sizeof(SceneVertex)),
    };
    inputLayout_ = device->createInputLayout(attrs, 3, vs_);
    if (!inputLayout_) { outError = "createInputLayout failed for skin"; return false; }

    // IB 一次性上传；VB 不预传（首帧 draw 前的 writeBuffer 就是首份数据）。
    nvrhi::CommandListHandle upload = device->createCommandList();
    upload->open();
    upload->beginTrackingBufferState(indexBuffer_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(indexBuffer_, meshData.indices.data(),
                        meshData.indices.size() * sizeof(std::uint32_t));
    upload->setPermanentBufferState(indexBuffer_, nvrhi::ResourceStates::IndexBuffer);
    const std::uint8_t white[4] = { 255, 255, 255, 255 };
    upload->writeTexture(texture_, 0, 0, white, sizeof(white));
    const std::uint8_t dummyMR[4] = { 0, 255, 0, 255 };   // roughness=1, metallic=0
    upload->writeTexture(mrTexture_, 0, 0, dummyMR, sizeof(dummyMR));
    upload->close();
    device->executeCommandList(upload);

    modelName_ = modelFile;
    triangleCount_ = indexCount_ / 3;
    nl::core::log::infoCh("scene", 
        "skin model ready: ", modelFile,
        " | bones=", skinSkeleton_.boneCount(),
        " clips=", skinClips_.size(),
        " vertices=", vertexCount,
        " | shader=", shaderSuffix);
    return true;
}

// ---------------------------------------------------------------------------
// M-E1b.0：ECS 场景（--scene）。口径见 scene.hpp initScene 注释与 model.slang
// 文件头 M-E1b.0 段（资源布局；多灯 = 方向灯数组，Carrot ModelRenderSystem 蓝本）。
// ---------------------------------------------------------------------------

// .glb 白名单：M-SC7 起实现单源 = nl::scene::validGlbAssetName（AssetName.hpp；
// 本函数为历史语义复制点，收编后删除——viewer 侧收集 SceneObjectDesc 时已按
// 同一 helper 校验，这里兜底拒绝脏数据（不静默）的口径不变）。

// ---- M-E1b.4：阴影 CPU 数学辅助（全部纯 CPU、列主序、D3D 深度 z∈[0,1] 约定，
// 与 nl::core::Matrix4 的口径一致；core 层相机只做轨道透视，这里独立实现
// 正交 lookAt，不改动 core）。双后端共享同一份 CPU 数值（bytes 口径前提）。----

// 列主序矩阵变换点（w=1，不含透视除法——正交下 w 恒 1）。
static void shadowTransformPoint(const float* m, const float p[3], float out[3]) {
    out[0] = m[0] * p[0] + m[4] * p[1] + m[8]  * p[2] + m[12];
    out[1] = m[1] * p[0] + m[5] * p[1] + m[9]  * p[2] + m[13];
    out[2] = m[2] * p[0] + m[6] * p[1] + m[10] * p[2] + m[14];
}

// 列主序 3x3 部分的最大列长（均匀/非均匀缩放下联合球半径的保守放大）。
static float shadowMaxScale(const float* m) {
    float s = 0.0f;
    for (int c = 0; c < 3; ++c) {
        const float dx = m[c * 4 + 0], dy = m[c * 4 + 1], dz = m[c * 4 + 2];
        s = std::max(s, std::sqrt(dx * dx + dy * dy + dz * dz));
    }
    return s;
}



// ============================================================================
// M15.0（S15）：VSM 资源建 + 深度 pass。页空间口径（页池 2048²/页表 256 项/entry
// 编码）见 vsm_common.slangh 头注释（唯一权威），此处对位实现。
// ============================================================================

bool Scene::initScene(nvrhi::IDevice* device, const char* shaderSuffix,
                      const char* vsEntry, const char* psEntry,
                      const SceneObjectDesc* objects, std::uint32_t objectCount,
                      const SceneLightDesc* lights, std::uint32_t lightCount,
                      float ambient, const char* sceneName, std::string& outError) {
    // M-SC7：可重入闸（拍板方案 A）。首次调用 = 释放空集（no-op）；脚本运行期
    // attach/detach 后 viewer 帧边界重跑本函数，先释放上一份 GPU 资源再重建
    //（此前 initScene 不可重入，二次调用会整份泄漏——本行就是防泄漏落点）。
    shutdownEcsScene();
    shaderSuffix_ = shaderSuffix;   // M-P3：供 dbgLines_.ensure 定位 debug_line 字节码
    sceneMode_ = true;
    sceneAmbient_ = ambient;
    sceneLightCount_ = lightCount;
    // M-NL1：CPU 持久副本（POD 拷贝）——Scene::draw 每帧选「最强点光源」投影用
    //（initScene 后 lights 指针由调用方管理，不可跨帧依赖）。
    if (lightCount > 0 && lights)
        sceneLightDescs_.assign(lights, lights + lightCount);
    // 入参兜底校验（viewer 侧已过滤；这里显式拒绝，绝不静默画空场景）。
    if (!objects || objectCount == 0 || (lightCount > 0 && !lights)) {
        outError = "initScene: objects must be non-empty (lights null iff lightCount==0)";
        return false;
    }

    // ---- 1. model.vsscene/pscene 双目标字节码（照 Scene::init 第 1 步）----
    auto shaderPath = [shaderSuffix](const char* artifact) {
        return nl::core::paths::shaderDir() + "/model." + artifact + "." + shaderSuffix;
    };
    std::vector<std::uint8_t> vsBlob, psBlob;
    if (!readFileBytes(shaderPath("vsscene").c_str(), vsBlob) ||
        !readFileBytes(shaderPath("pscene").c_str(), psBlob)) {
        outError = std::string("failed to load ecs scene shaders (") + shaderSuffix +
                   ") from " + nl::core::paths::shaderDir();
        return false;
    }
    nvrhi::ShaderDesc vsDesc;
    vsDesc.setShaderType(nvrhi::ShaderType::Vertex).setEntryName(vsEntry);
    nvrhi::ShaderDesc psDesc;
    psDesc.setShaderType(nvrhi::ShaderType::Pixel).setEntryName(psEntry);
    vsScene_ = device->createShader(vsDesc, vsBlob.data(), vsBlob.size());
    psScene_ = device->createShader(psDesc, psBlob.data(), psBlob.size());
    if (!vsScene_ || !psScene_) { outError = "createShader failed for ecs scene shaders"; return false; }
    // M-EFF1：热更账本登记（scene 主链——PSO 槽位由 ensurePipelines 懒建段重建）。
    hotShaderRegister("model.vsscene", nvrhi::ShaderType::Vertex, vsEntry, vsScene_);
    hotShaderRegister("model.pscene", nvrhi::ShaderType::Pixel, psEntry, psScene_);
    nvrhi::GraphicsPipelineHandle* sceneSlots[] = {std::addressof(pipelineSceneBack_),
                                                   std::addressof(pipelineSceneNone_),
                                                   std::addressof(pipelineSceneWireBack_),
                                                   std::addressof(pipelineSceneWireNone_)};
    for (nvrhi::GraphicsPipelineHandle* p : sceneSlots) {
        hotPsoLink("model.vsscene", *p);
        hotPsoLink("model.pscene", *p);
    }
    // G8 足球：alpha BLEND 专用像素入口（model.psceneblend，psSceneBlend）。
    // 必须存在——blend batch 若回落 psScene_ 会把网面当不透明画（回归绿板）。
    std::vector<std::uint8_t> psbBlob;
    if (!readFileBytes(shaderPath("psceneblend").c_str(), psbBlob)) {
        outError = std::string("failed to load ecs scene blend shader (") + shaderSuffix +
                   ") from " + nl::core::paths::shaderDir() +
                   " (stale shader dir? rebuild/repackage SDK)";
        return false;
    }
    nvrhi::ShaderDesc psbDesc;
    // 入口名复用 psEntry 口径（DX12=psSceneBlend / Vulkan=main——SPIR-V 恒 main，
    // setEntryName 非 main 在 Vulkan 静默失败，M-TOON 已踩过一次）。
    psbDesc.setShaderType(nvrhi::ShaderType::Pixel).setEntryName(psEntry);
    psSceneBlend_ = device->createShader(psbDesc, psbBlob.data(), psbBlob.size());
    if (!psSceneBlend_) { outError = "createShader failed for ecs scene blend shader"; return false; }
    hotShaderRegister("model.psceneblend", nvrhi::ShaderType::Pixel, psEntry, psSceneBlend_);
    hotPsoLink("model.psceneblend", pipelineSceneBlend_);

    // ---- 1b. M-NL2-C：天穹背景 pass 资源（--sky-bg 消费；缺省关 = 路径零变化）。
    // 独立 blob（sky_bg.vsskybg/psskybg）——psScene 冻结 blob 零扰动（M15.1 同款
    // 理由）。CB 144B volatile 每帧全量覆写；单一 BindingSet（b0，§2.7）。
    {
        const auto skyPath = [shaderSuffix](const char* artifact) {
            return nl::core::paths::shaderDir() + "/sky_bg." + artifact + "." + shaderSuffix;
        };
        std::vector<std::uint8_t> skyVsBlob, skyPsBlob;
        if (!readFileBytes(skyPath("vsskybg").c_str(), skyVsBlob) ||
            !readFileBytes(skyPath("psskybg").c_str(), skyPsBlob)) {
            outError = std::string("failed to load sky_bg shaders (") + shaderSuffix +
                       ") from " + nl::core::paths::shaderDir();
            return false;
        }
        // 入口名传 "main"：SPIR-V 恒 main（§721 口径）。VK makeShaderStageCreateInfo
        // 用 entryName 匹配 OpEntryPoint，传函数名 → 驱动层 VK_ERROR_INVALID_SHADER_NV
        // 静默拒建 PSO（DX12 忽略 entryName，所以 DX12 正常 VK 失败——双后端差异根因）。
        nvrhi::ShaderDesc skyVsDesc;
        skyVsDesc.setShaderType(nvrhi::ShaderType::Vertex).setEntryName("main");
        nvrhi::ShaderDesc skyPsDesc;
        skyPsDesc.setShaderType(nvrhi::ShaderType::Pixel).setEntryName("main");
        vsSkyBg_ = device->createShader(skyVsDesc, skyVsBlob.data(), skyVsBlob.size());
        psSkyBg_ = device->createShader(skyPsDesc, skyPsBlob.data(), skyPsBlob.size());
        if (!vsSkyBg_ || !psSkyBg_) { outError = "createShader failed for sky_bg shaders"; return false; }
        hotShaderRegister("sky_bg.vsskybg", nvrhi::ShaderType::Vertex, "main", vsSkyBg_);
        hotShaderRegister("sky_bg.psskybg", nvrhi::ShaderType::Pixel, "main", psSkyBg_);
        hotPsoLink("sky_bg.vsskybg", pipelineSkyBg_);
        hotPsoLink("sky_bg.psskybg", pipelineSkyBg_);

        nvrhi::BufferDesc skyCbDesc;
        skyCbDesc.byteSize = 144;
        skyCbDesc.isConstantBuffer = true;
        skyCbDesc.isVolatile = true;
        skyCbDesc.maxVersions = 16;
        skyCbDesc.debugName = "SkyBgCB";
        skyBgCB_ = device->createBuffer(skyCbDesc);
        if (!skyBgCB_) { outError = "createBuffer failed for SkyBgCB"; return false; }

        nvrhi::BindingLayoutDesc skyLDesc;
        skyLDesc.setVisibility(nvrhi::ShaderType::All)   // 缺省 None 会被 NVRHI 拒绝
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0));
        skyBgLayout_ = device->createBindingLayout(skyLDesc);
        if (!skyBgLayout_) { outError = "createBindingLayout failed for sky bg"; return false; }

        nvrhi::BindingSetDesc skySDesc;
        skySDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, skyBgCB_));
        skyBgSet_ = device->createBindingSet(skySDesc, skyBgLayout_);
        if (!skyBgSet_) { outError = "createBindingSet failed for sky bg"; return false; }
    }

    // ---- 2. meshFile 白名单 + 按文件分组（保持首次出现序，稳定确定）----
    std::vector<std::string> batchFiles;
    std::vector<std::vector<std::uint32_t>> batchObjects;
    for (std::uint32_t i = 0; i < objectCount; ++i) {
        if (!nl::scene::validGlbAssetName(objects[i].meshFile)) {
            outError = std::string("invalid meshFile '") +
                       (objects[i].meshFile ? objects[i].meshFile : "<null>") +
                       "' (expected an ASCII *.glb file name in assets/models/)";
            return false;
        }
        const std::string file(objects[i].meshFile);
        std::size_t b = 0;
        while (b < batchFiles.size() && batchFiles[b] != file) ++b;
        if (b == batchFiles.size()) {
            batchFiles.push_back(file);
            batchObjects.emplace_back();
        }
        batchObjects[b].push_back(i);
    }
    sceneObjectCount_ = objectCount;

    // ---- 3. 每组读 GLB（**全部 primitive 逐个成 batch**，照 Scene::init 第 2 步的
    // 校验与顶点展开）。batch 键 = (meshFile, primitive 序号)：同一 meshFile 的
    // 各 primitive 共享同一组实例变换（三处参考口径一致——Carrot Model.cpp 逐
    // primitive 装进同一大 VB/IB + 每 prim 一个 drawCommand；bevy_gltf loader
    // 逐 primitive 建 Mesh；UE Interchange 逐 primitive 设材质槽。现状只装
    // prim[0] 是三处参考都没有的简化）----
    struct PreparedBatch {
        std::vector<SceneVertex> vertices;
        std::vector<std::uint32_t> indices;
        std::uint32_t texWidth = 0, texHeight = 0;
        std::vector<std::uint8_t> texRGBA;
        float sphere[4] = {0.0f, 0.0f, 0.0f, 0.0f};   // 局部包围球 xyz=center w=radius
        // P9 V2 全 PBR：贴图组（空 = 用共享中性兜底纹理）+ batch 级材质量。
        bool hasMR = false, hasNormalTex = false, hasOcclTex = false, hasEmissiveTex = false;
        std::uint32_t mrWidth = 0, mrHeight = 0;
        std::uint32_t normalWidth = 0, normalHeight = 0;
        std::uint32_t occlWidth = 0, occlHeight = 0;
        std::uint32_t emissiveWidth = 0, emissiveHeight = 0;
        std::vector<std::uint8_t> mrRGBA, normalRGBA, occlRGBA, emissiveRGBA;
        std::uint32_t matFlags = 0;          // hasMR=1 | hasNormal=2 | hasOccl=4 | hasEmissive=8
        float normalScale = 1.0f;
        float emissiveFactor[3] = {0.f, 0.f, 0.f};
        float occlStrength = 1.0f;
        float metallicFactor = 1.0f;         // glTF spec 缺省（mesh_io 已解析）
        float roughnessFactor = 1.0f;
        bool alphaBlend = false;             // glTF alphaMode=="BLEND"（球网）
    };
    std::vector<PreparedBatch> prepared;
    std::vector<std::uint32_t> batchPrimFile;    // batch b ← 文件组号
    for (std::size_t b = 0; b < batchFiles.size(); ++b) {
        const std::string modelPath = std::string(nl::core::paths::assetDir() + "/") + batchFiles[b];
        nl::core::SceneMeshData meshData;
        std::string loadWarning;
        if (!nl::core::loadGltfScene(modelPath.c_str(), meshData, loadWarning)) {
            outError = batchFiles[b] + std::string(": ") + loadWarning; return false;
        }
        if (!loadWarning.empty()) nl::core::log::debugCh("scene", loadWarning);
        if (meshData.meshes.empty()) {
            outError = batchFiles[b] + std::string(" has no mesh primitive"); return false;
        }
        for (std::size_t p = 0; p < meshData.meshes.size(); ++p) {
            const nl::core::PrimitiveMesh& prim = meshData.meshes[p];
            PreparedBatch& pb = prepared.emplace_back();
            batchPrimFile.push_back(static_cast<std::uint32_t>(b));
            pb.alphaBlend = prim.alphaBlend;
            if (prim.hasBaseColor) {
                pb.texWidth = prim.texWidth;
                pb.texHeight = prim.texHeight;
                pb.texRGBA = prim.baseColorRGBA;
            } else {
                // 无贴图 primitive 兜底：baseColorFactor 填 1×1 纯色纹理
                //（Carrot getWhiteMaterial 同思路；本路径贴图是唯一颜色源，
                // direct.slang 的 factor×texture 口径下 texel=factor 等价）。
                pb.texWidth = pb.texHeight = 1;
                const auto enc = [](float f) -> std::uint8_t {
                    return static_cast<std::uint8_t>(
                        std::lround(std::min(1.0f, std::max(0.0f, f)) * 255.0f));
                };
                pb.texRGBA = { enc(prim.baseColorFactor[0]), enc(prim.baseColorFactor[1]),
                               enc(prim.baseColorFactor[2]), enc(prim.baseColorFactor[3]) };
            }
            if (prim.indices.empty()) {
                outError = batchFiles[b] + std::string(" primitive #") +
                           std::to_string(p) + " has no indices"; return false;
            }
            // P9 V2 全 PBR：贴图组 + batch 级材质量（mesh_io 已按 glTF spec
            // 提取；空贴图 = 共享中性兜底纹理，shader 侧 matFlags 分支跳过）。
            pb.mrRGBA = prim.metallicRoughnessRGBA;
            pb.mrWidth = prim.mrWidth;  pb.mrHeight = prim.mrHeight;
            pb.hasMR = prim.hasMR;
            pb.normalRGBA = prim.normalRGBA;
            pb.normalWidth = prim.normalWidth;  pb.normalHeight = prim.normalHeight;
            pb.hasNormalTex = prim.hasNormalTex;
            pb.occlRGBA = prim.occlRGBA;
            pb.occlWidth = prim.occlWidth;  pb.occlHeight = prim.occlHeight;
            pb.hasOcclTex = prim.hasOcclTex;
            pb.emissiveRGBA = prim.emissiveRGBA;
            pb.emissiveWidth = prim.emissiveWidth;  pb.emissiveHeight = prim.emissiveHeight;
            pb.hasEmissiveTex = prim.hasEmissiveTex;
            pb.normalScale = prim.normalScale;
            pb.occlStrength = prim.occlStrength;
            pb.metallicFactor = prim.metallicFactor;
            pb.roughnessFactor = prim.roughnessFactor;
            for (int k = 0; k < 3; ++k) pb.emissiveFactor[k] = prim.emissiveFactor[k];
            pb.matFlags = (pb.hasMR ? 1u : 0u) | (pb.hasNormalTex ? 2u : 0u) |
                          (pb.hasOcclTex ? 4u : 0u) | (pb.hasEmissiveTex ? 8u : 0u);
            pb.vertices.resize(prim.vertices.size());
            for (std::size_t i = 0; i < prim.vertices.size(); ++i) {
                const auto& mv = prim.vertices[i];
                pb.vertices[i] = { mv.pos[0], mv.pos[1], mv.pos[2],
                                   mv.normal[0], mv.normal[1], mv.normal[2],
                                   mv.uv[0], mv.uv[1],
                                   mv.uv1[0], mv.uv1[1] };   // #11
            }
            pb.indices = prim.indices;
            // 局部包围球：中心 = 包围盒中心，半径 = 最远顶点到中心距离
            //（uploadClusterData 算式语义；世界联合球在第 7 步经实例矩阵变换）。
            float mn[3] = { pb.vertices.front().px, pb.vertices.front().py, pb.vertices.front().pz };
            float mx[3] = { mn[0], mn[1], mn[2] };
            for (const SceneVertex& v : pb.vertices) {
                mn[0] = std::min(mn[0], v.px); mn[1] = std::min(mn[1], v.py); mn[2] = std::min(mn[2], v.pz);
                mx[0] = std::max(mx[0], v.px); mx[1] = std::max(mx[1], v.py); mx[2] = std::max(mx[2], v.pz);
            }
            pb.sphere[0] = (mn[0] + mx[0]) * 0.5f;
            pb.sphere[1] = (mn[1] + mx[1]) * 0.5f;
            pb.sphere[2] = (mn[2] + mx[2]) * 0.5f;
            float radius = 0.0f;
            for (const SceneVertex& v : pb.vertices) {
                const float dx = v.px - pb.sphere[0], dy = v.py - pb.sphere[1], dz = v.pz - pb.sphere[2];
                radius = std::max(radius, std::sqrt(dx * dx + dy * dy + dz * dz));
            }
            pb.sphere[3] = radius;
        }
    }
    // M-E1b.5 分组映射按 batch（文件 × primitive）固化：同一文件的各 primitive
    // batch 共享该文件组的全部 objects（实例矩阵逐 batch 复制一份），槽号一一
    // 对应，updateObjects 每帧按同一规则重打包。
    sceneBatchObjects_.clear();
    sceneBatchObjects_.reserve(prepared.size());
    for (std::uint32_t f : batchPrimFile) sceneBatchObjects_.push_back(batchObjects[f]);

    // ---- 4. 建 GPU 资源：volatile CB + 每 batch VB/IB/贴图/采样/布局槽位 ----
    nvrhi::BufferDesc cbDesc;
    cbDesc.byteSize = sizeof(SceneConstants);
    cbDesc.isConstantBuffer = true;
    cbDesc.isVolatile = true;
    cbDesc.maxVersions = 16;
    cbDesc.debugName = "SceneConstants";
    constants_ = device->createBuffer(cbDesc);
    if (!constants_) { outError = "createBuffer failed for volatile constant buffer"; return false; }

    // 槽位与 model.slang 的 register(b0/t0/t1..t4/s0/t5/t6) 一致；t5/t6 经 slangc 的
    // -fvk-t-shift 0 0 在 Vulkan 映射为 binding 5/6，DX12 为 SRV slot 5/6。
    // P9 V2：t1 MR / t2 normal / t3 occl / t4 emissive（psScene 专属调用图，
    // 与 visbuf/cull 图的 t2..t4 StructuredBuffer 各自编译互不见面——t1 先例）。
    nvrhi::BindingLayoutDesc layoutDesc;
    layoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(4))
        .addItem(nvrhi::BindingLayoutItem::Sampler(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1))   // b1 LightConstants（M-E1b.3：cameraPos）
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(5))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(6))
        // M-E1b.4：b2 阴影矩阵 + t7 R32F 阴影图数组——无阴影场景也恒绑定
        //（enabled=0 时 shader 分支不进、输出与 E1b.3 逐字节一致）。
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(2))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(7))
        // M-ASG1 §0：t8 场景链 toon ramp LUT（psScene mode6 消费；mode≠6 不采样
        // 但绑定恒非空——与 t7 同款恒绑定纪律）。
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(8))
        // M-ASG1 §1：t9 逐实例属性表（mode|group；缺省全 0 = 全局行为保形）。
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(9))
        // M-LTC0：b3 矩形面光 CB（volatile 恒绑定，无面光全 0）+ t10 LTC LUT
        //（恒绑定；t7/t8 恒绑定纪律——单 set 布局不随面光有无变化）。
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(3))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(10));
    // M-ASG0（--shadow-hw，仅 dxil 编译树）：比较采样器 s1——SPIR-V 树的
    // pscene 产物不含该符号（CMake 只给 model.pscene 的 DXIL 加 -DNL_TOON_HW_PCF），
    // 布局不能多绑（NVRHI 校验 set 与 layout 逐项一致）。
    if (shaderSuffix_ == "dxil")
        layoutDesc.addItem(nvrhi::BindingLayoutItem::Sampler(1));
    sceneBindingLayout_ = device->createBindingLayout(layoutDesc);
    if (!sceneBindingLayout_) { outError = "createBindingLayout failed for ecs scene"; return false; }

    // M-E1b.3：b1 LightConstants（含 cameraPos）—— psScene 视向量 V 从 b1 取；
    // 复用 pbr-direct 同款 80B cbuffer，每帧由 sceneMode_ 渲染分支写 params.eye。
    {
        nvrhi::BufferDesc lcDesc;
        lcDesc.byteSize = sizeof(LightConstants);
        lcDesc.isConstantBuffer = true;
        lcDesc.isVolatile = true;
        lcDesc.maxVersions = 16;
        lcDesc.debugName = "LightConstants(EcsScene)";
        lightConstants_ = device->createBuffer(lcDesc);
        if (!lightConstants_) { outError = "createBuffer failed for ecs scene LightConstants"; return false; }
    }

    nvrhi::SamplerDesc samplerDesc;
    samplerDesc.setAllFilters(true).setAllAddressModes(nvrhi::SamplerAddressMode::Wrap);
    // M-SC-MIP（缓解包①）：8x 各向异性——城市大贴图掠射角（楼面/地面）min 滤波
    // 各向同性三线性糊成一团；aniso 是 NVRHI 下 trilinear 的超集（全线性已满足前提）。
    samplerDesc.setMaxAnisotropy(8.0f);

    nvrhi::VertexAttributeDesc attrs[3] = {
        nvrhi::VertexAttributeDesc().setName("POSITION")
            .setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(0)
            .setBufferIndex(0).setElementStride(sizeof(SceneVertex)),
        nvrhi::VertexAttributeDesc().setName("NORMAL")
            .setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(12)
            .setBufferIndex(0).setElementStride(sizeof(SceneVertex)),
        nvrhi::VertexAttributeDesc().setName("TEXCOORD")
            .setFormat(nvrhi::Format::RG32_FLOAT).setOffset(24)
            .setBufferIndex(0).setElementStride(sizeof(SceneVertex)),
    };
    sceneInputLayout_ = device->createInputLayout(attrs, 3, vsScene_);
    if (!sceneInputLayout_) { outError = "createInputLayout failed for ecs scene"; return false; }

    // P9 V2：共享中性兜底纹理（1×1）。绑定恒非空、shader 在 matFlags 未置位时
    // 不采样——normal=(0.5,0.5,1,1)（切线空间零偏移）、MR=(1,1,1,1)、
    // occl=(1,1,1,1)、emissive=黑。全场景一份，全 batch 复用。
    // 注意：这里只 createTexture 不写入，写入统一并入下方主 upload 命令列表
    // ——不能为每张纹理单开 executeCommandList（VK 实测退出段错误，
    // 2026-11-13 bisect 定位；§2.8「禁开多余 cmd list」精神同样适用于 init 期）。
    {
        const auto mkNeutral = [&device](const char* name) -> nvrhi::TextureHandle {
            nvrhi::TextureDesc nd;
            nd.width = nd.height = 1;
            nd.format = nvrhi::Format::RGBA8_UNORM;
            nd.debugName = name;
            nd.initialState = nvrhi::ResourceStates::ShaderResource;
            nd.keepInitialState = true;
            return device->createTexture(nd);
        };
        sceneNeutralNormal_ = mkNeutral("SceneNeutralNormal");
        sceneNeutralMR_ = mkNeutral("SceneNeutralMR");
        sceneNeutralOccl_ = mkNeutral("SceneNeutralOccl");
        sceneNeutralEmissive_ = mkNeutral("SceneNeutralEmissive");
        if (!sceneNeutralNormal_ || !sceneNeutralMR_ ||
            !sceneNeutralOccl_ || !sceneNeutralEmissive_) {
            outError = "createTexture failed for scene neutral PBR textures"; return false;
        }
    }

    sceneBatches_.resize(prepared.size());
    for (std::size_t b = 0; b < prepared.size(); ++b) {
        const PreparedBatch& pb = prepared[b];
        SceneMeshBatch& batch = sceneBatches_[b];
        const std::string fileTag = batchFiles[batchPrimFile[b]] +
            "#" + std::to_string(b);
        const std::string vbName = fileTag + "VB";
        const std::string ibName = fileTag + "IB";
        const std::string texName = fileTag + "BaseColor";
        nvrhi::BufferDesc vbDesc;
        vbDesc.byteSize = pb.vertices.size() * sizeof(SceneVertex);
        vbDesc.isVertexBuffer = true;
        vbDesc.debugName = vbName.c_str();
        vbDesc.initialState = nvrhi::ResourceStates::CopyDest;
        batch.vb = device->createBuffer(vbDesc);
        nvrhi::BufferDesc ibDesc;
        ibDesc.byteSize = pb.indices.size() * sizeof(std::uint32_t);
        ibDesc.isIndexBuffer = true;
        ibDesc.debugName = ibName.c_str();
        ibDesc.initialState = nvrhi::ResourceStates::CopyDest;
        batch.ib = device->createBuffer(ibDesc);
        if (!batch.vb || !batch.ib) { outError = "createBuffer failed for ecs scene VB/IB"; return false; }
        batch.indexCount = static_cast<std::uint32_t>(pb.indices.size());

        nvrhi::TextureDesc texDesc;
        texDesc.format = nvrhi::Format::RGBA8_UNORM;
        texDesc.initialState = nvrhi::ResourceStates::ShaderResource;
        texDesc.keepInitialState = true;

        // P9 V2：batch 级材质量固化（updateObjects 重打包实例用）。
        batch.matFlags = pb.matFlags;
        batch.normalScale = pb.normalScale;
        batch.occlStrength = pb.occlStrength;
        batch.metallicFactor = pb.metallicFactor;
        batch.roughnessFactor = pb.roughnessFactor;
        batch.alphaBlend = pb.alphaBlend;
        for (int k = 0; k < 3; ++k) batch.emissiveFactor[k] = pb.emissiveFactor[k];

        // t0 baseColor + t1 MR / t2 normal / t3 occl / t4 emissive：有真贴图建
        // 独立纹理，无则绑共享中性兜底（shader 按 matFlags 分支，零采样零成本）。
        // M-SC-MIP：全链 mip（缺省 mipLevels=1 是城市贴图麻点根因）。1×1 兜底
        // 链长=1 与旧行为逐字节一致。
        texDesc.width = pb.texWidth;
        texDesc.height = pb.texHeight;
        texDesc.setMipLevels(mipChainCount(pb.texWidth, pb.texHeight));
        texDesc.debugName = texName.c_str();
        batch.tex = device->createTexture(texDesc);
        if (!batch.tex) { outError = "createTexture failed for ecs scene base color"; return false; }

        texDesc.width = (pb.hasMR && pb.mrWidth) ? pb.mrWidth : 1;
        texDesc.height = (pb.hasMR && pb.mrHeight) ? pb.mrHeight : 1;
        texDesc.setMipLevels(mipChainCount(texDesc.width, texDesc.height));
        texDesc.debugName = (fileTag + "MR").c_str();
        batch.texMR = pb.hasMR ? device->createTexture(texDesc) : sceneNeutralMR_;
        if (!batch.texMR) { outError = "createTexture failed for ecs scene MR"; return false; }

        texDesc.width = (pb.hasNormalTex && pb.normalWidth) ? pb.normalWidth : 1;
        texDesc.height = (pb.hasNormalTex && pb.normalHeight) ? pb.normalHeight : 1;
        texDesc.setMipLevels(mipChainCount(texDesc.width, texDesc.height));
        texDesc.debugName = (fileTag + "Normal").c_str();
        batch.texNormal = pb.hasNormalTex ? device->createTexture(texDesc) : sceneNeutralNormal_;
        if (!batch.texNormal) { outError = "createTexture failed for ecs scene normal"; return false; }

        texDesc.width = (pb.hasOcclTex && pb.occlWidth) ? pb.occlWidth : 1;
        texDesc.height = (pb.hasOcclTex && pb.occlHeight) ? pb.occlHeight : 1;
        texDesc.setMipLevels(mipChainCount(texDesc.width, texDesc.height));
        texDesc.debugName = (fileTag + "Occl").c_str();
        batch.texOccl = pb.hasOcclTex ? device->createTexture(texDesc) : sceneNeutralOccl_;
        if (!batch.texOccl) { outError = "createTexture failed for ecs scene occlusion"; return false; }

        texDesc.width = (pb.hasEmissiveTex && pb.emissiveWidth) ? pb.emissiveWidth : 1;
        texDesc.height = (pb.hasEmissiveTex && pb.emissiveHeight) ? pb.emissiveHeight : 1;
        texDesc.setMipLevels(mipChainCount(texDesc.width, texDesc.height));
        texDesc.debugName = (fileTag + "Emissive").c_str();
        batch.texEmissive = pb.hasEmissiveTex ? device->createTexture(texDesc) : sceneNeutralEmissive_;
        if (!batch.texEmissive) { outError = "createTexture failed for ecs scene emissive"; return false; }

        batch.sampler = device->createSampler(samplerDesc);
        if (!batch.sampler) { outError = "createSampler failed for ecs scene"; return false; }

        // 每 batch 的 BindingSet 延后到实例/灯缓冲建好之后再创建（见第 5.5 步）：
        // NVRHI 不允许 BindingSet 里绑空句柄，而 t5/t6 要先有实缓冲。
    }

    // ---- 5. 每 batch 实例缓冲 + 全场灯缓冲（StructuredBuffer<float4>）----
    // 实例：每实例 7 个 float4（M-E1b.3 由 5 扩到 7）—— [0..3] 列主序世界矩阵 4 列，
    // [4]=(tint.rgb,0)、[5]=(roughness, metallic, 0, 0)。
    // 灯：1+lightCount*3 个 float4 —— [0]=(lightCount, ambient, 1/ΣI, pointCount)，每灯
    // {dir.xyz, intensity}、{color.rgb, type}、{position.xyz, InvRadius}。
    // M-E1b.1：实例缓冲按 batch 各建一份，SV_InstanceID 就是本 batch 内 0-based
    // 槽号。旧做法把全场实例放一个缓冲、用 startInstanceLocation 划窗口，但 DX12
    // 的 SV_InstanceID 不含 StartInstanceLocation（2-batch 探针：两物体叠成一团）；
    // Vulkan 侧若改用 SRV 子范围又会撞 minStorageBufferOffsetAlignment。故彻底
    // 不依赖 base 语义：单 batch 时与 M-E1b.0 逐字节同构，既有基线无需重拍。
    // batch 内保持 objects 原序（稳定确定）。
    std::vector<std::vector<float>> batchInstanceData(prepared.size());
    for (std::size_t b = 0; b < prepared.size(); ++b) {
        SceneMeshBatch& batch = sceneBatches_[b];
        batch.instanceCount = static_cast<std::uint32_t>(sceneBatchObjects_[b].size());
        std::vector<float>& data = batchInstanceData[b];
        data.assign(static_cast<std::size_t>(batch.instanceCount) * 7u * 4u, 0.0f);
        std::uint32_t slot = 0;
        for (std::uint32_t i : sceneBatchObjects_[b]) {
            const float* w = objects[i].world;   // 列主序 m[col*4+row]
            float* dst = data.data() + static_cast<std::size_t>(slot) * 7 * 4;
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 4; ++r)
                    dst[c * 4 + r] = w[c * 4 + r];
            dst[16] = objects[i].tint[0];
            dst[17] = objects[i].tint[1];
            dst[18] = objects[i].tint[2];
            dst[19] = 0.0f;
            // M-E1b.3：逐实例 PBR 材质。P9 V2：场景 JSON 显式写键（hasPbrOverride）
            // 覆盖优先，否则用 batch 级 GLB 因子做缺省——与 [22..27] 的 GLB 权威
            // 口径对齐（此前固定 1/0 缺省，无 MR 贴图材质的 GLB 因子到不了 shader）。
            dst[20] = objects[i].hasPbrOverride ? objects[i].roughness : batch.roughnessFactor;
            dst[21] = objects[i].hasPbrOverride ? objects[i].metallic : batch.metallicFactor;
            dst[22] = batch.normalScale;
            dst[23] = static_cast<float>(batch.matFlags);
            dst[24] = batch.emissiveFactor[0];
            dst[25] = batch.emissiveFactor[1];
            dst[26] = batch.emissiveFactor[2];
            dst[27] = batch.occlStrength;
            ++slot;
        }
        nvrhi::BufferDesc instDesc;
        instDesc.byteSize = data.size() * sizeof(float);
        instDesc.structStride = 16;              // StructuredBuffer<float4>
        instDesc.canHaveTypedViews = true;
        instDesc.debugName = "SceneInstances";
        instDesc.initialState = nvrhi::ResourceStates::CopyDest;
        batch.instances = device->createBuffer(instDesc);
        if (!batch.instances) { outError = "createBuffer failed for ecs scene instances"; return false; }
        // M-AA1：上一帧实例双缓冲（updateObjects 写前整块 copyBuffer cur→prev，
        // ECS velocity prepass 双帧实例矩阵源）。首帧内容由首帧 copy 填充，
        // hasPrev 旗标（velEcsHasPrev_）守门。
        nvrhi::BufferDesc instPrevDesc = instDesc;
        instPrevDesc.debugName = "SceneInstancesPrev";
        batch.instancesPrev = device->createBuffer(instPrevDesc);
        if (!batch.instancesPrev) { outError = "createBuffer failed for ecs scene instances prev"; return false; }
    }

    // M-E1b.2：每灯 3 个 float4 —— {dir.xyz,I}、{color.rgb,type}、{pos.xyz,InvRadius}。
    // M-ASG1 §2：扩为每灯 4 个 float4（尾接 {group,0,0,0}），头部扩为 2 个
    // float4：[0]=(lightCount, ambient, 1/ΣI_g0(方向灯组0), pointCount)、
    // [1]=(1/ΣI_g1, 0,0,0)。缺省全灯 group=0 → 值不变只挪位置，shader 输出
    // 与旧布局逐字节一致（bytes 保形条款）。
    const std::uint32_t lightFloats = (2u + lightCount * 4u) * 4u;
    std::vector<float> lightData(lightFloats, 0.0f);
    lightData[0] = static_cast<float>(lightCount);
    lightData[1] = ambient;
    // M-E1b.4：方向灯阴影槽位分配——按场景序取前 kMaxShadowLights 盏 shadow=true
    // 的方向灯；超出显式报错（不静默降级）。t6 的 posRng.w 对方向灯复用为
    // shadowSlot+1（0=无阴影；方向灯分支原本不读该字段）。
    std::vector<std::int32_t> lightShadowSlot(lightCount, -1);
    std::uint32_t shadowSlotCount = 0;
    for (std::uint32_t i = 0; i < lightCount; ++i) {
        if (lights[i].type != 0 || !lights[i].shadow) continue;
        if (shadowSlotCount >= Scene::kMaxShadowLights) {
            outError = "initScene: too many shadow-casting directional lights (max 4)";
            return false;
        }
        lightShadowSlot[i] = static_cast<std::int32_t>(shadowSlotCount++);
    }
    shadowCount_ = shadowSlotCount;
    float sumIntensity[2] = {0.0f, 0.0f};   // §2：方向灯 ΣI 按组累计（组 0/1；>1 组入 1）
    std::uint32_t pointCount = 0u;
    for (std::uint32_t i = 0; i < lightCount; ++i) {
        float* d0 = lightData.data() + (2u + i * 4u) * 4u;
        float* d1 = d0 + 4;
        float* d2 = d0 + 8;
        float* d3 = d0 + 12;
        d0[0] = lights[i].dir[0]; d0[1] = lights[i].dir[1]; d0[2] = lights[i].dir[2];
        d0[3] = lights[i].intensity;
        d1[0] = lights[i].color[0]; d1[1] = lights[i].color[1]; d1[2] = lights[i].color[2];
        d1[3] = static_cast<float>(lights[i].type);
        d2[0] = lights[i].position[0]; d2[1] = lights[i].position[1];
        d2[2] = lights[i].position[2];
        // M-E1b.4：方向灯 posRng.w = shadowSlot+1（0=无阴影）；点光保持 InvRadius。
        if (lights[i].type == 0)
            d2[3] = static_cast<float>(lightShadowSlot[i] + 1);
        else
            d2[3] = (lights[i].range > 0.0f) ? (1.0f / lights[i].range) : 0.0f;
        // M-ASG1 §2：光照组标签（组 0=场景 / ≥1=角色；shader 按组取灯）。
        d3[0] = static_cast<float>(lights[i].group < 0 ? 0 : lights[i].group);
        if (lights[i].type == 0) {
            const std::uint32_t g = (lights[i].group > 0) ? 1u : 0u;
            sumIntensity[g] += lights[i].intensity;
        }
        // M-LTC0：矩形面光（type=2）不计入 pointCount（[0].w 语义 = 点光数，
        // 面光 type 判定在 shader 走专属分支，与该 uniform 判据无关）。
        else if (lights[i].type == 1) ++pointCount;
    }
    // [0].z = 组 0 方向灯归一化因子的倒数、[1].x = 组 1——CPU 端算好让 shader
    // 只做乘法（双后端 bytes 口径，见下方原注释）。
    // [0].w = 点光数量，仅作 uniform 分支判据（无点光时走 M-E1b.0 原表达式）。
    lightData[2] = (sumIntensity[0] > 0.0f) ? (1.0f / sumIntensity[0]) : 0.0f;
    lightData[3] = static_cast<float>(pointCount);
    lightData[4] = (sumIntensity[1] > 0.0f) ? (1.0f / sumIntensity[1]) : 0.0f;
    // M-NL2 后续（拍板 B）：头部快照——天气 ambient 昼因子调制每帧重组用。
    sceneLightInvSumI_    = lightData[2];
    // M-LTC0：矩形面光 b3 快照（首个 type=2；无 = 全 0）。状态翻转打一次日志
    // （正向证据锚：场景里有面光 ≠ shader 分支执行，但 CPU 装载必须先自证）。
    {
        const bool hadRect = hasRectLight_;
        hasRectLight_ = packRectLightCB(lights, lightCount, rectCbData_);
        if (hasRectLight_ && !hadRect)
            nl::core::log::infoCh("scene", "ltc: rect light active (center=",
                                  rectCbData_[0], ",", rectCbData_[1], ",", rectCbData_[2],
                                  " | halfW=", rectCbData_[7], " halfH=", rectCbData_[11],
                                  " | intensity=", rectCbData_[3], ")");
    }
    sceneLightInvSumI1_   = lightData[4];
    sceneLightPointCount_ = pointCount;

    // ---- M-E1b.4：场景联合 AABB（世界空间）→ 每阴影灯的正交 lightViewProj ----
    // 逐实例：batch 局部包围球经世界矩阵变换（中心变换 + 半径按最大列长放大），
    // 累积成全场 AABB；灯视锥 = AABB 放大 10% + 0.25 margin，深度范围包住全场。
    // 矩阵 CPU 一次预算、每帧原样写 b2（shader 只消费，双后端同数值）。
    if (shadowCount_ > 0) {
        float mn[3] = { 0.0f, 0.0f, 0.0f }, mx[3] = { 0.0f, 0.0f, 0.0f };
        bool first = true;
        for (std::size_t b = 0; b < sceneBatches_.size(); ++b) {
            const PreparedBatch& pb = prepared[b];
            for (std::uint32_t i : sceneBatchObjects_[b]) {
                const float* w = objects[i].world;
                float c[3], r3[3];
                shadowTransformPoint(w, pb.sphere, c);
                const float r = pb.sphere[3] * shadowMaxScale(w);
                for (int a = 0; a < 3; ++a) {
                    r3[a] = r;
                    if (first) { mn[a] = c[a] - r; mx[a] = c[a] + r; }
                    else { mn[a] = std::min(mn[a], c[a] - r); mx[a] = std::max(mx[a], c[a] + r); }
                }
                first = false;
            }
        }
        const float center[3] = { (mn[0] + mx[0]) * 0.5f, (mn[1] + mx[1]) * 0.5f,
                                  (mn[2] + mx[2]) * 0.5f };
        const float radius = 0.5f * std::sqrt((mx[0] - mn[0]) * (mx[0] - mn[0]) +
                                              (mx[1] - mn[1]) * (mx[1] - mn[1]) +
                                              (mx[2] - mn[2]) * (mx[2] - mn[2]));
        const float half = radius * 1.1f + 0.25f;
        const float dist = radius * 2.5f + 2.0f;
        const float nearZ = std::max(0.05f, dist - radius - 0.5f);
        const float farZ = dist + radius + 0.5f;
        // M-SC-SH：跟眼参数快照（draw 期场景半径 >500m 自动启用跟眼视锥）。
        sceneShadowHalf_ = half;
        sceneShadowDist_ = dist;
        sceneShadowNear_ = nearZ;
        sceneShadowFar_  = farZ;
        float ortho[16];
        shadowOrtho(-half, half, -half, half, nearZ, farZ, ortho);
        for (std::uint32_t i = 0; i < lightCount; ++i) {
            const std::int32_t slot = lightShadowSlot[i];
            if (slot < 0) continue;
            const float* dir = lights[i].dir;   // 光照传播方向（已归一化）
            std::memcpy(sceneShadowDir_[slot], dir, sizeof(sceneShadowDir_[slot]));
            const float eye[3] = { center[0] - dir[0] * dist,
                                   center[1] - dir[1] * dist,
                                   center[2] - dir[2] * dist };
            // 灯方向接近竖直时换上轴，避免 lookAt 退化。
            float up[3] = { 0.0f, 1.0f, 0.0f };
            if (std::abs(dir[1]) > 0.99f) { up[1] = 0.0f; up[2] = 1.0f; }
            float view[16];
            shadowLookAt(eye, center, up, view);
            shadowMul(ortho, view, shadowViewProj_[slot]);
            // 固定 bias：正交 + 场景尺寸 ~个位数单位，0.002~0.005（归一化深度）实测干净。
            // G6.6：足球场景深度跨度 ~400m，1.8m 球员 ≈ 0.004 归一化深度——bias 0.003
            // 会吃掉球员影子，缩到 0.0005（与 shader slopeBias 同步缩，G8 收口再统一）
            shadowBias_[slot] = 0.0005f;
        }
    }

    nvrhi::BufferDesc lightDesc;
    lightDesc.byteSize = lightData.size() * sizeof(float);
    lightDesc.structStride = 16;             // StructuredBuffer<float4>
    lightDesc.canHaveTypedViews = true;
    lightDesc.debugName = "SceneLights";
    lightDesc.initialState = nvrhi::ResourceStates::CopyDest;
    sceneLights_ = device->createBuffer(lightDesc);
    if (!sceneLights_) { outError = "createBuffer failed for ecs scene lights"; return false; }

    // ---- 5.5 M-LTC0：LTC LUT（t10，一次性上传）+ 矩形面光 CB（b3 volatile）----
    // 恒建恒绑（t7/t8 恒绑定纪律）：LUT = 4096 表项 × 3 float4 = 192KB（官方
    // ltc.inc 全量，tools/ltc_gen.py 生成 renderer/src/ltc_lut_data.hpp）；无面光
    // 场景也绑定（SRV 空 costs 一次 192KB 显存，换来单 set 布局不变）。
    {
        nvrhi::BufferDesc lutDesc;
        lutDesc.byteSize = sizeof(kLtcLutRows);
        lutDesc.structStride = 16;               // StructuredBuffer<float4>
        lutDesc.canHaveTypedViews = true;
        lutDesc.debugName = "LtcLut";
        lutDesc.initialState = nvrhi::ResourceStates::CopyDest;
        ltcLutBuf_ = device->createBuffer(lutDesc);
        if (!ltcLutBuf_) { outError = "createBuffer failed for ltc lut"; return false; }
        nvrhi::BufferDesc rlDesc;
        rlDesc.byteSize = sizeof(rectCbData_);   // 64B = 4 float4（dxc dumpbin 已验）
        rlDesc.isConstantBuffer = true;
        rlDesc.isVolatile = true;
        rlDesc.maxVersions = 16;
        rlDesc.debugName = "RectLightConstants";
        rectLightCB_ = device->createBuffer(rlDesc);
        if (!rectLightCB_) { outError = "createBuffer failed for rect light cb"; return false; }
    }

    // ---- 5.6 M-E1b.4：阴影资源（恒建，无阴影场景也绑定空转的 b2/t7——
    // §2.7 单 set 纪律下 layout 与 set 必须对齐；R32F 1024x1024x4 ≈ 16MB，
    // POT 尺寸沿 §2.8 金字塔先例）----
    {
        nvrhi::TextureDesc smDesc;
        smDesc.width = 1024;
        smDesc.height = 1024;
        smDesc.arraySize = Scene::kMaxShadowLights;
        smDesc.format = nvrhi::Format::R32_FLOAT;
        smDesc.dimension = nvrhi::TextureDimension::Texture2DArray;
        smDesc.isRenderTarget = true;
        smDesc.initialState = nvrhi::ResourceStates::ShaderResource;
        smDesc.setClearValue(nvrhi::Color(1.0f));   // 每帧 clear=最远；DX12 要求资源带 clear value（否则 perf 警告计数）
        smDesc.debugName = "ShadowMapArray";
        shadowMap_ = device->createTexture(smDesc);
        if (!shadowMap_) { outError = "createTexture failed for shadow map array"; return false; }
        for (std::uint32_t s = 0; s < Scene::kMaxShadowLights; ++s) {
            nvrhi::FramebufferDesc fbDesc;
            fbDesc.addColorAttachment(shadowMap_,
                nvrhi::TextureSubresourceSet(0, 1, s, 1));
            shadowFb_[s] = device->createFramebuffer(fbDesc);
            if (!shadowFb_[s]) { outError = "createFramebuffer failed for shadow layer"; return false; }
        }
        // shadow pass 的 b0：与 SceneConstants 同 160B 形状（只用 g_mvp = lightViewProj）。
        nvrhi::BufferDesc slcDesc;
        slcDesc.byteSize = sizeof(SceneConstants);
        slcDesc.isConstantBuffer = true;
        slcDesc.isVolatile = true;
        slcDesc.maxVersions = 16;
        slcDesc.debugName = "ShadowLightCB";
        shadowLightCB_ = device->createBuffer(slcDesc);
        if (!shadowLightCB_) { outError = "createBuffer failed for shadow light CB"; return false; }
        // psScene 读的 b2（ShadowConstantsCB 320B）。
        nvrhi::BufferDesc scDesc;
        scDesc.byteSize = sizeof(ShadowConstantsCB);
        scDesc.isConstantBuffer = true;
        scDesc.isVolatile = true;
        scDesc.maxVersions = 16;
        scDesc.debugName = "ShadowConstants";
        shadowConstants_ = device->createBuffer(scDesc);
        if (!shadowConstants_) { outError = "createBuffer failed for shadow constants"; return false; }

        // shadow pass shader（vsShadow/psShadow 双目标产物；两阶段入口名约定同 initScene 第 1 步）。
        std::vector<std::uint8_t> shVsBlob, shPsBlob;
        if (!readFileBytes(shaderPath("vsshadow").c_str(), shVsBlob) ||
            !readFileBytes(shaderPath("psshadow").c_str(), shPsBlob)) {
            outError = std::string("failed to load shadow shaders (") + shaderSuffix +
                       ") from " + nl::core::paths::shaderDir();
            return false;
        }
        // 入口名 "main"：SPIR-V 恒 main；DX12 忽略 setEntryName、直接用 blob 唯一
        // 入口（编译期 -entry vsShadow/psShadow 写入）——§2.4 两阶段规则（M4.1 同款）。
        nvrhi::ShaderDesc shVsDesc;
        shVsDesc.setShaderType(nvrhi::ShaderType::Vertex).setEntryName("main");
        nvrhi::ShaderDesc shPsDesc;
        shPsDesc.setShaderType(nvrhi::ShaderType::Pixel).setEntryName("main");
        vsShadow_ = device->createShader(shVsDesc, shVsBlob.data(), shVsBlob.size());
        psShadow_ = device->createShader(shPsDesc, shPsBlob.data(), shPsBlob.size());
        if (!vsShadow_ || !psShadow_) { outError = "createShader failed for shadow pass"; return false; }
        // M-TOOL2：shadow 链入热更账本 → ensureHotLedger()（initScene 末尾统一登记）。

        nvrhi::VertexAttributeDesc shAttrs[3] = {
            nvrhi::VertexAttributeDesc().setName("POSITION")
                .setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(0)
                .setBufferIndex(0).setElementStride(sizeof(SceneVertex)),
            nvrhi::VertexAttributeDesc().setName("NORMAL")
                .setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(12)
                .setBufferIndex(0).setElementStride(sizeof(SceneVertex)),
            nvrhi::VertexAttributeDesc().setName("TEXCOORD")
                .setFormat(nvrhi::Format::RG32_FLOAT).setOffset(24)
                .setBufferIndex(0).setElementStride(sizeof(SceneVertex)),
        };
        shadowInputLayout_ = device->createInputLayout(shAttrs, 3, vsShadow_);
        if (!shadowInputLayout_) { outError = "createInputLayout failed for shadow pass"; return false; }

        // shadow pass 单一 BindingSet：b0（lightViewProj）+ t5（实例）。
        nvrhi::BindingLayoutDesc shLayoutDesc;
        shLayoutDesc.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(5));
        shadowBindingLayout_ = device->createBindingLayout(shLayoutDesc);
        if (!shadowBindingLayout_) { outError = "createBindingLayout failed for shadow pass"; return false; }

        // shadow 管线：cull=None（abs(NdotL) 双面照亮的几何同样投影）+ 无深度测试。
        // M-TOOL2 懒建化：构建体挪进 ensureShadowPipeline（热更置空后 draw 位点重建）。
        if (!ensureShadowPipeline(device, outError)) return false;
    }

    // ---- M-TOOL2：present/godrays 链入热更账本（登记只需成员槽位地址，
    // 不依赖各链 shader 的实际创建时点：rt/god 族在 initRtPresent/懒建段
    // 才建，probe-only 模式由各自懒建位点兜底使用）。PSO 全为 draw 位点
    // 懒建（blit 3432 / tonemap 3496 / bloom 3556+ / ref 4891 / mirror 5289 /
    // pip 5514 / compare 5072 / god 3687+ / shadow ensureShadowPipeline），
    // 热更置空后下一帧自动重建。
    // 抽成 ensureHotLedger()：normal 模式不走 initScene（验收卡实测），
    // compare 懒建路径同调（幂等，bool 闸防重复）。
    ensureHotLedger();

    // ---- 5.5 每 batch 一个 BindingSet（§2.7 单 set 纪律）----
    // 必须在实例/灯缓冲创建之后：t5/t6 绑空句柄会被 NVRHI 校验直接拒绝。
    // 内容同 layout，t0 换各自贴图，t5/t6 实例/灯缓冲与 b0 常量全场景共享。
    // M-ASG0（--shadow-hw，仅 dxil 树）：比较采样器先建（SPIR-V 树不建不绑，
    // Q2 拍板回落手工 3×3）。
    if (shaderSuffix_ == "dxil") {
        nvrhi::SamplerDesc cmpDesc;
        cmpDesc.setAllFilters(true);   // 双线性比较 = HW PCF 2×2 核（bevy 口径）
        cmpDesc.setReductionType(nvrhi::SamplerReductionType::Comparison);
        shadowCmpSampler_ = device->createSampler(cmpDesc);
        if (!shadowCmpSampler_) { outError = "createSampler failed for shadow comparison"; return false; }
    }

    // M-ASG1 §0：场景链 toon ramp LUT（t8；缺省 = 旧三段复刻纹理，mode6 分支
    // 才消费）。ensureToonRampTexture 幂等（glTF init 已建则复用同一句柄）。
    if (!ensureToonRampTexture(device, outError)) return false;

    // M-ASG1 §1：per-object 逐实例属性表（t9；uint/实例，缺省全 0 = 全局行为）。
    // upload 段统一零写入（单列表纪律）；setObjectAttrs 后续按需覆写。
    {
        std::uint32_t totalInstances = 0;
        for (const SceneMeshBatch& b : sceneBatches_) totalInstances += b.instanceCount;
        nvrhi::BufferDesc oaDesc;
        oaDesc.byteSize = sizeof(std::uint32_t) * static_cast<std::uint64_t>(std::max(totalInstances, 1u));
        oaDesc.structStride = sizeof(std::uint32_t);
        oaDesc.canHaveTypedViews = true;
        oaDesc.debugName = "ObjAttrs";
        oaDesc.initialState = nvrhi::ResourceStates::CopyDest;
        objAttrs_ = device->createBuffer(oaDesc);
        if (!objAttrs_) { outError = "createBuffer failed for ecs obj attrs"; return false; }
        sceneInstanceCapacity_ = std::max(totalInstances, 1u);
    }

    // M-ASG1 §0：ECS 描边壳 shader/layout（管线在 ensurePipelines 按帧缓冲格式建）。
    // 描边色 CB 与 glTF 路径共用 outlineColorCB_（懒建，M-ASG0 同款 16B volatile）。
    {
        if (!outlineColorCB_) {
            nvrhi::BufferDesc ocDesc;
            ocDesc.byteSize = 16;
            ocDesc.isConstantBuffer = true;
            ocDesc.isVolatile = true;
            ocDesc.maxVersions = 16;
            ocDesc.debugName = "OutlineColor";
            outlineColorCB_ = device->createBuffer(ocDesc);
            if (!outlineColorCB_) { outError = "createBuffer failed for outline color"; return false; }
        }
        auto outlinePath = [this](const char* stage) {
            return nl::core::paths::shaderDir() + "/model." + stage + "." + shaderSuffix_;
        };
        std::vector<std::uint8_t> ovs, ops;
        if (!readFileBytes(outlinePath("vsoutlinescene").c_str(), ovs) ||
            !readFileBytes(outlinePath("psoutlinescene").c_str(), ops)) {
            outError = "failed to load model outline-scene shader (" + shaderSuffix_ + ")";
            return false;
        }
        nvrhi::ShaderDesc ovsDesc;
        ovsDesc.setShaderType(nvrhi::ShaderType::Vertex).setEntryName("main");
        nvrhi::ShaderDesc opsDesc;
        opsDesc.setShaderType(nvrhi::ShaderType::Pixel).setEntryName("main");
        vsOutlineScene_ = device->createShader(ovsDesc, ovs.data(), ovs.size());
        psOutlineScene_ = device->createShader(opsDesc, ops.data(), ops.size());
        if (!vsOutlineScene_ || !psOutlineScene_) {
            outError = "createShader failed for ecs outline"; return false;
        }
        hotShaderRegister("model.vsoutlinescene", nvrhi::ShaderType::Vertex, "main", vsOutlineScene_);
        hotShaderRegister("model.psoutlinescene", nvrhi::ShaderType::Pixel, "main", psOutlineScene_);
        hotPsoLink("model.vsoutlinescene", pipelineOutlineScene_);
        hotPsoLink("model.psoutlinescene", pipelineOutlineScene_);
        nvrhi::BindingLayoutDesc oLayout;
        oLayout.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1))   // b1 描边色
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(5));    // 逐实例世界矩阵
        outlineSceneBindingLayout_ = device->createBindingLayout(oLayout);
        if (!outlineSceneBindingLayout_) {
            outError = "createBindingLayout failed for ecs outline"; return false;
        }
    }
    for (std::size_t b = 0; b < sceneBatches_.size(); ++b) {
        SceneMeshBatch& batch = sceneBatches_[b];
        nvrhi::BindingSetDesc setDesc;
        setDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(0, batch.tex))
               // P9 V2 全 PBR：t1 MR / t2 normal / t3 occl / t4 emissive（真贴图
               // 或共享中性兜底，BindingSet 恒非空）。
               .addItem(nvrhi::BindingSetItem::Texture_SRV(1, batch.texMR))
               .addItem(nvrhi::BindingSetItem::Texture_SRV(2, batch.texNormal))
               .addItem(nvrhi::BindingSetItem::Texture_SRV(3, batch.texOccl))
               .addItem(nvrhi::BindingSetItem::Texture_SRV(4, batch.texEmissive))
               .addItem(nvrhi::BindingSetItem::Sampler(0, batch.sampler))
               .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_))
               .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, lightConstants_))   // b1（M-E1b.3：cameraPos）
               .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(5, batch.instances))
               .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(6, sceneLights_))
               // M-E1b.4：b2 阴影矩阵 + t7 阴影图数组（全 batch 共享同一资源）。
               .addItem(nvrhi::BindingSetItem::ConstantBuffer(2, shadowConstants_))
               .addItem(nvrhi::BindingSetItem::Texture_SRV(7, shadowMap_))
               // M-ASG1 §0：t8 场景链 toon ramp LUT（全 batch 共享同一纹理）。
               .addItem(nvrhi::BindingSetItem::Texture_SRV(8, toonRampTex_))
               // M-ASG1 §1：t9 逐实例属性表（全 batch 共享同一缓冲）。
               .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(9, objAttrs_))
               // M-LTC0：b3 矩形面光 CB（volatile 每帧写）+ t10 LTC LUT（静态）。
               .addItem(nvrhi::BindingSetItem::ConstantBuffer(3, rectLightCB_))
               .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(10, ltcLutBuf_));
        // M-ASG0（--shadow-hw）：s1 比较采样器——仅 dxil 树且采样器已建时追加
        //（SPIR-V 产物无该符号，布局亦无该槽，set 不能多绑）。
        if (shadowCmpSampler_)
            setDesc.addItem(nvrhi::BindingSetItem::Sampler(1, shadowCmpSampler_));
        batch.set = device->createBindingSet(setDesc, sceneBindingLayout_);
        if (!batch.set) { outError = "createBindingSet failed for ecs scene batch"; return false; }

        // M-ASG1 §0：描边壳 set（b0 常量 + b1 描边色 + t5 本 batch 实例）。
        nvrhi::BindingSetDesc oSetDesc;
        oSetDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_))
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, outlineColorCB_))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(5, batch.instances));
        batch.outlineSet = device->createBindingSet(oSetDesc, outlineSceneBindingLayout_);
        if (!batch.outlineSet) { outError = "createBindingSet failed for ecs outline"; return false; }

        // shadow pass 的 set：b0 = shadowLightCB_ + t5 实例（同一 batch 缓冲复用）。
        nvrhi::BindingSetDesc shSetDesc;
        shSetDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, shadowLightCB_))
                 .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(5, batch.instances));
        batch.shadowSet = device->createBindingSet(shSetDesc, shadowBindingLayout_);
        if (!batch.shadowSet) { outError = "createBindingSet failed for shadow pass batch"; return false; }
    }

    // ---- 6. 一次性上传：staging → 每 batch VB/IB/贴图 + 实例/灯缓冲 ----
    // 写法照 Scene::init 第 4 步；实例/灯缓冲上传后钉 permanent ShaderResource
    //（只读 SRV，每帧不重写——与 clusterSpheres_ 同款静态路径）。
    nvrhi::CommandListHandle upload = device->createCommandList();
    upload->open();
    // P9 V2：中性兜底纹理写入——与 batch 贴图同一命令列表（禁单纹理单开列表，
    // 见上方注释；VK 退出段错误 bisect 实锤）。
    {
        const std::uint8_t neutralNormal[4] = {128, 128, 255, 255};
        const std::uint8_t neutralOpaque[4] = {255, 255, 255, 255};
        const std::uint8_t neutralBlack[4]  = {0, 0, 0, 255};
        upload->writeTexture(sceneNeutralNormal_, 0, 0, neutralNormal, 4);
        upload->writeTexture(sceneNeutralMR_, 0, 0, neutralOpaque, 4);
        upload->writeTexture(sceneNeutralOccl_, 0, 0, neutralOpaque, 4);
        upload->writeTexture(sceneNeutralEmissive_, 0, 0, neutralBlack, 4);
    }
    for (std::size_t b = 0; b < prepared.size(); ++b) {
        const PreparedBatch& pb = prepared[b];
        SceneMeshBatch& batch = sceneBatches_[b];
        upload->beginTrackingBufferState(batch.vb, nvrhi::ResourceStates::CopyDest);
        upload->writeBuffer(batch.vb, pb.vertices.data(), pb.vertices.size() * sizeof(SceneVertex));
        upload->setPermanentBufferState(batch.vb, nvrhi::ResourceStates::VertexBuffer);
        upload->beginTrackingBufferState(batch.ib, nvrhi::ResourceStates::CopyDest);
        upload->writeBuffer(batch.ib, pb.indices.data(), pb.indices.size() * sizeof(std::uint32_t));
        upload->setPermanentBufferState(batch.ib, nvrhi::ResourceStates::IndexBuffer);
        // M-SC-MIP：整链 CPU 预烤 + 逐级上传。writeTexture 参数序 = (arraySlice,
        // mipLevel)——slice 在前 mip 在后（nvrhi.h:3414 实签名）。baseColor 与
        // emissive 是 sRGB 语义（shader 内 srgbToLinear）走 gamma 正确滤波；
        // MR/normal/occl 是线性数据直接均值。
        {
            const auto chain = buildMipChainRGBA8(pb.texRGBA.data(), pb.texWidth, pb.texHeight, /*srgb=*/true);
            for (std::uint32_t m = 0; m < chain.size(); ++m) {
                const std::uint32_t mw = std::max(1u, pb.texWidth >> m);
                upload->writeTexture(batch.tex, 0, m, chain[m].data(),
                                     static_cast<size_t>(mw) * 4u);
            }
        }
        // P9 V2：真贴图上传（中性兜底纹理已在创建时写好，跳过）。
        if (pb.hasMR) {
            const auto chain = buildMipChainRGBA8(pb.mrRGBA.data(), pb.mrWidth, pb.mrHeight, /*srgb=*/false);
            for (std::uint32_t m = 0; m < chain.size(); ++m) {
                const std::uint32_t mw = std::max(1u, pb.mrWidth >> m);
                upload->writeTexture(batch.texMR, 0, m, chain[m].data(),
                                     static_cast<size_t>(mw) * 4u);
            }
        }
        if (pb.hasNormalTex) {
            const auto chain = buildMipChainRGBA8(pb.normalRGBA.data(), pb.normalWidth, pb.normalHeight, /*srgb=*/false);
            for (std::uint32_t m = 0; m < chain.size(); ++m) {
                const std::uint32_t mw = std::max(1u, pb.normalWidth >> m);
                upload->writeTexture(batch.texNormal, 0, m, chain[m].data(),
                                     static_cast<size_t>(mw) * 4u);
            }
        }
        if (pb.hasOcclTex) {
            const auto chain = buildMipChainRGBA8(pb.occlRGBA.data(), pb.occlWidth, pb.occlHeight, /*srgb=*/false);
            for (std::uint32_t m = 0; m < chain.size(); ++m) {
                const std::uint32_t mw = std::max(1u, pb.occlWidth >> m);
                upload->writeTexture(batch.texOccl, 0, m, chain[m].data(),
                                     static_cast<size_t>(mw) * 4u);
            }
        }
        if (pb.hasEmissiveTex) {
            const auto chain = buildMipChainRGBA8(pb.emissiveRGBA.data(), pb.emissiveWidth, pb.emissiveHeight, /*srgb=*/true);
            for (std::uint32_t m = 0; m < chain.size(); ++m) {
                const std::uint32_t mw = std::max(1u, pb.emissiveWidth >> m);
                upload->writeTexture(batch.texEmissive, 0, m, chain[m].data(),
                                     static_cast<size_t>(mw) * 4u);
            }
        }
        upload->beginTrackingBufferState(batch.instances, nvrhi::ResourceStates::CopyDest);
        upload->writeBuffer(batch.instances, batchInstanceData[b].data(),
                            batchInstanceData[b].size() * sizeof(float));
        // M-E1b.5：instances **不设 permanent**（SRV 冻结会让每帧 writeBuffer 的
        // require(CopyDest) 直接报错——NVRHI 对 permanent buffer 不插 barrier）。
        // 改走 tracking：末态由 instancesInSRV_ 跨列表跟踪（update 末态=CopyDest、
        // draw 末态=SRV，序列完全确定），draw/update 各自在列表 open 后如实声明。
        // 末态初值 = CopyDest（本列表 writeBuffer 无转换直接落盘）。
        instanceTrackSRV_ = false;
    }
    upload->beginTrackingBufferState(sceneLights_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(sceneLights_, lightData.data(), lightData.size() * sizeof(float));
    // M-LTC0：LUT 一次性上传（后续不再写——数据静态，SRV 态由 draw 列表 require）。
    upload->beginTrackingBufferState(ltcLutBuf_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(ltcLutBuf_, kLtcLutRows, sizeof(kLtcLutRows));
    // M-ASG1 §1：objAttrs_ 零初始化（缺省全 0 = 全局行为；setObjectAttrs 后续
    // 经自身 upload 列表覆写）。tracking 模型与灯缓冲同款（不设 permanent）。
    {
        std::vector<std::uint32_t> zeros(sceneInstanceCapacity_, 0u);
        upload->beginTrackingBufferState(objAttrs_, nvrhi::ResourceStates::CopyDest);
        upload->writeBuffer(objAttrs_, zeros.data(), zeros.size() * sizeof(std::uint32_t));
    }
    objAttrsTrackSRV_ = false;   // init 列表末态 = CopyDest（draw 列表声明用）
    // M-NL2 后续（拍板 B）：**不设 permanent**（E1b.5 instances 同款教训：SRV 冻结
    // 会让每帧 ambient 昼因子 copyBuffer 的 require(CopyDest) 直接报错——NVRHI 对
    // permanent buffer 不插 barrier）。改走 tracking：draw 列表 require(SRV) 从
    // tracked 末态自动插 barrier；天气路径在 draw 内显式 CopyDest→copy→SRV。
    // （editor 轨 M-E7 合并注：updateLights 运行时改灯的 writeBuffer
    // require(CopyDest) 由上行 beginTrackingBufferState 初值覆盖，原 permanent
    // SRV|CopyDest 方案被本 tracking 模型 supersedes——permanent 不插 barrier
    // 与天气链 barrier 需求冲突，editor 侧运行时改灯语义不变。）
    upload->close();
    device->executeCommandList(upload);

    // ---- 7. 联合包围球：局部球经各实例世界矩阵变换后取并集 → assetSphere_ ----
    // 球心乘矩阵、半径乘三列最大尺度（非均匀 scale 近似，Carrot/UE 同病）。
    float gmn[3] = { 0.0f, 0.0f, 0.0f }, gmx[3] = { 0.0f, 0.0f, 0.0f };
    bool first = true;
    for (std::size_t b = 0; b < sceneBatches_.size(); ++b) {
        const float* sph = prepared[b].sphere;
        for (std::uint32_t oi : sceneBatchObjects_[b]) {
            const float* w = objects[oi].world;
            // 世界球心 = M * center（列主序列向量变换）。
            const float cx = w[0] * sph[0] + w[4] * sph[1] + w[8]  * sph[2] + w[12];
            const float cy = w[1] * sph[0] + w[5] * sph[1] + w[9]  * sph[2] + w[13];
            const float cz = w[2] * sph[0] + w[6] * sph[1] + w[10] * sph[2] + w[14];
            const float sx = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
            const float sy = std::sqrt(w[4] * w[4] + w[5] * w[5] + w[6] * w[6]);
            const float sz = std::sqrt(w[8] * w[8] + w[9] * w[9] + w[10] * w[10]);
            const float r = sph[3] * std::max(sx, std::max(sy, sz));
            if (first) {
                // 第一个球也要按 ±r 展开包围盒（漏掉会让联合球偏小 → 自动取景过近）。
                gmn[0] = cx - r; gmx[0] = cx + r;
                gmn[1] = cy - r; gmx[1] = cy + r;
                gmn[2] = cz - r; gmx[2] = cz + r;
                first = false;
            } else {
                gmn[0] = std::min(gmn[0], cx - r); gmx[0] = std::max(gmx[0], cx + r);
                gmn[1] = std::min(gmn[1], cy - r); gmx[1] = std::max(gmx[1], cy + r);
                gmn[2] = std::min(gmn[2], cz - r); gmx[2] = std::max(gmx[2], cz + r);
            }
        }
    }
    assetSphere_[0] = (gmn[0] + gmx[0]) * 0.5f;
    assetSphere_[1] = (gmn[1] + gmx[1]) * 0.5f;
    assetSphere_[2] = (gmn[2] + gmx[2]) * 0.5f;
    {
        float radius = 0.0f;
        for (std::size_t b = 0; b < sceneBatches_.size(); ++b) {
            const float* sph = prepared[b].sphere;
            for (std::uint32_t oi : sceneBatchObjects_[b]) {
                const float* w = objects[oi].world;
                const float cx = w[0] * sph[0] + w[4] * sph[1] + w[8]  * sph[2] + w[12];
                const float cy = w[1] * sph[0] + w[5] * sph[1] + w[9]  * sph[2] + w[13];
                const float cz = w[2] * sph[0] + w[6] * sph[1] + w[10] * sph[2] + w[14];
                const float sx = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
                const float sy = std::sqrt(w[4] * w[4] + w[5] * w[5] + w[6] * w[6]);
                const float sz = std::sqrt(w[8] * w[8] + w[9] * w[9] + w[10] * w[10]);
                const float r = sph[3] * std::max(sx, std::max(sy, sz));
                const float dx = cx - assetSphere_[0], dy = cy - assetSphere_[1], dz = cz - assetSphere_[2];
                radius = std::max(radius, std::sqrt(dx * dx + dy * dy + dz * dz) + r);
            }
        }
        assetSphere_[3] = radius;
    }

    // ---- M-CITY-LIT：城市 BLAS/TLAS（探针 GI 地基；失败 skip 不拦路）----
    // 必须在 initScene 本函数内（prepared 还活着；sceneBatchObjects_ 已填好）。
    {
        std::vector<CityBlasInput> blasInputs;
        blasInputs.reserve(prepared.size());
        for (const PreparedBatch& pb : prepared) {
            blasInputs.push_back({pb.vertices.data(),
                                  static_cast<std::uint32_t>(pb.vertices.size()),
                                  pb.indices.data(),
                                  static_cast<std::uint32_t>(pb.indices.size())});
        }
        std::string cityErr;
        if (!initCityBlas(device, blasInputs, cityErr)) {
            outError = "initCityBlas: " + cityErr;
            return false;
        }
        if (!initCityTlas(device, objects, objectCount, cityErr)) {
            outError = "initCityTlas: " + cityErr;
            return false;
        }
    }

    // ---- 8. 计数与名字回带（backend → DeviceInfo → viewer HUD/日志）----
    modelName_ = sceneName;
    sceneInstanceCount_ = objectCount;
    triangleCount_ = 0;
    std::uint32_t normalBatches = 0;
    for (const SceneMeshBatch& b : sceneBatches_) {
        triangleCount_ += b.indexCount / 3;
        if (b.matFlags & 2u) ++normalBatches;   // bit2 = hasNormalTex（G6.5 诊断）
    }

    nl::core::log::infoCh("scene", "ecs scene ready: ", sceneName,
                        " | objects=", objectCount, " lights=", lightCount,
                        " ambient=", ambient,
                        " shadowLights=", shadowCount_,
                        " | batches=", sceneBatches_.size(),
                        " normalBatches=", normalBatches,
                        " | triangles=", triangleCount_,
                        " | shader=", shaderSuffix);
    return true;
}
} // namespace nl::renderer::detail
