// ============================================================================
// scene_gi.cpp — M-RF0（REFACTOR-PLAN，2026-12-01）：从 scene.cpp 按子系统拆
// 出。内容 = GI 域——probe（布点/trace/gather/compose）、城市 GI 四连、S12
// filter 三层、世界缓存/ReSTir、irradiance dump、SSR 全链、GTAO、froxel 体积
// 雾、水体/resolve 常量与布局。纯机械搬移，零行为变化；类不拆（成员声明仍
// 在 scene.hpp）。
#include "scene.hpp"
#include "backend.hpp"       // readFileBytes（两后端共用的字节码读取）
#include "scene_internal.hpp" // M-RF0：跨 TU 共用 helper

#include "nl/core/log.hpp"
#include "nl/core/paths.hpp"
#include "nl/core/env_hdr.hpp"

#include <fstream>
#include <sstream>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace nl::renderer::detail {
void Scene::pollCacheEvidence(nvrhi::IDevice* device) {
    if (!wcEvidenceCopied_ || wcEvidenceLogged_) return;
    if (cacheFrame_ < wcEvidenceCopyFrame_ + 2) return;   // 两帧延迟窗口未满
    const void* cp = device->mapBuffer(wcCountRB_, nvrhi::CpuAccessMode::Read);
    if (!cp) return;                                      // GPU 未完成，下帧再试
    std::uint32_t activeCount = 0;
    std::memcpy(&activeCount, cp, sizeof(activeCount));
    device->unmapBuffer(wcCountRB_);
    float lumMax = 0.0f;
    if (const void* lp = device->mapBuffer(wcLumDeltaRB_, nvrhi::CpuAccessMode::Read)) {
        const float* f = static_cast<const float*>(lp);
        for (std::uint32_t i = 0; i < kWcCapacity; ++i) {
            const float a = std::fabs(f[i]);
            if (a > lumMax) lumMax = a;
        }
        device->unmapBuffer(wcLumDeltaRB_);
    }
    wcEvidenceLogged_ = true;
    if (activeCount == 0)
        nl::core::log::deviceError("cache",
            "M-GIV2a evidence: activeCount==0 (compact chain did not run)");
    else if (lumMax <= 0.0f)
        nl::core::log::deviceError("cache",
            "M-GIV2a evidence: lumDeltaMax==0 (adaptive blend branch did not write)");
    else
        nl::core::log::infoCh("scene", "cache: M-GIV2a chain evidence activeCount=",
                              activeCount, " lumDeltaMax=", lumMax,
                              " (copyFrame=", wcEvidenceCopyFrame_, ")");
}

// M14C1 诊断：place atlas 全 4 级 staging 回读轮询（--probe-place-readback）。
// 同 pollTlasProbe 两帧延迟窗口；slot = parity（copy 帧 N parity p → 轮询帧
// N+2 parity p 读回帧 N 数据）。每次成功 map 覆写落盘：uint32 levels(4) 头 +
// 每级 [w h + h 行 RGBA32_FLOAT（rowPitch 对齐行）]。仅供离线对拍脚本消费。
void Scene::pollPlaceReadback(nvrhi::IDevice* device) {
    if (placeReadbackPath_.empty() || !placeReadbackStaging_[0][0] ||
        placeReadbackSubmitted_ < 2 || !probeAtlas_[0][0])
        return;
    const std::uint32_t ready = placeReadbackSubmitted_ - 2;
    const std::uint32_t slot = ready & 1u;
    // 逐帧落盘（不覆写）：文件名带帧号，供跨 run 同帧对照与分叉帧序列分析。
    const std::string frameTag = ".f" + std::to_string(ready);
    std::ofstream f(placeReadbackPath_ + frameTag, std::ios::binary);
    if (!f) return;
    const std::uint32_t nLevels = 4;
    f.write(reinterpret_cast<const char*>(&nLevels), sizeof(nLevels));
    for (std::uint32_t level = 0; level < 4; ++level) {
        size_t rowPitch = 0;
        void* p = device->mapStagingTexture(placeReadbackStaging_[slot][level],
                                            nvrhi::TextureSlice(),
                                            nvrhi::CpuAccessMode::Read, &rowPitch);
        if (!p) return;
        const nvrhi::TextureDesc ad = probeAtlas_[0][level]->getDesc();
        f.write(reinterpret_cast<const char*>(&ad.width), sizeof(ad.width));
        f.write(reinterpret_cast<const char*>(&ad.height), sizeof(ad.height));
        for (std::uint32_t y = 0; y < ad.height; ++y) {
            const auto* row = reinterpret_cast<const std::uint8_t*>(p) + y * rowPitch;
            f.write(reinterpret_cast<const char*>(row),
                    static_cast<std::streamsize>(ad.width) * 16);
        }
        device->unmapStagingTexture(placeReadbackStaging_[slot][level]);
    }
    // gatherLinear_ 段：RGBA16F 全屏，落 <path>.gather（uint32 w/h + w*h×4 half）。
    if (gatherReadbackStaging_[0] && gatherReadbackSubmitted_ >= 2) {
        const std::uint32_t gReady = gatherReadbackSubmitted_ - 2;
        const std::uint32_t gSlot = gReady & 1u;
        size_t gPitch = 0;
        void* gp = device->mapStagingTexture(gatherReadbackStaging_[gSlot],
                                             nvrhi::TextureSlice(),
                                             nvrhi::CpuAccessMode::Read, &gPitch);
        if (gp) {
            const nvrhi::TextureDesc gd = gatherLinear_->getDesc();
            std::ofstream gf(placeReadbackPath_ + frameTag + ".gather", std::ios::binary);
            if (gf) {
                const std::uint32_t dims[2] = { gd.width, gd.height };
                gf.write(reinterpret_cast<const char*>(dims), sizeof(dims));
                for (std::uint32_t y = 0; y < gd.height; ++y) {
                    const auto* row = reinterpret_cast<const std::uint8_t*>(gp) + y * gPitch;
                    gf.write(reinterpret_cast<const char*>(row),
                             static_cast<std::streamsize>(gd.width) * 8);
                }
            }
            device->unmapStagingTexture(gatherReadbackStaging_[gSlot]);
        }
    }
    // hdrSceneColor_ 段：RGBA16F 全屏，落 <path>.hdr。
    if (hdrReadbackStaging_[0] && hdrReadbackSubmitted_ >= 2) {
        const std::uint32_t hReady = hdrReadbackSubmitted_ - 2;
        const std::uint32_t hSlot = hReady & 1u;
        size_t hPitch = 0;
        void* hp = device->mapStagingTexture(hdrReadbackStaging_[hSlot],
                                             nvrhi::TextureSlice(),
                                             nvrhi::CpuAccessMode::Read, &hPitch);
        if (hp) {
            const nvrhi::TextureDesc hd = hdrSceneColor_->getDesc();
            std::ofstream hf(placeReadbackPath_ + frameTag + ".hdr", std::ios::binary);
            if (hf) {
                const std::uint32_t dims[2] = { hd.width, hd.height };
                hf.write(reinterpret_cast<const char*>(dims), sizeof(dims));
                for (std::uint32_t y = 0; y < hd.height; ++y) {
                    const auto* row = reinterpret_cast<const std::uint8_t*>(hp) + y * hPitch;
                    hf.write(reinterpret_cast<const char*>(row),
                             static_cast<std::streamsize>(hd.width) * 8);
                }
            }
            device->unmapStagingTexture(hdrReadbackStaging_[hSlot]);
        }
    }
    // irradAtlas_ 段：RGBA16F × 4 级，落 <path>.f{n}.irrad（levels 头同 place 格式）。
    if (irradReadbackStaging_[0][0] && irradReadbackSubmitted_ >= 2) {
        const std::uint32_t iReady = irradReadbackSubmitted_ - 2;
        const std::uint32_t iSlot = iReady & 1u;
        const std::string iTag = ".f" + std::to_string(iReady) + ".irrad";
        std::ofstream inf(placeReadbackPath_ + iTag, std::ios::binary);
        if (inf) {
            const std::uint32_t nLevels = 4;
            inf.write(reinterpret_cast<const char*>(&nLevels), sizeof(nLevels));
            for (std::uint32_t level = 0; level < 4; ++level) {
                size_t iP = 0;
                void* ip = device->mapStagingTexture(irradReadbackStaging_[iSlot][level],
                                                     nvrhi::TextureSlice(),
                                                     nvrhi::CpuAccessMode::Read, &iP);
                if (!ip) return;
                const nvrhi::TextureDesc ad = irradAtlas_[level]->getDesc();
                inf.write(reinterpret_cast<const char*>(&ad.width), sizeof(ad.width));
                inf.write(reinterpret_cast<const char*>(&ad.height), sizeof(ad.height));
                for (std::uint32_t y = 0; y < ad.height; ++y) {
                    const auto* row = reinterpret_cast<const std::uint8_t*>(ip) + y * iP;
                    inf.write(reinterpret_cast<const char*>(row),
                              static_cast<std::streamsize>(ad.width) * 8);
                }
                device->unmapStagingTexture(irradReadbackStaging_[iSlot][level]);
            }
        }
    }
    // probeDepth_ 段：D32 单通道 float，落 <path>.f{n}.depth（uint32 w/h + w*h float）。
    if (depthReadbackStaging_[0] && depthReadbackSubmitted_ >= 2) {
        const std::uint32_t dReady = depthReadbackSubmitted_ - 2;
        const std::uint32_t dSlot = dReady & 1u;
        size_t dP = 0;
        void* dp = device->mapStagingTexture(depthReadbackStaging_[dSlot],
                                             nvrhi::TextureSlice(),
                                             nvrhi::CpuAccessMode::Read, &dP);
        if (dp) {
            const nvrhi::TextureDesc dd = probeDepth_->getDesc();
            std::ofstream df(placeReadbackPath_ + ".f" + std::to_string(dReady) + ".depth",
                             std::ios::binary);
            if (df) {
                const std::uint32_t dims[2] = { dd.width, dd.height };
                df.write(reinterpret_cast<const char*>(dims), sizeof(dims));
                for (std::uint32_t y = 0; y < dd.height; ++y) {
                    const auto* row = reinterpret_cast<const std::uint8_t*>(dp) + y * dP;
                    df.write(reinterpret_cast<const char*>(row),
                             static_cast<std::streamsize>(dd.width) * 4);
                }
            }
            device->unmapStagingTexture(depthReadbackStaging_[dSlot]);
        }
    }
}
bool Scene::initProbe(nvrhi::IDevice* device, const char* shaderSuffix,
                      const char* vsEntry, const char* psEntry,
                      const char* nmeshFile, std::string& outError) {
    if (!initVisbuf(device, shaderSuffix, vsEntry, psEntry, nmeshFile,
                    /*pulling=*/true, outError)) return false;
    probe_ = true;
    probeDevice_ = device;
    shaderSuffix_ = shaderSuffix;   // M-P3：dbgLines_.ensure 定位字节码（同 initRt）

    auto probePath = [shaderSuffix](const char* artifact) {
        return nl::core::paths::shaderDir() + "/" + artifact + "." + shaderSuffix;
    };
    auto loadShader = [&](const char* artifact, nvrhi::ShaderType type,
                          nvrhi::ShaderHandle& out) -> bool {
        std::vector<std::uint8_t> blob;
        if (!readFileBytes(probePath(artifact).c_str(), blob)) {
            outError = std::string("failed to load shader ") + artifact +
                       " (" + shaderSuffix + ") from " + nl::core::paths::shaderDir();
            return false;
        }
        nvrhi::ShaderDesc desc;
        // 入口名 "main"：SPIR-V 恒 main；DX12 忽略 setEntryName（§2.4 两阶段规则）。
        desc.setShaderType(type).setEntryName("main");
        out = device->createShader(desc, blob.data(), blob.size());
        if (!out) outError = std::string("createShader failed for ") + artifact;
        return out != nullptr;
    };
    if (!loadShader("velocity.vsvelocity", nvrhi::ShaderType::Vertex, vsVelocity_) ||
        !loadShader("velocity.psvelocity", nvrhi::ShaderType::Pixel, psVelocity_) ||
        !loadShader("probe.csplace", nvrhi::ShaderType::Compute, csPlace_) ||
        !loadShader("probe_trace.cstrace", nvrhi::ShaderType::Compute, csTrace_) ||
        !loadShader("probe_gather.csgather", nvrhi::ShaderType::Compute, csGather_) ||
        !loadShader("probe_gather.csgathercompose", nvrhi::ShaderType::Compute, csGatherCompose_) ||
        // S12 M12.0：filter_temporal 单入口（仅 filter 态 dispatch；加载本身零画面影响）。
        !loadShader("filter_temporal.csfiltertemporal", nvrhi::ShaderType::Compute, csFilterTemporal_) ||
        // S12 M12.1：filter_spatial 单 compute 入口（Q12-C A，仅 filter 态 dispatch）。
        !loadShader("filter_spatial.csfilterspatial", nvrhi::ShaderType::Compute, csFilterSpatial_) ||
        // GIV2b（判定 1=A）：csFilterSyncHistory——history 并轨 + lumDelta 自适应
        //（仅 filterSync 开时 dispatch；加载本身零画面影响）。
        !loadShader("filter_spatial.csfiltersynchistory", nvrhi::ShaderType::Compute, csFilterSyncHistory_) ||
        !loadShader("probe_viz.vsprobedots", nvrhi::ShaderType::Vertex, vsProbeDots_) ||
        !loadShader("probe_viz.psprobedots", nvrhi::ShaderType::Pixel, psProbeDots_))
        return false;
    // M14C1（S14-C）：自适应 Mark/Spawn 两入口（Q-C1A/C2A 拍板）——只在
    // probe-adaptive 模式加载。2026-11-14 Vulkan teardown 崩溃根修（5/5
    // C0000005，dmp = ComputePipeline destroy → nvoglv64 INVALID_POINTER_READ；
    // vsm 同源 exe 无 M14C1 干净退出实锤 M14C1 新资源为根因）：非 adaptive
    // 模式（probe/filter/restir）不再创建任何 Mark/Spawn 资源。
    if (probeAdaptiveMode_ &&
        (!loadShader("probe.csadaptivemark", nvrhi::ShaderType::Compute, csAdaptiveMark_) ||
         !loadShader("probe.csadaptivespawn", nvrhi::ShaderType::Compute, csAdaptiveSpawn_) ||
         !loadShader("probe.csadaptiveskyfixup", nvrhi::ShaderType::Compute, csAdaptiveSkyFixup_)))
        return false;

    // probeCB_（192B volatile）：布点 + viz 两管线共用一份 CB（全字段每帧覆写，
    // 批内差异字段必须进写入面——§2.15 纪律）。M10.1 扩 176→192B（g_vizExtra）。
    nvrhi::BufferDesc cbDesc;
    cbDesc.byteSize = 192;
    cbDesc.isConstantBuffer = true;
    cbDesc.isVolatile = true;
    cbDesc.maxVersions = 16;
    cbDesc.debugName = "ProbeConstants";
    probeCB_ = device->createBuffer(cbDesc);
    if (!probeCB_) { outError = "createBuffer failed for probe constants"; return false; }

    // velocityCB_（144B volatile）：velocity.slang 专用布局
    //（[0..15] cur viewProj / [16..31] prev viewProj / [32..35] 尺寸）。
    nvrhi::BufferDesc vcbDesc;
    vcbDesc.byteSize = 144;
    vcbDesc.isConstantBuffer = true;
    vcbDesc.isVolatile = true;
    vcbDesc.maxVersions = 16;
    vcbDesc.debugName = "VelocityConstants";
    velocityCB_ = device->createBuffer(vcbDesc);
    if (!velocityCB_) { outError = "createBuffer failed for velocity constants"; return false; }

    // traceCB_（80B volatile，M10.1 64B → M11.2 80B）：probe_trace.slang 布局
    //（[0..3] 灯向 / [4..7] 灯色·强度 / [8..11] 命中 albedo·ambient /
    //  [12..15] 参数 / [16..19] 查缓存开关 + DIAG + S12 Q12-E 抖动开关/帧号）。
    //  S12 Q12-E 复用 [18]/[19] 保留分量，**CB 尺寸仍 80B 不变**。
    //  ⚠️ SSC §2.21：扩 CB 前以 dxc -dumpbin 反汇编的 cbuffer Size 为准。
    //  M-WEA1（Q-WE5 实验版）：80B → 112B（+2×float4 天穹 zenith/horizon，
    //  CPU 填 M10.1 同值；改 .slang 后删两棵 exe 强制重链）。
    //  M-WEA2（Q-W2-2=C1）：112B → 128B（+1×float4 高度雾：density/height/zw 预留）。
    //  M-GIV2a：128B → 144B（+1×float4 g_traceGiv2：x = 终止门总开关，yzw 预留）。
    nvrhi::BufferDesc tcbDesc;
    tcbDesc.byteSize = 144;
    tcbDesc.isConstantBuffer = true;
    tcbDesc.isVolatile = true;
    tcbDesc.maxVersions = 16;
    tcbDesc.debugName = "TraceConstants";
    traceCB_ = device->createBuffer(tcbDesc);
    if (!traceCB_) { outError = "createBuffer failed for trace constants"; return false; }

    // gatherCB_（144B volatile，M10.2 112B → M-WEA1 +2×float4 天穹）：probe_gather.slang 布局
    //（[0..15] invViewProj float4x4 / [16..19] eye / [20..23] params / [24..27] mat·MIN）。
    nvrhi::BufferDesc gcbDesc;
    gcbDesc.byteSize = 192;   // M10.2：112→128B（+g_gLevels）；M-WEA1：128→160B（+天穹 2×float4）；M-WEA2：160→176B（+雾 1×float4）；M14C1 merge 后：176→192B（+g_gAdaptive 1×float4，槽位 [44..47]，天气 [32..43] 在前）
    gcbDesc.isConstantBuffer = true;
    gcbDesc.isVolatile = true;
    gcbDesc.maxVersions = 16;
    gcbDesc.debugName = "GatherConstants";
    gatherCB_ = device->createBuffer(gcbDesc);
    if (!gatherCB_) { outError = "createBuffer failed for gather constants"; return false; }

    // S12 M12.0：FilterConstants 声明 2×float4 = 32B。按 SSC §2.21（M11.0 实锤）
    // 分配小于 shader 声明会让读越界得 0 → 全线程静默早退且不报错；这里**过量
    // 分配 64B**并每帧全量覆写 16 float，避免依赖反汇编 Size 的脆弱耦合。
    nvrhi::BufferDesc fcbDesc;
    fcbDesc.byteSize = 64;
    fcbDesc.isConstantBuffer = true;
    fcbDesc.isVolatile = true;
    fcbDesc.maxVersions = 16;
    fcbDesc.debugName = "FilterConstants";
    filterCB_ = device->createBuffer(fcbDesc);
    if (!filterCB_) { outError = "createBuffer failed for filter constants"; return false; }

    // ---- velocity prepass 布局：b0 + t1..t4（pulling 几何池，visbuf.slang 同槽）。
    nvrhi::BindingLayoutDesc vDesc;
    vDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(4));
    velocityLayout_ = device->createBindingLayout(vDesc);
    if (!velocityLayout_) { outError = "createBindingLayout failed for velocity prepass"; return false; }

    // ---- csPlace 布局：b0 + t0 depth SRV + t1 velocity SRV + u0..u4 UAV。
    nvrhi::BindingLayoutDesc pDesc;
    pDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(1))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(2))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(3))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(4));
    placeLayout_ = device->createBindingLayout(pDesc);
    if (!placeLayout_) { outError = "createBindingLayout failed for probe place"; return false; }

    // ---- M14C1：csAdaptiveMark/csAdaptiveSpawn 布局（拆两套，见 scene.hpp
    // 成员段注释：同一 mask buffer 双状态同 set = nvrhi 状态固化 → Mark UAV
    // 写丢失）。Mark：b0 + t0 probeDepth + t2..t5 place atlas SRV（读候选
    // corner）+ u5 mask UAV。Spawn：b0 + t0 + t6 mask SRV + u0..u3 atlas UAV。
    // layout 项多于各 PSO 反射无害（root sig 反射铁律：漏了才建不了 PSO）。
    // 只在 probe-adaptive 模式创建（2026-11-14 teardown 根修，见 shader 加载处）。
    if (probeAdaptiveMode_) {
    nvrhi::BindingLayoutDesc amDesc;
    amDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(4))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(5))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(5));
    adaptiveMarkLayout_ = device->createBindingLayout(amDesc);
    if (!adaptiveMarkLayout_) { outError = "createBindingLayout failed for probe adaptive mark"; return false; }
    nvrhi::BindingLayoutDesc asLDesc;
    asLDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(6))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(1))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(2))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(3));
    adaptiveSpawnLayout_ = device->createBindingLayout(asLDesc);
    if (!adaptiveSpawnLayout_) { outError = "createBindingLayout failed for probe adaptive spawn"; return false; }

    // ---- M14C3：csAdaptiveSkyFixup 布局。b0（probeCB_ 复用）+ t7..t10 irrad
    // SRV + u0..u3 place atlas UAV（写 spawn 槽 probe.w）。槽位号与 probe.slang
    // register 声明一一对应（t7..t10 只被 fixup 入口引用，其余入口 slang 消除）。
    nvrhi::BindingLayoutDesc sfLDesc;
    sfLDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0));
    for (std::uint32_t s = 7; s < 11; ++s)
        sfLDesc.addItem(nvrhi::BindingLayoutItem::Texture_SRV(s));
    for (std::uint32_t s = 0; s < 4; ++s)
        sfLDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(s));
    adaptiveSkyFixupLayout_ = device->createBindingLayout(sfLDesc);
    if (!adaptiveSkyFixupLayout_) { outError = "createBindingLayout failed for probe adaptive sky fixup"; return false; }

    // ---- M14C1：自适应 mask buffer（512 uint 过量分配：res_eff ≤ 16 时
    // Σ res_l² = 256+64+16+4 = 340 ≤ 512）。CopyDest 起点与 keepInitialState =
    // wc 表同款纪律：每帧 writeBuffer 清零（Mark 是 InterlockedMin 最小 idx 收敛语义），
    // Mark require UAV 自动晋升、Spawn require SRV 自动转换、下帧回到 CopyDest。
    {
        nvrhi::BufferDesc mDesc;
        mDesc.byteSize = 512 * 4;
        mDesc.structStride = 4;
        mDesc.canHaveUAVs = true;
        mDesc.initialState = nvrhi::ResourceStates::CopyDest;
        mDesc.keepInitialState = true;
        mDesc.debugName = "ProbeAdaptiveMask";
        adaptiveMask_ = device->createBuffer(mDesc);
        if (!adaptiveMask_) { outError = "createBuffer failed for probe adaptive mask"; return false; }
    }
    } // probeAdaptiveMode_ guard（layout+mask buffer）

    // ---- dots 布局：b0 + t0..t4 SRV + t5..t8 irradiance SRV（M10.1）。
    nvrhi::BindingLayoutDesc dDesc;
    dDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(4))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(5))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(6))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(7))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(8))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(9));
    dotsLayout_ = device->createBindingLayout(dDesc);
    if (!dotsLayout_) { outError = "createBindingLayout failed for probe dots"; return false; }

    // ---- csTrace 布局（M10.1）：b0 + t0..t3 place atlas SRV + t4 TLAS + u0..u3 UAV。
    nvrhi::BindingLayoutDesc tDesc;
    tDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(4))
        // M11.2：世界缓存只读视图（只加 SRV，不动 Q4 冻结面）。slang 消除
        // 未用绑定 → 这两个槽必须与实际反射一致（SSC M11.1 root sig 铁律）。
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(5))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(6))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(1))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(2))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(3));
    traceLayout_ = device->createBindingLayout(tDesc);
    if (!traceLayout_) { outError = "createBindingLayout failed for probe trace"; return false; }

    // ---- csGather/csGatherCompose 布局（M10.2）：两入口共用一份
    //（§2.7 每管线单一 BindingSet——同一 set 可服务两条管线）：
    //   b0 + t0..t3 place atlas + t4..t7 irrad atlas + t8 probeDepth_
    //   + t9 hdrSceneColor_ + u0 gatherLinear_ + u1 rtTarget_。
    nvrhi::BindingLayoutDesc gDesc;
    gDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0));
    for (std::uint32_t s = 0; s < 10; ++s)
        gDesc.addItem(nvrhi::BindingLayoutItem::Texture_SRV(s));
    gDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(0));
    gDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(1));
    gatherLayout_ = device->createBindingLayout(gDesc);
    if (!gatherLayout_) { outError = "createBindingLayout failed for probe gather"; return false; }

    // ---- S12 M12.0：csFilterTemporal 布局（b0 + t0 velocity + t1 history[read]
    // + u0 gatherLinear_ 读写 + u1 history[write]）。单一 BindingSet（§2.7）。
    // M12.2：新增 t2 = probeDepth_ SRV（**已有纹理**，B1 不落盘 previous 属性，
    // 零新增 RT / 纹理 / CB；M12.1 spatial set 同款复用先例）。
    nvrhi::BindingLayoutDesc fDesc;
    fDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(1));
    filterLayout_ = device->createBindingLayout(fDesc);
    if (!filterLayout_) { outError = "createBindingLayout failed for filter temporal"; return false; }

    // ---- S12 M12.1：csFilterSpatial 布局（b0 filterCB_ + b1 gatherCB_ 复用
    // + t0 history[write] SRV + t1 probeDepth_ SRV + u0 gatherLinear_ UAV）。
    // 零新增 CB / RT / GBuffer 资源（Q4 冻结面）。单一 BindingSet（§2.7）；
    // layout 项多于 shader 实际消费无害（root sig 反射铁律：漏了才建不了 PSO）。
    nvrhi::BindingLayoutDesc sDesc;
    sDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0));
    filterSpatialLayout_ = device->createBindingLayout(sDesc);
    if (!filterSpatialLayout_) { outError = "createBindingLayout failed for filter spatial"; return false; }

    {
        nvrhi::ComputePipelineDesc cpDesc;
        cpDesc.setComputeShader(csPlace_).addBindingLayout(placeLayout_);
        placePSO_ = device->createComputePipeline(cpDesc);
    }
    if (!placePSO_) { outError = "createComputePipeline failed for probe place"; return false; }

    // ---- M14C1：自适应 Mark/Spawn PSO（各自 layout，见 scene.hpp 成员段）----
    // 只在 probe-adaptive 模式创建（2026-11-14 Vulkan teardown 根修：非 adaptive
    // 模式零新增资源；根因本体 = shutdown 清单漏登，本守卫是第二道防线）。
    if (probeAdaptiveMode_) {
        nvrhi::ComputePipelineDesc cpDesc;
        cpDesc.setComputeShader(csAdaptiveMark_).addBindingLayout(adaptiveMarkLayout_);
        adaptiveMarkPSO_ = device->createComputePipeline(cpDesc);
        nvrhi::ComputePipelineDesc cpDesc2;
        cpDesc2.setComputeShader(csAdaptiveSpawn_).addBindingLayout(adaptiveSpawnLayout_);
        adaptiveSpawnPSO_ = device->createComputePipeline(cpDesc2);
        // M14C3：fixup PSO（spawn 探针级天空质量门，PLAN §11 拍板 A）。
        nvrhi::ComputePipelineDesc cpDesc3;
        cpDesc3.setComputeShader(csAdaptiveSkyFixup_).addBindingLayout(adaptiveSkyFixupLayout_);
        adaptiveSkyFixupPSO_ = device->createComputePipeline(cpDesc3);
        if (!adaptiveMarkPSO_ || !adaptiveSpawnPSO_ || !adaptiveSkyFixupPSO_)
            { outError = "createComputePipeline failed for probe adaptive"; return false; }
    }

    {
        nvrhi::ComputePipelineDesc cpDesc;
        cpDesc.setComputeShader(csTrace_).addBindingLayout(traceLayout_);
        tracePSO_ = device->createComputePipeline(cpDesc);
    }
    if (!tracePSO_) { outError = "createComputePipeline failed for probe trace"; return false; }

    {
        nvrhi::ComputePipelineDesc cpDesc;
        cpDesc.setComputeShader(csGather_).addBindingLayout(gatherLayout_);
        gatherPSO_ = device->createComputePipeline(cpDesc);
    }
    {
        nvrhi::ComputePipelineDesc cpDesc;
        cpDesc.setComputeShader(csGatherCompose_).addBindingLayout(gatherLayout_);
        gatherComposePSO_ = device->createComputePipeline(cpDesc);
    }
    if (!gatherPSO_ || !gatherComposePSO_)
        { outError = "createComputePipeline failed for probe gather"; return false; }

    {
        nvrhi::ComputePipelineDesc cpDesc;
        cpDesc.setComputeShader(csFilterTemporal_).addBindingLayout(filterLayout_);
        filterPSO_ = device->createComputePipeline(cpDesc);
    }
    if (!filterPSO_) { outError = "createComputePipeline failed for filter temporal"; return false; }

    {
        nvrhi::ComputePipelineDesc cpDesc;
        cpDesc.setComputeShader(csFilterSpatial_).addBindingLayout(filterSpatialLayout_);
        filterSpatialPSO_ = device->createComputePipeline(cpDesc);
    }
    if (!filterSpatialPSO_) { outError = "createComputePipeline failed for filter spatial"; return false; }

    // ---- GIV2b（判定 1=A）：csFilterSyncHistory 布局（b0 filterCB_ + t2 SRV +
    // u1 UAV；槽位避开 spatial 的 t0/u0，见 filter_spatial.slang 文件头）。
    nvrhi::BindingLayoutDesc syDesc;
    syDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(1));
    filterSyncLayout_ = device->createBindingLayout(syDesc);
    if (!filterSyncLayout_) { outError = "createBindingLayout failed for filter sync"; return false; }

    {
        nvrhi::ComputePipelineDesc cpDesc;
        cpDesc.setComputeShader(csFilterSyncHistory_).addBindingLayout(filterSyncLayout_);
        filterSyncPSO_ = device->createComputePipeline(cpDesc);
    }
    if (!filterSyncPSO_) { outError = "createComputePipeline failed for filter sync"; return false; }

    nl::core::log::infoCh("scene", "probe scene ready (velocity prepass + 4-level cascade placement",
                        ", viz dots) | shader=", shaderSuffix);
    // S11 M11.0：世界缓存基建随 probe 链初始化（cache-viz 复用 probeDepth_ 反投影）。
    if (!initCache(device, shaderSuffix, outError)) return false;
    return true;
}

// M10.0：probe 资源懒建。velocityFb_（velocity_ + probeDepth_）与 atlas 随视口
// 尺寸重建；baseRes（ImGui 参数）入闸 → atlas/prevDelta/sets 整组重建
//（PSO 与 CB 不依赖尺寸，复用）。
bool Scene::ensureProbeTargets(nvrhi::IDevice* device, float viewportW, float viewportH,
                               std::uint32_t baseRes, std::string& outError) {
    const std::uint32_t w = static_cast<std::uint32_t>(viewportW + 0.5f);
    const std::uint32_t h = static_cast<std::uint32_t>(viewportH + 0.5f);
    const std::uint32_t rawRes = baseRes < 4u ? 4u : (baseRes > 32u ? 32u : baseRes);
    // M14C1（Q-C3B 拍板）：adaptive 模式均匀网格减半——res_eff = baseRes/2，
    // atlas 高度 ×2（预留区），trace dispatch 线程数与 probe 模式恒等
    //（(res_eff·10) × (2·res_eff·10) = (baseRes·10)²）。probe/filter/restir
    // 模式 res = baseRes（保形：atlas 尺寸/绑定/dispatch 全不变）。
    const std::uint32_t res = probeAdaptiveMode_ ? (rawRes >> 1u) : rawRes;
    const std::uint32_t adaptiveId = probeAdaptiveMode_ ? 1u : 0u;
    if (w == 0 || h == 0) { outError = "probe: zero viewport"; return false; }
    if (probeDepth_ && velocityFb_ && probeW_ == w && probeH_ == h &&
        probeBaseRes_ == res && probeAdaptiveId_ == adaptiveId)
        return true;
    probeW_ = w;
    probeH_ = h;
    probeBaseRes_ = res;
    probeAdaptiveId_ = adaptiveId;

    // probeDepth_（D32）：velocity prepass 的深度附件（写）+ csPlace 的 SRV（读）。
    // 不设 permanent——逐帧 DepthWrite↔SRV tracking（§2.15/§2.19；共享 backend
    // depth_ 是 keepInitialState 永驻态，不能切 SRV）。创建态 = SRV +
    // keepInitialState：与帧首 beginTracking 声明的「上一帧末态 SRV」对齐
    //（hdrSceneColor_ 同款）——首帧创建态若为 DepthWrite，DX12 ECL 校验直接
    // fail（barrier 起点 SRV ≠ 实际 DepthWrite，2026-11-11 冒烟实锤）。
    {
        nvrhi::TextureDesc dDesc;
        dDesc.width = w;
        dDesc.height = h;
        dDesc.format = nvrhi::Format::D32;
        dDesc.isRenderTarget = true;
        dDesc.initialState = nvrhi::ResourceStates::ShaderResource;
        dDesc.keepInitialState = true;
        dDesc.setClearValue(nvrhi::Color(1.0f));
        dDesc.debugName = "ProbeDepth";
        probeDepth_ = device->createTexture(dDesc);
        if (!probeDepth_) { outError = "createTexture failed for probe depth"; return false; }
    }
    {
        nvrhi::FramebufferDesc fb;
        fb.addColorAttachment(velocity_);
        fb.setDepthAttachment(probeDepth_);
        velocityFb_ = device->createFramebuffer(fb);
        if (!velocityFb_) { outError = "createFramebuffer failed for velocityFb"; return false; }
    }

    // cascade atlas：4 级 RGBA32_FLOAT（rgb=世界位置，a=deviceZ）× 2 帧 ping-pong。
    // 创建态 = SRV（hdrSceneColor_ 同款：与帧首 beginTracking 声明的上一帧末态对齐）。
    for (std::uint32_t parity = 0; parity < 2; ++parity) {
        for (std::uint32_t level = 0; level < 4; ++level) {
            const std::uint32_t res_l = res >> level;
            nvrhi::TextureDesc aDesc;
            aDesc.width = res_l;
            // M14C1（Q-C2A）：adaptive 模式高度 ×2——[0,res) 均匀区 +
            // [res,2res) 预留区（Spawn 写自适应探针，槽位 (x, res+y) 与均匀
            // 格位一一对应）。probe 模式高度 = res（保形）。
            aDesc.height = probeAdaptiveMode_ ? (res_l * 2u) : res_l;
            aDesc.format = nvrhi::Format::RGBA32_FLOAT;   // typed UAV store 双后端安全（rtTarget_ 先例）
            aDesc.isUAV = true;
            aDesc.initialState = nvrhi::ResourceStates::ShaderResource;
            aDesc.debugName = "ProbeAtlas";
            probeAtlas_[parity][level] = device->createTexture(aDesc);
            if (!probeAtlas_[parity][level]) {
                outError = "createTexture failed for probe atlas";
                return false;
            }
        }
    }
    {
        nvrhi::TextureDesc pdDesc;
        pdDesc.width = res;
        pdDesc.height = res;
        pdDesc.format = nvrhi::Format::RGBA32_FLOAT;   // RG32F typed UAV store 是 DX12 可选特性，退 32F（rtTarget_ 先例）
        pdDesc.isUAV = true;
        pdDesc.initialState = nvrhi::ResourceStates::ShaderResource;
        pdDesc.debugName = "ProbePrevDelta";
        probePrevDelta_ = device->createTexture(pdDesc);
        if (!probePrevDelta_) { outError = "createTexture failed for probe prevDelta"; return false; }
    }

    // irradiance atlas（M10.1）：每级一张 RGBA16F，每探针占 (oct+2)²=10×10 格
    //（8 core + 1 texel border，Q12-2）。M10.1 无时间混合 → 单份不 ping-pong。
    // 创建态 = SRV（与帧首 beginTracking 声明对齐，probeDepth_ 同款纪律）。
    for (std::uint32_t level = 0; level < 4; ++level) {
        const std::uint32_t res_l = (res >> level) * 10u;
        nvrhi::TextureDesc iDesc;
        iDesc.width = res_l;
        // M14C1：adaptive 模式高度 ×2（每探针 10×10 八面体图，预留区行同映射）。
        iDesc.height = probeAdaptiveMode_ ? (res_l * 2u) : res_l;
        iDesc.format = nvrhi::Format::RGBA16_FLOAT;    // HDR 颜色 16F 足够（位置才用 32F）
        iDesc.isUAV = true;
        iDesc.initialState = nvrhi::ResourceStates::ShaderResource;
        iDesc.debugName = "ProbeIrradAtlas";
        irradAtlas_[level] = device->createTexture(iDesc);
        if (!irradAtlas_[level]) {
            outError = "createTexture failed for probe irradiance atlas";
            return false;
        }
    }

    // gatherLinear_（M10.2）：全屏 RGBA16F，csGather 输出每像素间接光。
    // 创建态 ShaderResource 对齐帧首 beginTracking 声明（hdrSceneColor_ 同款铁律）。
    {
        nvrhi::TextureDesc glDesc;
        glDesc.width = std::uint32_t(viewportW);
        glDesc.height = std::uint32_t(viewportH);
        glDesc.format = nvrhi::Format::RGBA16_FLOAT;
        glDesc.isUAV = true;
        glDesc.initialState = nvrhi::ResourceStates::ShaderResource;
        glDesc.debugName = "ProbeGatherLinear";
        gatherLinear_ = device->createTexture(glDesc);
        if (!gatherLinear_) {
            outError = "createTexture failed for probe gather linear";
            return false;
        }
        probeGatherFirst_ = true;   // 新纹理创建态 SRV——帧首声明分支复位
    }

    // 绑定集：velocity 一份（无 parity，绑自己的 144B CB）；place/dots 各两份
    //（atlas 绑定随 parity）。
    {
        nvrhi::BindingSetDesc sDesc;
        sDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, velocityCB_))
             .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, vertexPool_))
             .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(2, localIndices_))
             .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(3, clusterMeta_))
             .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(4, visibleList_));
        velocitySet_ = device->createBindingSet(sDesc, velocityLayout_);
        if (!velocitySet_) { outError = "createBindingSet failed for velocity prepass"; return false; }
    }
    for (std::uint32_t parity = 0; parity < 2; ++parity) {
        nvrhi::BindingSetDesc psDesc;
        psDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, probeCB_))
              .addItem(nvrhi::BindingSetItem::Texture_SRV(0, probeDepth_))
              .addItem(nvrhi::BindingSetItem::Texture_SRV(1, velocity_));
        for (std::uint32_t level = 0; level < 4; ++level)
            psDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(level, probeAtlas_[parity][level]));
        psDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(4, probePrevDelta_));
        placeSet_[parity] = device->createBindingSet(psDesc, placeLayout_);
        if (!placeSet_[parity]) { outError = "createBindingSet failed for probe place"; return false; }

        // M14C1：adaptive Mark/Spawn 拆两套 set（scene.hpp 成员段注释：同一
        // buffer 双状态同 set = nvrhi 状态固化 → Mark UAV 写丢失）。Mark set：
        // t0 probeDepth + t2..t5 atlas SRV + u5 mask UAV；Spawn set：t0 +
        // t6 mask SRV + u0..u3 atlas UAV。mask buffer 恒绑定（512 项，
        // initProbe 已建）；Mark/Spawn 只在 adaptive 模式 dispatch，probe
        // 模式此 set 不消费（保形）。set 也只在 adaptive 模式创建
        //（2026-11-14 teardown 根修：引用 adaptiveMask_，非 adaptive 模式
        // 该 buffer 不存在，创建会拿空句柄）。
        if (probeAdaptiveMode_) {
        {
            nvrhi::BindingSetDesc amSetDesc;
            amSetDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, probeCB_))
                     .addItem(nvrhi::BindingSetItem::Texture_SRV(0, probeDepth_));
            for (std::uint32_t level = 0; level < 4; ++level)
                amSetDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(2 + level,
                                                                    probeAtlas_[parity][level]));
            amSetDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(5, adaptiveMask_));
            adaptiveMarkSet_[parity] = device->createBindingSet(amSetDesc, adaptiveMarkLayout_);
            if (!adaptiveMarkSet_[parity])
                { outError = "createBindingSet failed for probe adaptive mark"; return false; }
        }
        {
            nvrhi::BindingSetDesc asSetDesc;
            asSetDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, probeCB_))
                     .addItem(nvrhi::BindingSetItem::Texture_SRV(0, probeDepth_))
                     .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(6, adaptiveMask_));
            for (std::uint32_t level = 0; level < 4; ++level)
                asSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(level,
                                                                   probeAtlas_[parity][level]));
            adaptiveSpawnSet_[parity] = device->createBindingSet(asSetDesc, adaptiveSpawnLayout_);
            if (!adaptiveSpawnSet_[parity])
                { outError = "createBindingSet failed for probe adaptive spawn"; return false; }
        }
        // M14C3：fixup set。t7..t10 irrad atlas（非 parity 级，trace 输出 4 张共
        // 享）+ u0..u3 place atlas（parity 级，写 spawn 槽 probe.w）。
        {
            nvrhi::BindingSetDesc sfSetDesc;
            sfSetDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, probeCB_));
            for (std::uint32_t level = 0; level < 4; ++level)
                sfSetDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(7 + level, irradAtlas_[level]));
            for (std::uint32_t level = 0; level < 4; ++level)
                sfSetDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(level,
                                                                    probeAtlas_[parity][level]));
            adaptiveSkyFixupSet_[parity] = device->createBindingSet(sfSetDesc, adaptiveSkyFixupLayout_);
            if (!adaptiveSkyFixupSet_[parity])
                { outError = "createBindingSet failed for probe adaptive sky fixup"; return false; }
        }
        } // probeAdaptiveMode_ guard（adaptive mark/spawn sets）

        nvrhi::BindingSetDesc dsDesc;
        dsDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, probeCB_));
        for (std::uint32_t level = 0; level < 4; ++level)
            dsDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(level, probeAtlas_[parity][level]));
        dsDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(4, probePrevDelta_));
        for (std::uint32_t level = 0; level < 4; ++level)
            dsDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(5 + level, irradAtlas_[level]));
        dsDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(9, probeDepth_));   // M10.1 法线重建
        dotsSet_[parity] = device->createBindingSet(dsDesc, dotsLayout_);
        if (!dotsSet_[parity]) { outError = "createBindingSet failed for probe dots"; return false; }

        // trace set（M10.1）：读 cur parity place atlas + 写 irradiance atlas。
        // tlasReady_ 门控懒建——无 RT / 无 fallback 几何时 tlas_ 为 null，set
        // 创建必败（shadow 模式 tlasReady_ 检查同口径降级；TLAS 就绪后的某帧
        // 补建，drawProbeFrame 的 tlasReady_ 分支保证 dispatch 只在就绪时跑）。
        if (tlasReady_) {
            nvrhi::BindingSetDesc tsDesc;
            tsDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, traceCB_));
            for (std::uint32_t level = 0; level < 4; ++level)
                tsDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(level, probeAtlas_[parity][level]));
            tsDesc.addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(4, tlas_));
            // M11.2：与 world_cache.slang 共用同一 buffer（t5 checksums / t6 radiance）。
            tsDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(5, wcChecksums_));
            tsDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(6, wcRadiance_));
            for (std::uint32_t level = 0; level < 4; ++level)
                tsDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(level, irradAtlas_[level]));
            traceSet_[parity] = device->createBindingSet(tsDesc, traceLayout_);
            if (!traceSet_[parity]) { outError = "createBindingSet failed for probe trace"; return false; }
        }

        // gather set（M10.2）：t0..t3 cur parity place atlas + t4..t7 irrad atlas
        // + t8 probeDepth_ + t9 hdrSceneColor_（SRV 读）+ u0 gatherLinear_
        // + u1 hdrSceneColor_（UAV 写，同纹理 RMW——每线程只碰自己 texel）。
        // tlasReady_ 同款门控（trace 没跑时 irrad 全 0，gather 输出 0 = 画面
        // 回退纯直光，安全降级）。
        if (tlasReady_ && hdrSceneColor_) {
            nvrhi::BindingSetDesc gsDesc;
            gsDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, gatherCB_));
            for (std::uint32_t level = 0; level < 4; ++level)
                gsDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(level, probeAtlas_[parity][level]));
            for (std::uint32_t level = 0; level < 4; ++level)
                gsDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(4 + level, irradAtlas_[level]));
            gsDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(8, probeDepth_));
            gsDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(9, hdrSceneColor_));
            gsDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(0, gatherLinear_));
            gsDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(1, hdrSceneColor_));
            gatherSet_[parity] = device->createBindingSet(gsDesc, gatherLayout_);
            if (!gatherSet_[parity]) { outError = "createBindingSet failed for probe gather"; return false; }
        }
        // S12 M12.0：filter set（Q12-A，零新增 RT）。与 gatherSet_ 同处懒建——
        // history0_/1_ 由帧首 ensureRtTargets 先建好，本函数每次重建时重绑。
        // parity 语义：read = history[parity]，write = history[1-parity]；
        // t0Parity_ 每帧在 drawFilterTemporal 末尾翻转。
        if (tlasReady_ && hdrSceneColor_ && history0_ && history1_ && velocity_ &&
            probeDepth_ && filterLayout_ && filterCB_ && gatherCB_ &&
            filterSpatialLayout_ && filterSyncLayout_) {
            nvrhi::BindingSetDesc fsDesc;
            fsDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, filterCB_))
                  .addItem(nvrhi::BindingSetItem::Texture_SRV(0, velocity_))
                  .addItem(nvrhi::BindingSetItem::Texture_SRV(
                      1, parity == 0 ? history0_ : history1_))
                  .addItem(nvrhi::BindingSetItem::Texture_SRV(2, probeDepth_))
                  .addItem(nvrhi::BindingSetItem::Texture_UAV(0, gatherLinear_))
                  .addItem(nvrhi::BindingSetItem::Texture_UAV(
                      1, parity == 0 ? history1_ : history0_));
            filterSet_[parity] = device->createBindingSet(fsDesc, filterLayout_);
            if (!filterSet_[parity]) { outError = "createBindingSet failed for filter temporal"; return false; }
            // S12 M12.1：spatial set 的 t0 = 本帧 temporal 的 **write 侧**
            // = history[1-parity]；索引 spatialW 与 drawFilterTemporal 翻转后的
            // t0Parity_ 相同，故 drawFilterSpatial 直接取 filterSpatialSet_[t0Parity_]。
            const std::uint32_t spatialW = 1u - parity;
            nvrhi::BindingSetDesc ssDesc;
            ssDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, filterCB_))
                  .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, gatherCB_))
                  .addItem(nvrhi::BindingSetItem::Texture_SRV(
                      0, spatialW == 0u ? history0_ : history1_))
                  .addItem(nvrhi::BindingSetItem::Texture_SRV(1, probeDepth_))
                  .addItem(nvrhi::BindingSetItem::Texture_UAV(0, gatherLinear_));
            filterSpatialSet_[spatialW] = device->createBindingSet(ssDesc, filterSpatialLayout_);
            if (!filterSpatialSet_[spatialW]) { outError = "createBindingSet failed for filter spatial"; return false; }
            // GIV2b（判定 1=A）：sync set——t2 = gatherLinear_ SRV、u1 = history
            // [1-parity] UAV（= 本帧 temporal write 侧；索引 syncW 与 spatial 的
            // spatialW 同款，drawFilterSyncHistory 直接取 filterSyncSet_[t0Parity_]）。
            const std::uint32_t syncW = 1u - parity;
            nvrhi::BindingSetDesc sySetDesc;
            sySetDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, filterCB_))
                     .addItem(nvrhi::BindingSetItem::Texture_SRV(2, gatherLinear_))
                     .addItem(nvrhi::BindingSetItem::Texture_UAV(
                         1, syncW == 0u ? history0_ : history1_));
            filterSyncSet_[syncW] = device->createBindingSet(sySetDesc, filterSyncLayout_);
            if (!filterSyncSet_[syncW]) { outError = "createBindingSet failed for filter sync"; return false; }
        }
    }

    // velocity PSO（RG16F+D32 framebuffer 格式锁定，照 hiz prepassInfo 先例按
    // 格式构造）：深度测试开 + 写入开（本 pass 即探针模式的深度来源），cull=Back。
    if (!velocityPSO_) {
        const nvrhi::FramebufferInfo info = velocityFb_->getFramebufferInfo();
        nvrhi::GraphicsPipelineDesc gpDesc;
        gpDesc.setPrimType(nvrhi::PrimitiveType::TriangleList)
              .setVertexShader(vsVelocity_)
              .setFragmentShader(psVelocity_)
              .addBindingLayout(velocityLayout_);
        gpDesc.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setCullMode(nvrhi::RasterCullMode::Back);
        gpDesc.renderState.depthStencilState
            .setDepthFunc(nvrhi::ComparisonFunc::LessOrEqual)
            .enableDepthTest()
            .enableDepthWrite()
            .disableStencil();
        velocityPSO_ = device->createGraphicsPipeline(gpDesc, info);
        if (!velocityPSO_) { outError = "createGraphicsPipeline failed for velocity prepass"; return false; }
    }

    // 一次性日志锚（机器断言用）：级联结构 + 总探针数 + 追踪预算。
    if (!probeLogged_) {
        const std::uint32_t total = res * res + (res >> 1) * (res >> 1) +
                                    (res >> 2) * (res >> 2) + (res >> 3) * (res >> 3);
        nl::core::log::infoCh("scene", "probe: cascades=4 base=", res,
                            " grid=", res, "/", (res >> 1), "/", (res >> 2), "/", (res >> 3),
                            " probes=", total,
                            " oct=", 8, " raysPerProbe=", 8 * 8);
        probeLogged_ = true;
    }
    return true;
}

// M10.0：velocity prepass + cascade 布点（pulling 分支内、tonemap 前调用）。
// 状态纪律（§2.15/§2.19）：probeDepth_ / velocity_ / prevDelta / atlas 全部非
// permanent，帧首 beginTracking 声明上一帧末态，后续转换由 setTextureState /
// 绑定 require 自动插 barrier。
void Scene::drawProbeFrame(nvrhi::ICommandList* cmd, const nvrhi::Viewport& viewport,
                           const FrameParams& params) {
    if (!probe_ || probeFailed_ || !probeDevice_ || !velocity_) return;
    std::string err;
    const float vpW = viewport.maxX - viewport.minX;
    const float vpH = viewport.maxY - viewport.minY;
    if (!ensureProbeTargets(probeDevice_, vpW, vpH,
                            static_cast<std::uint32_t>(params.probeBaseRes), err)) {
        nl::core::log::deviceError("probe", err);
        probeFailed_ = true;   // 只报一次，后续帧跳过（与 visbuf/hiz 懒建失败同口径）
        return;
    }

    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    // ---- 帧首状态声明（上一帧末态：depth=SRV（csPlace 读）/ velocity=SRV /
    // prevDelta=SRV（dots 读）/ atlas[cur]=SRV（dots 读）/ irrad=SRV（dots 读））。
    cmd->beginTrackingTextureState(probeDepth_, allSub, nvrhi::ResourceStates::ShaderResource);
    cmd->beginTrackingTextureState(velocity_, allSub, nvrhi::ResourceStates::ShaderResource);
    cmd->beginTrackingTextureState(probePrevDelta_, allSub, nvrhi::ResourceStates::ShaderResource);
    for (std::uint32_t level = 0; level < 4; ++level)
        cmd->beginTrackingTextureState(probeAtlas_[probeParity_][level], allSub,
                                       nvrhi::ResourceStates::ShaderResource);
    for (std::uint32_t level = 0; level < 4; ++level)
        cmd->beginTrackingTextureState(irradAtlas_[level], allSub,
                                       nvrhi::ResourceStates::ShaderResource);
    // ---- 清屏（都在首个 setGraphicsState 之前——Vulkan render pass 纪律）。
    cmd->setTextureState(probeDepth_, allSub, nvrhi::ResourceStates::DepthWrite);
    cmd->clearDepthStencilTexture(probeDepth_, nvrhi::TextureSubresourceSet(),
                                  true, 1.0f, false, 0);
    cmd->clearTextureFloat(velocity_, allSub, nvrhi::Color(0.f, 0.f, 0.f, 0.f));
    cmd->setTextureState(velocity_, allSub, nvrhi::ResourceStates::RenderTarget);

    // ---- 首帧：prevViewProj = 本帧（velocity=0，截图首帧即稳态，无大速度污染）。
    if (probeFirstFrame_) {
        probeFirstFrame_ = false;
        std::memcpy(probePrevViewProj_, params.viewProj, sizeof(probePrevViewProj_));
    }

    // ---- velocityCB_ 每帧全量覆写（144B）：[0..15] cur viewProj /
    // [16..31] prev viewProj / [32..35] (width, height, pad, pad)。
    float vcb[36] = {};
    std::memcpy(vcb, params.viewProj, sizeof(params.viewProj));
    std::memcpy(vcb + 16, probePrevViewProj_, sizeof(probePrevViewProj_));
    vcb[32] = vpW;
    vcb[33] = vpH;
    cmd->writeBuffer(velocityCB_, vcb, sizeof(vcb));

    // ---- probeCB_ 每帧全量覆写（192B）：布局见 probe.slang。
    //   [0..15] invViewProj / [16..19] eye(+projYScale) / [20..23] placeParams /
    //   [24..39] vizViewProj / [40..43] vizParams / [44..47] vizExtra。
    float cb[48] = {};
    {
        nl::math::Mat4 vp{}, invVP{};
        std::memcpy(vp.m, params.viewProj, sizeof(vp.m));
        invVP = nl::math::inverseMat4(vp);
        std::memcpy(cb, invVP.m, sizeof(invVP.m));
        // eye：rt 模式同源（FrameParams.eye 由 viewer 在 probe 模式填入）。
        cb[16] = params.eye[0];
        cb[17] = params.eye[1];
        cb[18] = params.eye[2];
        cb[19] = params.projYScale;
        cb[20] = vpW;
        cb[21] = vpH;
        cb[22] = static_cast<float>(probeBaseRes_);
        cb[23] = params.probeNormalOffset;
        // viz 侧：viewProj = 本帧；dotRadius / 尺寸 / baseRes。
        std::memcpy(cb + 24, params.viewProj, sizeof(params.viewProj));
        cb[40] = params.probeDotSize;
        cb[41] = vpW;
        cb[42] = vpH;
        cb[43] = static_cast<float>(probeBaseRes_);
        // vizExtra：dotMode = probe-viz 模式开辐照度点色；TLAS 未就绪时降级回
        // 级别色（probe-place 保形，无 RT 设备 M10.0 行为不变）。
        cb[44] = (params.probeVizIrradiance && tlasReady_) ? 1.0f : 0.0f;
        // M-CLEANUP3：vizExtra.y = adaptive 解码倍率标志，必须与本帧 drawDots 的
        // 实例数口径同源（adaptive ×2 / 非 adaptive ×1）——M14C1 曾令 shader 无条件
        // ×2 而 CPU 非 adaptive 只发 res²，L1/L2 探针点全被误判为 L0（viz 回归）。
        cb[45] = probeAdaptiveMode_ ? 1.0f : 0.0f;
    }
    cmd->writeBuffer(probeCB_, cb, sizeof(cb));

    // ---- traceCB_ 每帧全量覆写（80B，M11.2）：灯参数与 writeResolveConstants
    // 同源（白光强度 2.5）；命中材质 = M10.1 降级口径（统一 albedo + ambient）；
    // shadow 参数 = M9.1 g_shadowParams 同值（bias 0.01 / tMax 50）。
    // M11.2：--probe-light-scale S 同乘主灯强度与 ambient（关灯序列 S=0）；
    // 查缓存有效开关 = 用户开关 && cacheFrame_>0（首帧无上帧收敛值必须走兜底，
    // 也避开 drawCacheFrame 首帧清零发生在 trace 之后的未初始化窗口）。
    // S12 Q12-E：tcb[18]/[19] = 帧间抖动开关 / 帧号，复用 g_traceBounce 保留
    // 分量 → CB 仍 80B（禁扩容，M11.0 实锤）。非 filter 态两者恒 0/0，
    // csTraceProbe 抖动分支整块不执行，s10-*/s11-* 冻结基线 bytes 零漂。
    {
        const float ls = params.probeLightScale;
        // M-GIV2a：CB 128B→144B（[32..35] 终止门），与 probe_trace.slang 144B 对齐。
        const float tcb[36] = {
            params.lightDir[0], params.lightDir[1], params.lightDir[2], 0.0f,
            params.weatherSunCol[0], params.weatherSunCol[1], params.weatherSunCol[2],
            2.5f * ls * params.weatherSunIntensity,
            0.45f, 0.39f, 0.30f, params.lightDir[3] * ls,   // 统一模型色 + 环境光
            0.01f, 50.0f,
            static_cast<float>(probeBaseRes_), 8.0f,
            (params.probeCacheBounce && cacheFrame_ > 0) ? 1.0f : 0.0f,
            params.probeCacheDiag ? 1.0f : 0.0f,   // y = DIAG 伪彩开关
            params.filterTemporal ? 1.0f : 0.0f,   // z = Q12-E 抖动（仅 filter 态，与时间层开关解耦）
            static_cast<float>(s12Frame_ % 64u),   // w = 确定性帧号
            // M-WEA1：[20..27] 天穹 zenith/horizon（FrameParams 字段读——缺省 =
            // M10.1 常量 bytes 保形；--weather 开启时 viewer 覆写为调制值）。
            params.weatherZenith[0], params.weatherZenith[1], params.weatherZenith[2], 0.0f,
            params.weatherHorizon[0], params.weatherHorizon[1], params.weatherHorizon[2], 0.0f,
            // M-WEA2：[28..31] 高度雾（density/height/zw 预留；缺省 0 保形）
            params.weatherFogDensity, params.weatherFogHeight, 0.0f, 0.0f,
            // M-GIV2a：[32..35] 终止门（x = 总开关；yzw 预留；缺省 0 = 旧语义零漂）
            params.wcGiv2a ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f,
        };
        cmd->writeBuffer(traceCB_, tcb, sizeof(tcb));
        ++s12Frame_;
        static bool s12JitterLogged = false;
        if (!s12JitterLogged && tcb[18] > 0.5f) {
            nl::core::log::infoCh("scene", "s12: trace jitter enabled (frame seed=",
                                  tcb[19], ", traceCB=144B M-GIV2a)");
            s12JitterLogged = true;
        }
        // M11.2 一次性日志锚：实读 CB 开关与 cacheFrame_（诊断 + 验收锚）。
        static bool bounceGateLogged = false;
        if (!bounceGateLogged && cacheFrame_ > 0) {
            nl::core::log::infoCh("scene", "probe: M11.2 bounce gate=", tcb[16],
                                  " cacheFrame=", cacheFrame_,
                                  " lightScale=", ls);
            bounceGateLogged = true;
        }
    }

    // ---- gatherCB_ 每帧全量覆写（112B，M10.2）：invViewProj 与 probeCB_ 同源
    //（本帧重求逆——cb 作用域外的独立块）；mat/参数与 traceCB_ g_traceHitMat
    // 同源（统一暖灰 + MIN 0.01 = UE #define MIN_PROBE_INTERPOLATION_WEIGHT）。
    {
        nl::math::Mat4 vp{};
        std::memcpy(vp.m, params.viewProj, sizeof(vp.m));
        const nl::math::Mat4 invVP = nl::math::inverseMat4(vp);
        float gcb[48] = {};   // M14C1 收口实锤：gcb 数组长度 = CB byteSize/4（SSC §2.7
                              // 「volatile CB 每帧全量覆写」铁律——旧 float gcb[32] +
                              // sizeof(gcb)=128B 只覆写前段，尾部字段读到上传堆残留
                              // 垃圾）。merge 后 192B = 48 floats（天气 [32..43] +
                              // g_gAdaptive [44..47]）。
        std::memcpy(gcb, invVP.m, sizeof(invVP.m));   // [0..15] invViewProj
        gcb[16] = params.eye[0];
        gcb[17] = params.eye[1];
        gcb[18] = params.eye[2];
        gcb[20] = static_cast<float>(probeBaseRes_);
        gcb[21] = vpW;
        gcb[22] = vpH;
        gcb[23] = 8.0f;                          // oct core res（Q12-2）
        gcb[24] = 0.45f; gcb[25] = 0.39f; gcb[26] = 0.30f;   // albedo 暖灰（同 traceCB）
        gcb[27] = 0.01f;                         // MIN_PROBE_INTERPOLATION_WEIGHT
        // Q13-1 线性深度分段阈值（欧氏）：L0<3 / L1<5 / L2<7 / else L3——
        // 缺省机位模型在 2~5 单位，三细级全覆盖（deviceZ 分段冒烟实锤不可用）。
        // Q14-3 全调参面：阈值从 HUD 双向通道回填（FrameParams.probeLevels），
        // 缺省 {3,5,7} 与 M10.2 拍板值一致——既有用例 bytes 保形。
        // [31] = --sky-bg 开关（Q14-4：compose 背景像素写解析天穹）。
        gcb[28] = params.probeLevels[0];
        gcb[29] = params.probeLevels[1];
        gcb[30] = params.probeLevels[2];
        gcb[31] = params.probeSkyBg ? 1.0f : 0.0f;
        // M-WEA1：[32..39] 天穹 zenith/horizon（FrameParams 字段读，缺省保形）。
        gcb[32] = params.weatherZenith[0]; gcb[33] = params.weatherZenith[1]; gcb[34] = params.weatherZenith[2]; gcb[35] = 0.0f;
        gcb[36] = params.weatherHorizon[0]; gcb[37] = params.weatherHorizon[1]; gcb[38] = params.weatherHorizon[2]; gcb[39] = 0.0f;
        // M-WEA2：[40..43] 高度雾（density/height/zw 预留；缺省 0 保形）
        gcb[40] = params.weatherFogDensity; gcb[41] = params.weatherFogHeight; gcb[42] = 0.0f; gcb[43] = 0.0f;
        // M14C1：[44..47] g_gAdaptive——x = 自适应探针插值池 4→8 开关（非 adaptive
        // 恒 0，csGather 走原 4 池逐值一致——冻结基线零漂）。
        gcb[44] = probeAdaptiveMode_ ? 1.0f : 0.0f;
        // M14C2（拍板 A）：y = 2tan(fovY/2)（spacing 门降级的深度×角尺寸估算因子，
        // FrameParams.projYScale = 1/tan(fovY/2) 同源）；z = spawn 池总开关
        //（--probe-adaptive-nospawn 置 0，禁 spawn adaptive ≡ u8 逐位一致 = 冻结
        // 路径保形验收仪表）；w = 预留。
        gcb[45] = 2.0f / params.projYScale;
        gcb[46] = params.probeAdaptiveNoSpawn ? 0.0f : 1.0f;
        cmd->writeBuffer(gatherCB_, gcb, sizeof(gcb));
    }

    // ---- (1) velocity prepass：与 visRaster 同一间接几何（identityIndex +
    // indirectArgs），换自己的 VS/PS 与 framebuffer（Q10-1 独立 pass 口径）。
    {
        nvrhi::GraphicsState vstate;
        vstate.setPipeline(velocityPSO_)
              .setFramebuffer(velocityFb_)
              .addBindingSet(velocitySet_)
              .setIndexBuffer(nvrhi::IndexBufferBinding()
                  .setBuffer(identityIndex_).setFormat(nvrhi::Format::R32_UINT)
                  .setOffset(0));
        vstate.viewport.addViewportAndScissorRect(viewport);
        vstate.setIndirectParams(indirectArgs_);
        cmd->setGraphicsState(vstate);
        noteDraw();  // M-TR0 K1: draw-call counter
        cmd->drawIndexedIndirect(0, 1);
        // 本帧矩阵存为上一帧（下一帧 velocity 的 prev 侧；首帧已初始化 = 本帧）。
        std::memcpy(probePrevViewProj_, params.viewProj, sizeof(probePrevViewProj_));
    }

    // ---- (1.1) M14C1 诊断：probeDepth_（velocity prepass D32）回读 copy
    //（--probe-place-readback 复用 flag；slot = parity 环形防覆盖）。
    // M14C2 实测：VULKAN 上 staging 环形第 3 周期段错误（先 depth 通道 map 崩，
    // depth 限界后整体仍在 f5 dump 后崩——slot0/slot1 第 3 次 map 前后，RGBA16F
    // 同崩；DX12 同代码全程正常）。定性 = NVRHI vk 侧 staging 复用内部问题，
    // 诊断基建限界 DX12-only（五通道 DX12 验证稳定；vk 旗标打 notice 跳过）。
    const bool readbackOk = placeReadbackPath_.empty()
        || probeDevice_->getGraphicsAPI() != nvrhi::GraphicsAPI::VULKAN;
    if (!placeReadbackPath_.empty() && probeDepth_ && readbackOk) {
        if (!depthReadbackStaging_[0]) {
            const nvrhi::TextureDesc dd = probeDepth_->getDesc();
            for (auto& st : depthReadbackStaging_) {
                auto sDesc = nvrhi::TextureDesc()
                    .setWidth(dd.width).setHeight(dd.height)
                    .setFormat(dd.format).setDebugName("ProbeDepthReadback");
                sDesc.mipLevels = 1;
                sDesc.arraySize = 1;
                sDesc.sampleCount = 1;
                st = probeDevice_->createStagingTexture(sDesc, nvrhi::CpuAccessMode::Read);
            }
        }
        if (depthReadbackStaging_[probeParity_]) {
            cmd->setTextureState(probeDepth_, nvrhi::TextureSubresourceSet(0, 1, 0, 1),
                                 nvrhi::ResourceStates::CopySource);
            cmd->copyTexture(depthReadbackStaging_[probeParity_], nvrhi::TextureSlice(),
                             probeDepth_, nvrhi::TextureSlice());
            cmd->setTextureState(probeDepth_, nvrhi::TextureSubresourceSet(0, 1, 0, 1),
                                 nvrhi::ResourceStates::DepthWrite);
            ++depthReadbackSubmitted_;
        }
    }

    // ---- (2) csPlace cascade 布点 dispatch（depth/velocity/prevDelta/atlas 的
    // SRV↔UAV 转换由绑定 require 自动插 barrier）。
    // M-PERF1：csPlace pass 计时。
    // M14B1：restir 模式不布点不探针追踪（per-pixel 候选，探针 atlas 全程不
    // 参与），velocity prepass 与 CB 覆写保留（restir 读 probeDepth_/velocity_）。
    if (!restirMode_) {
        const bool ptPlace = passTimers_.begin(cmd, PassTimers::kPassPlace);
        nvrhi::ComputeState cstate;
        cstate.setPipeline(placePSO_).addBindingSet(placeSet_[probeParity_]);
        cmd->setComputeState(cstate);
        cmd->dispatch((probeBaseRes_ + 7u) / 8u, (probeBaseRes_ + 7u) / 8u, 1u);
        if (ptPlace) passTimers_.end(cmd, PassTimers::kPassPlace);
    }

    // ---- (2.5) M14C1：自适应 Mark → Spawn（仅 probe-adaptive 模式）----
    // Mark：每格位 16 个固定 Hammersley 采样点判「插值覆盖不足」（UE 判据，
    // 权重函数与 csGather 同口径）→ InterlockedMin mask（帧首 writeBuffer 清零，
    // CopyDest 起点纪律同 wc 表）。Spawn：mask 置位格位选最低置位采样点反投影
    // 写 atlas 预留区槽位 (x, res+y)，空槽 a=0（trace probe.w>0 判据黑写早退）。
    // trace.slang / traceLayout / traceSet 零改动（Q-C2A 结构保证）。
    if (probeAdaptiveMode_ && !restirMode_) {
        // mask 状态跟踪建立（一次性，wc 表 M11.2 同款纪律）：beginTracking
        // 缺失时 nvrhi 对该 buffer 无跟踪信息 → set require 的 CopyDest→UAV→SRV
        // 转换从未插 → Mark 的 InterlockedMin 写丢（spawn=0 收口根因 #3，实锤
        // DIAG-C5：Spawn 写通 + 读 mask 恒 0）。参数 = 当前态（首帧 = initialState
        // CopyDest）；跟踪建立后帧首 writeBuffer / Mark UAV / Spawn SRV 全自动。
        if (!probeAdaptiveMaskTracked_) {
            cmd->beginTrackingBufferState(adaptiveMask_, nvrhi::ResourceStates::CopyDest);
            probeAdaptiveMaskTracked_ = true;
        }
        // mask 帧首复位为「无失效」哨兵 0xffffffff（Mark 上一帧的 InterlockedMin
        // 残留必须复位）。⚠️ 不能清 0：Mark 用 InterlockedMin 收敛最小失效 idx，
        // min(0, x) = 0 恒成立 → 起始值 0 会把原子收敛永久压死在 0（收口根因
        // #4，DIAG-C6/C7 实锤：普通 store 可达 + atomic 恒 0 + DXIL emission
        // 正确）。UE 原型同口径（Mark 前置 MAXUINT 初始化）。
        {
            const std::vector<std::uint32_t> ffs(512, 0xffffffffu);
            cmd->writeBuffer(adaptiveMask_, ffs.data(), ffs.size() * 4);
        }
        {
            const bool ptMark = passTimers_.begin(cmd, PassTimers::kPassAdaptiveMark);
            nvrhi::ComputeState mstate;
            mstate.setPipeline(adaptiveMarkPSO_).addBindingSet(adaptiveMarkSet_[probeParity_]);
            cmd->setComputeState(mstate);
            cmd->dispatch(probeBaseRes_, probeBaseRes_, 4u);   // 16x16 组 = 每组 1 格位
            if (ptMark) passTimers_.end(cmd, PassTimers::kPassAdaptiveMark);
        }
        {
            const bool ptSpawn = passTimers_.begin(cmd, PassTimers::kPassAdaptiveSpawn);
            nvrhi::ComputeState sstate;
            sstate.setPipeline(adaptiveSpawnPSO_).addBindingSet(adaptiveSpawnSet_[probeParity_]);
            cmd->setComputeState(sstate);
            cmd->dispatch((probeBaseRes_ + 7u) / 8u, (probeBaseRes_ + 7u) / 8u, 4u);
            if (ptSpawn) passTimers_.end(cmd, PassTimers::kPassAdaptiveSpawn);
        }
        if (!probeAdaptiveLogged_) {
            nl::core::log::infoCh("scene", "probe-adaptive: active (res_eff=", probeBaseRes_,
                                  ", spawn budget=1 per tile, Hammersley16 mark, UE MIN 0.01)");
            probeAdaptiveLogged_ = true;
        }
    }

    // ---- (2.6) M14C1 诊断：place atlas level0 全精度回读 copy（--probe-place-readback）。
    // place/spawn 写完 → copy 进 staging（slot = parity），pollPlaceReadback 两帧后
    // map 落盘。UAV→CopySource 显式转换，copy 完转回 UAV——后续 trace set require
    // SRV 自动插 barrier 的基线行为不变（诊断代码零语义扰动）。
    if (!params.probePlaceReadback.empty() && probeAtlas_[probeParity_][0]) {
        // M14C2：vk staging 复用第 3 周期段错误（见 (1.1) 段注释）——readback
        // 基建限界 DX12-only，vk 清空路径 + notice，全部 copy/poll 块自动失效。
        if (probeDevice_->getGraphicsAPI() == nvrhi::GraphicsAPI::VULKAN) {
            if (!probeReadbackVkNotice_) {
                nl::core::log::infoCh("scene",
                    "--probe-place-readback: DX12-only (vk staging reuse segfault, see scene.cpp (1.1)); flag ignored");
                probeReadbackVkNotice_ = true;
            }
        } else {
        placeReadbackPath_ = params.probePlaceReadback;
        if (!placeReadbackStaging_[0][0]) {
            for (std::uint32_t level = 0; level < 4; ++level) {
                const nvrhi::TextureDesc ad = probeAtlas_[probeParity_][level]->getDesc();
                for (auto& st : placeReadbackStaging_) {
                    auto sDesc = nvrhi::TextureDesc()
                        .setWidth(ad.width).setHeight(ad.height)
                        .setFormat(ad.format).setDebugName("PlaceAtlasReadback");
                    sDesc.mipLevels = 1;
                    sDesc.arraySize = 1;
                    sDesc.sampleCount = 1;
                    st[level] = probeDevice_->createStagingTexture(sDesc, nvrhi::CpuAccessMode::Read);
                }
            }
        }
        bool allOk = true;
        for (std::uint32_t level = 0; level < 4; ++level)
            allOk = allOk && placeReadbackStaging_[probeParity_][level] != nullptr;
        if (allOk) {
            for (std::uint32_t level = 0; level < 4; ++level) {
                const nvrhi::TextureSubresourceSet mipSub(0, 1, 0, 1);
                cmd->setTextureState(probeAtlas_[probeParity_][level], mipSub,
                                     nvrhi::ResourceStates::CopySource);
                // 4 级是独立纹理（probeAtlas_[parity][level] 各 1 mip），不是单纹理
                // 的 mip 链——slice 全默认（mip 0），level 只当选纹理下标。
                cmd->copyTexture(placeReadbackStaging_[probeParity_][level],
                                 nvrhi::TextureSlice(),
                                 probeAtlas_[probeParity_][level], nvrhi::TextureSlice());
                cmd->setTextureState(probeAtlas_[probeParity_][level], mipSub,
                                     nvrhi::ResourceStates::UnorderedAccess);
            }
            ++placeReadbackSubmitted_;
        }
        }
    }

    // ---- (3) csTrace 探针追踪 dispatch（M10.1）：place atlas cur parity SRV ←
    // 刚写完 → irradiance atlas UAV 写；SRV↔UAV 转换由 trace set require 自动插。
    // TLAS 未就绪（无 RT / 无 fallback 几何）→ 一次性日志后跳过（probe-place
    // 的布点/点可视化不受影响，M10.0 行为保形；shadow 模式同口径降级）。
    // M14C1：adaptive 模式 dispatch 高度 ×2（预留区段 = 自适应探针；空槽
    // probe.w>0 判据黑写早退）——线程总数与 probe 模式恒等（Q-C3B 守恒面）。
    if (tlasReady_ && !restirMode_) {
        const std::uint32_t store = 10u;
        const std::uint32_t resRows = probeAdaptiveMode_ ? (probeBaseRes_ * 2u) : probeBaseRes_;
        // M-PERF1：csTraceProbe pass 计时。
        const bool ptTrace = passTimers_.begin(cmd, PassTimers::kPassTrace);
        nvrhi::ComputeState tstate;
        tstate.setPipeline(tracePSO_).addBindingSet(traceSet_[probeParity_]);
        cmd->setComputeState(tstate);
        cmd->dispatch(((probeBaseRes_ * store) + 7u) / 8u,
                      ((resRows * store) + 7u) / 8u, 4u);
        if (ptTrace) passTimers_.end(cmd, PassTimers::kPassTrace);

        // ---- (3.2) M14C3：spawn 探针级天空质量门（PLAN §11 拍板 A）----
        // trace 写完 spawn texel 的 miss 标记（a=0）→ fixup 统计每 spawn 探针
        // 100 texel 有效占比，< 0.4 → 清 place atlas spawn 槽 probe.w=0 →
        // gather 既有「probe.w<=0 权重 0」语义自动剔除（gather 零改动）。
        // 条件：adaptive + spawn 池开着 + fixup 旗标没关。nospawn 模式 spawn
        // 池本身关闭，fixup 无服务对象 → 跳过（保形门不受扰动）。probe/filter/
        // restir 模式 fixup 资源（adaptive guard 内）未创建 → 也必须跳过。
        if (probeAdaptiveMode_ && !params.probeAdaptiveNoSpawn
            && !params.probeSkyFixupOff) {
            const bool ptFixup = passTimers_.begin(cmd, PassTimers::kPassAdaptiveSkyFixup);
            nvrhi::ComputeState fstate;
            fstate.setPipeline(adaptiveSkyFixupPSO_).addBindingSet(adaptiveSkyFixupSet_[probeParity_]);
            cmd->setComputeState(fstate);
            cmd->dispatch((probeBaseRes_ + 7u) / 8u, (probeBaseRes_ + 7u) / 8u, 4u);
            if (ptFixup) passTimers_.end(cmd, PassTimers::kPassAdaptiveSkyFixup);
        }
    } else if (!probeTraceLogged_) {
        nl::core::log::infoCh("scene", "probe: TLAS not ready (no RT support or no fallback "
                            "geometry) -- probe tracing disabled");
        probeTraceLogged_ = true;
    }

    // ---- (3.1) M14C1 诊断：irradAtlas_[0..3] trace 输出回读 copy
    //（--probe-place-readback 复用 flag；slot = parity 环形防覆盖）。
    if (!placeReadbackPath_.empty() && irradAtlas_[0]) {
        if (!irradReadbackStaging_[0][0]) {
            for (std::uint32_t level = 0; level < 4; ++level) {
                const nvrhi::TextureDesc ad = irradAtlas_[level]->getDesc();
                for (auto& st : irradReadbackStaging_) {
                    auto sDesc = nvrhi::TextureDesc()
                        .setWidth(ad.width).setHeight(ad.height)
                        .setFormat(ad.format).setDebugName("IrradReadback");
                    sDesc.mipLevels = 1;
                    sDesc.arraySize = 1;
                    sDesc.sampleCount = 1;
                    st[level] = probeDevice_->createStagingTexture(sDesc, nvrhi::CpuAccessMode::Read);
                }
            }
        }
        bool irradOk = true;
        for (std::uint32_t level = 0; level < 4; ++level)
            irradOk = irradOk && irradReadbackStaging_[probeParity_][level] != nullptr;
        if (irradOk) {
            const nvrhi::TextureSubresourceSet oneMip(0, 1, 0, 1);
            for (std::uint32_t level = 0; level < 4; ++level) {
                cmd->setTextureState(irradAtlas_[level], oneMip, nvrhi::ResourceStates::CopySource);
                cmd->copyTexture(irradReadbackStaging_[probeParity_][level],
                                 nvrhi::TextureSlice(), irradAtlas_[level], nvrhi::TextureSlice());
                cmd->setTextureState(irradAtlas_[level], oneMip, nvrhi::ResourceStates::UnorderedAccess);
            }
            ++irradReadbackSubmitted_;
        }
    }
}

// ============================================================================
// M-CITY-LIT：--gi 城市链探针 GI（成员注释见 scene.hpp 城市段）。
// ensureCityGi：首帧惰性建资源（PSO/layout/CB/纹理/绑定集 + world cache 兜底
// 表）；视口变了整组帧尺寸资源释放重建（ensureProbeTargets 同款守卫）。
// ============================================================================
bool Scene::ensureCityGi(nvrhi::IDevice* device, std::uint32_t vpW, std::uint32_t vpH,
                         const FrameParams& params, std::string& outError) {
    if (cityGiActive_ && cityGiW_ == vpW && cityGiH_ == vpH) return true;
    if (!device) { outError = "city gi: device not captured"; return false; }

    // 视口变了：帧尺寸资源全部释放重建（CB/PSO/layout 不依赖视口，保留）。
    if (cityGiActive_) {
        probeDepth_ = nullptr;
        for (auto& row : probeAtlas_) for (auto& t : row) t = nullptr;
        probePrevDelta_ = nullptr;
        for (auto& t : irradAtlas_) t = nullptr;
        gatherLinear_ = nullptr;
        for (auto& s : placeSet_) s = nullptr;
        for (auto& s : traceSet_) s = nullptr;
        for (auto& s : gatherSet_) s = nullptr;
        // GIV2b Phase 2：filter 三组 set 绑定城市帧尺寸纹理，纹理重建必须同步
        // 重绑（悬空句柄 = dispatch 挂）。PSO/layout/filterCB_ 不依赖视口，保留。
        for (auto& s : filterSet_) s = nullptr;
        for (auto& s : filterSpatialSet_) s = nullptr;
        for (auto& s : filterSyncSet_) s = nullptr;
        // GIV2b P3：giDumpSet_ 绑定城市帧尺寸纹理，同款防悬空（drawGiDump 内
        // 按句柄失配重建，但显式清更直接）。
        giDumpSet_ = nullptr;
        giDumpSrc_ = nullptr;
        giDumpHdr_ = nullptr;
        // GIV2b 挂账清偿：cityVelSet_ 绑定 probeDepth_/velocity_ 帧尺寸纹理，
        // 同款防悬空；prev 矩阵随视口重建失效（新视口首帧 velocity=0）。
        cityVelSet_ = nullptr;
        cityVelHasPrev_ = false;
        cityGiActive_ = false;
        cityGiFirstFrame_ = true;
    }

    // ---- shader 加载（probe 模式同四张 CS；城市模式 initProbe 未跑 → 此处加载）。
    auto loadCs = [&](const char* artifact, nvrhi::ShaderHandle& out) -> bool {
        if (out) return true;
        const std::string path = nl::core::paths::shaderDir() + "/" + artifact +
                                 "." + shaderSuffix_;
        std::vector<std::uint8_t> blob;
        if (!readFileBytes(path.c_str(), blob)) {
            outError = std::string("city gi: failed to load ") + artifact;
            return false;
        }
        nvrhi::ShaderDesc desc;
        desc.setShaderType(nvrhi::ShaderType::Compute).setEntryName("main");
        out = device->createShader(desc, blob.data(), blob.size());
        if (!out) outError = std::string("city gi: createShader failed for ") + artifact;
        return out != nullptr;
    };
    if (!loadCs("probe.csplace", csPlace_) || !loadCs("probe_trace.cstrace", csTrace_) ||
        !loadCs("probe_gather.csgather", csGather_) ||
        !loadCs("probe_gather.csgathercompose", csGatherCompose_))
        return false;

    // ---- 布局（initProbe 同款三份；PSO 反射铁律：槽位与 shader 一致）。
    if (!placeLayout_) {
        nvrhi::BindingLayoutDesc pDesc;
        pDesc.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(3))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(4));
        placeLayout_ = device->createBindingLayout(pDesc);
        if (!placeLayout_) { outError = "city gi: place layout failed"; return false; }
    }
    if (!traceLayout_) {
        nvrhi::BindingLayoutDesc tDesc;
        tDesc.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
            .addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(4))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(5))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(6))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(3));
        traceLayout_ = device->createBindingLayout(tDesc);
        if (!traceLayout_) { outError = "city gi: trace layout failed"; return false; }
    }
    if (!gatherLayout_) {
        nvrhi::BindingLayoutDesc gDesc;
        gDesc.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0));
        for (std::uint32_t s = 0; s < 10; ++s)
            gDesc.addItem(nvrhi::BindingLayoutItem::Texture_SRV(s));
        gDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(0));
        gDesc.addItem(nvrhi::BindingLayoutItem::Texture_UAV(1));
        gatherLayout_ = device->createBindingLayout(gDesc);
        if (!gatherLayout_) { outError = "city gi: gather layout failed"; return false; }
    }

    // ---- PSO（initProbe 同款四条 compute pipeline）。
    auto makeCsPso = [&](nvrhi::ShaderHandle shader, nvrhi::BindingLayoutHandle layout,
                         nvrhi::ComputePipelineHandle& out, const char* name) -> bool {
        if (out) return true;
        nvrhi::ComputePipelineDesc cpDesc;
        cpDesc.setComputeShader(shader).addBindingLayout(layout);
        out = device->createComputePipeline(cpDesc);
        if (!out) outError = std::string("city gi: PSO failed for ") + name;
        return out != nullptr;
    };
    if (!makeCsPso(csPlace_, placeLayout_, placePSO_, "place") ||
        !makeCsPso(csTrace_, traceLayout_, tracePSO_, "trace") ||
        !makeCsPso(csGather_, gatherLayout_, gatherPSO_, "gather") ||
        !makeCsPso(csGatherCompose_, gatherLayout_, gatherComposePSO_, "gather-compose"))
        return false;

    // ---- volatile CB（尺寸照抄 initProbe：192 / 128 / 192；setMaxVersions(16)
    // 每帧全量覆写铁律）。
    auto makeCb = [&](nvrhi::BufferHandle& out, std::uint32_t bytes,
                      const char* name) -> bool {
        if (out) return true;
        nvrhi::BufferDesc d;
        d.byteSize = bytes;
        d.isConstantBuffer = true;
        d.isVolatile = true;
        d.maxVersions = 16;
        d.debugName = name;
        out = device->createBuffer(d);
        if (!out) outError = std::string("city gi: CB failed for ") + name;
        return out != nullptr;
    };
    if (!makeCb(probeCB_, 192, "CityGiPlaceConstants") ||
        !makeCb(traceCB_, 128, "CityGiTraceConstants") ||
        !makeCb(gatherCB_, 192, "CityGiGatherConstants"))
        return false;

    // ---- 帧尺寸纹理（创建态 SRV 与帧首 beginTracking 声明对齐，probe 同款铁律）。
    {
        nvrhi::TextureDesc d;
        d.width = vpW; d.height = vpH;
        d.format = nvrhi::Format::D32;
        d.isRenderTarget = true;   // 深度格式必须带 RT bind flag（E_INVALIDARG 0x80070057 实锤；
                                   // 城市链不做附件写入，仅 copy 目标 + SRV）
        d.initialState = nvrhi::ResourceStates::ShaderResource;
        d.keepInitialState = true;
        d.setClearValue(nvrhi::Color(1.0f));
        d.debugName = "CityGiProbeDepth";
        probeDepth_ = device->createTexture(d);
        if (!probeDepth_) { outError = "city gi: probe depth failed"; return false; }
    }
    for (std::uint32_t parity = 0; parity < 2; ++parity) {
        for (std::uint32_t level = 0; level < 4; ++level) {
            const std::uint32_t res_l = kCityGiBaseRes >> level;
            nvrhi::TextureDesc a;
            a.width = res_l; a.height = res_l;
            a.format = nvrhi::Format::RGBA32_FLOAT;
            a.isUAV = true;
            a.initialState = nvrhi::ResourceStates::ShaderResource;
            a.debugName = "CityGiProbeAtlas";
            probeAtlas_[parity][level] = device->createTexture(a);
            if (!probeAtlas_[parity][level]) { outError = "city gi: atlas failed"; return false; }
        }
    }
    {
        nvrhi::TextureDesc p;
        p.width = kCityGiBaseRes; p.height = kCityGiBaseRes;
        p.format = nvrhi::Format::RGBA32_FLOAT;
        p.isUAV = true;
        p.initialState = nvrhi::ResourceStates::ShaderResource;
        p.debugName = "CityGiPrevDelta";
        probePrevDelta_ = device->createTexture(p);
        if (!probePrevDelta_) { outError = "city gi: prevDelta failed"; return false; }
    }
    for (std::uint32_t level = 0; level < 4; ++level) {
        const std::uint32_t res_l = (kCityGiBaseRes >> level) * 10u;
        nvrhi::TextureDesc i;
        i.width = res_l; i.height = res_l;
        i.format = nvrhi::Format::RGBA16_FLOAT;
        i.isUAV = true;
        i.initialState = nvrhi::ResourceStates::ShaderResource;
        i.debugName = "CityGiIrradAtlas";
        irradAtlas_[level] = device->createTexture(i);
        if (!irradAtlas_[level]) { outError = "city gi: irrad atlas failed"; return false; }
    }
    {
        nvrhi::TextureDesc g;
        g.width = vpW; g.height = vpH;
        g.format = nvrhi::Format::RGBA16_FLOAT;
        g.isUAV = true;
        g.initialState = nvrhi::ResourceStates::ShaderResource;
        g.debugName = "CityGiGatherLinear";
        gatherLinear_ = device->createTexture(g);
        if (!gatherLinear_) { outError = "city gi: gather linear failed"; return false; }
    }

    // ---- world cache 兜底表：trace 布局 t5/t6 槽必须有有效句柄（城市链不走
    // bounce cache，CB gate 恒 0 → 内容不消费；initWorldCache 同款 desc）。
    if (!wcChecksums_ || !wcRadiance_) {
        auto makeDummy = [&](nvrhi::BufferHandle& out, std::uint32_t stride,
                             const char* name) -> bool {
            nvrhi::BufferDesc d;
            d.byteSize = kWcCapacity * stride;
            d.structStride = stride;
            d.canHaveUAVs = true;
            d.initialState = nvrhi::ResourceStates::CopyDest;
            d.keepInitialState = true;
            d.debugName = name;
            out = device->createBuffer(d);
            if (!out) outError = std::string("city gi: dummy wc failed for ") + name;
            return out != nullptr;
        };
        if (!makeDummy(wcChecksums_, 4, "CityGiWcChecksums") ||
            !makeDummy(wcRadiance_, 16, "CityGiWcRadiance"))
            return false;
    }

    // ---- 绑定集（probe 同款，纹理换成城市链句柄；TLAS = 城市自有 cityTlas_）。
    for (std::uint32_t parity = 0; parity < 2; ++parity) {
        {
            nvrhi::BindingSetDesc s;
            s.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, probeCB_))
             .addItem(nvrhi::BindingSetItem::Texture_SRV(0, probeDepth_))
             .addItem(nvrhi::BindingSetItem::Texture_SRV(1, velocity_));
            for (std::uint32_t level = 0; level < 4; ++level)
                s.addItem(nvrhi::BindingSetItem::Texture_UAV(level, probeAtlas_[parity][level]));
            s.addItem(nvrhi::BindingSetItem::Texture_UAV(4, probePrevDelta_));
            placeSet_[parity] = device->createBindingSet(s, placeLayout_);
            if (!placeSet_[parity]) { outError = "city gi: place set failed"; return false; }
        }
        {
            nvrhi::BindingSetDesc s;
            s.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, traceCB_));
            for (std::uint32_t level = 0; level < 4; ++level)
                s.addItem(nvrhi::BindingSetItem::Texture_SRV(level, probeAtlas_[parity][level]));
            s.addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(4, cityTlas_));
            s.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(5, wcChecksums_));
            s.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(6, wcRadiance_));
            for (std::uint32_t level = 0; level < 4; ++level)
                s.addItem(nvrhi::BindingSetItem::Texture_UAV(level, irradAtlas_[level]));
            traceSet_[parity] = device->createBindingSet(s, traceLayout_);
            if (!traceSet_[parity]) { outError = "city gi: trace set failed"; return false; }
        }
        {
            nvrhi::BindingSetDesc s;
            s.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, gatherCB_));
            for (std::uint32_t level = 0; level < 4; ++level)
                s.addItem(nvrhi::BindingSetItem::Texture_SRV(level, probeAtlas_[parity][level]));
            for (std::uint32_t level = 0; level < 4; ++level)
                s.addItem(nvrhi::BindingSetItem::Texture_SRV(4 + level, irradAtlas_[level]));
            s.addItem(nvrhi::BindingSetItem::Texture_SRV(8, probeDepth_));
            s.addItem(nvrhi::BindingSetItem::Texture_SRV(9, hdrSceneColor_));
            s.addItem(nvrhi::BindingSetItem::Texture_UAV(0, gatherLinear_));
            s.addItem(nvrhi::BindingSetItem::Texture_UAV(1, hdrSceneColor_));
            gatherSet_[parity] = device->createBindingSet(s, gatherLayout_);
            if (!gatherSet_[parity]) { outError = "city gi: gather set failed"; return false; }
        }
    }

    // ---- GIV2b Phase 2：S12 filter 链资源（city 版）。城市模式下成员
    // probeDepth_/gatherLinear_ 已是城市句柄（上方创建），三个 drawFilter*
    // 函数按成员名取纹理，直接复用；此处只补城市缺的资源：shader/布局/PSO
    // （initProbe 未跑）+ filterCB_（同左）+ 三组绑定集（绑定城市句柄）。
    // history0_/1_ 与 velocity_ 是 T0 帧尺寸共享资源（ensureRtTargets 建），
    // 两模式同源。缺省关（params.filterTemporal=false）= 整块不进 = 零新增资源。
    // 旗标关→开跨帧切换：惰建 if-null 守卫，首开帧补齐即可（PSO/CB/layout 不随
    // 旗标释放）。
    if (params.filterTemporal && history0_ && history1_ && velocity_) {
        if (!loadCs("filter_temporal.csfiltertemporal", csFilterTemporal_) ||
            !loadCs("filter_spatial.csfilterspatial", csFilterSpatial_) ||
            !loadCs("filter_spatial.csfiltersynchistory", csFilterSyncHistory_))
            return false;

        if (!filterLayout_) {
            nvrhi::BindingLayoutDesc fDesc;
            fDesc.setVisibility(nvrhi::ShaderType::All)
                .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
                .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0))
                .addItem(nvrhi::BindingLayoutItem::Texture_UAV(1));
            filterLayout_ = device->createBindingLayout(fDesc);
            if (!filterLayout_) { outError = "city gi: filter layout failed"; return false; }
        }
        if (!filterSpatialLayout_) {
            nvrhi::BindingLayoutDesc sDesc;
            sDesc.setVisibility(nvrhi::ShaderType::All)
                .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
                .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1))
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
                .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0));
            filterSpatialLayout_ = device->createBindingLayout(sDesc);
            if (!filterSpatialLayout_) { outError = "city gi: filter spatial layout failed"; return false; }
        }
        if (!filterSyncLayout_) {
            nvrhi::BindingLayoutDesc syDesc;
            syDesc.setVisibility(nvrhi::ShaderType::All)
                .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
                .addItem(nvrhi::BindingLayoutItem::Texture_UAV(1));
            filterSyncLayout_ = device->createBindingLayout(syDesc);
            if (!filterSyncLayout_) { outError = "city gi: filter sync layout failed"; return false; }
        }
        if (!filterCB_) {
            // initProbe 同款：FilterConstants 声明 48B，过量分配 64B（SSC §2.21）。
            nvrhi::BufferDesc fcbDesc;
            fcbDesc.byteSize = 64;
            fcbDesc.isConstantBuffer = true;
            fcbDesc.isVolatile = true;
            fcbDesc.maxVersions = 16;
            fcbDesc.debugName = "CityGiFilterConstants";
            filterCB_ = device->createBuffer(fcbDesc);
            if (!filterCB_) { outError = "city gi: filter CB failed"; return false; }
        }
        auto makeCityCsPso = [&](nvrhi::ShaderHandle shader, nvrhi::BindingLayoutHandle layout,
                                 nvrhi::ComputePipelineHandle& out) -> bool {
            if (out) return true;
            nvrhi::ComputePipelineDesc cpDesc;
            cpDesc.setComputeShader(shader).addBindingLayout(layout);
            out = device->createComputePipeline(cpDesc);
            return out != nullptr;
        };
        if (!makeCityCsPso(csFilterTemporal_, filterLayout_, filterPSO_) ||
            !makeCityCsPso(csFilterSpatial_, filterSpatialLayout_, filterSpatialPSO_) ||
            !makeCityCsPso(csFilterSyncHistory_, filterSyncLayout_, filterSyncPSO_)) {
            outError = "city gi: filter PSO failed";
            return false;
        }

        for (std::uint32_t parity = 0; parity < 2; ++parity) {
            if (!filterSet_[parity]) {
                // initProbe 同款（Q12-A）：t0 velocity + t1 history[read] + t2
                // probeDepth_（城市句柄）+ u0 gatherLinear_ + u1 history[write]。
                nvrhi::BindingSetDesc fsDesc;
                fsDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, filterCB_))
                      .addItem(nvrhi::BindingSetItem::Texture_SRV(0, velocity_))
                      .addItem(nvrhi::BindingSetItem::Texture_SRV(
                          1, parity == 0 ? history0_ : history1_))
                      .addItem(nvrhi::BindingSetItem::Texture_SRV(2, probeDepth_))
                      .addItem(nvrhi::BindingSetItem::Texture_UAV(0, gatherLinear_))
                      .addItem(nvrhi::BindingSetItem::Texture_UAV(
                          1, parity == 0 ? history1_ : history0_));
                filterSet_[parity] = device->createBindingSet(fsDesc, filterLayout_);
                if (!filterSet_[parity]) { outError = "city gi: filter set failed"; return false; }
            }
            const std::uint32_t spatialW = 1u - parity;
            if (!filterSpatialSet_[spatialW]) {
                // t0 = temporal write 侧 + t1 = probeDepth_（城市句柄）+ b1 = 城市
                // gatherCB_（深度选级阈值 = 城市尺度 {40,120,300}）。
                nvrhi::BindingSetDesc ssDesc;
                ssDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, filterCB_))
                      .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, gatherCB_))
                      .addItem(nvrhi::BindingSetItem::Texture_SRV(
                          0, spatialW == 0u ? history0_ : history1_))
                      .addItem(nvrhi::BindingSetItem::Texture_SRV(1, probeDepth_))
                      .addItem(nvrhi::BindingSetItem::Texture_UAV(0, gatherLinear_));
                filterSpatialSet_[spatialW] = device->createBindingSet(ssDesc, filterSpatialLayout_);
                if (!filterSpatialSet_[spatialW]) { outError = "city gi: filter spatial set failed"; return false; }
            }
            if (!filterSyncSet_[spatialW]) {
                nvrhi::BindingSetDesc sySetDesc;
                sySetDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, filterCB_))
                         .addItem(nvrhi::BindingSetItem::Texture_SRV(2, gatherLinear_))
                         .addItem(nvrhi::BindingSetItem::Texture_UAV(
                             1, spatialW == 0u ? history0_ : history1_));
                filterSyncSet_[spatialW] = device->createBindingSet(sySetDesc, filterSyncLayout_);
                if (!filterSyncSet_[spatialW]) { outError = "city gi: filter sync set failed"; return false; }
            }
        }
        // GIV2b 挂账清偿：城市 velocity prepass（compute 深度反投）。probe 的
        // raster prepass（vsVelocity/psVelocity 重画几何）依赖 visbuf 结构，
        // 城市全城重画成本高且城市静态 → velocity = 纯相机运动，compute 从
        // probeDepth_（= t0Depth_ 拷贝，runCityGi (1) 产物）反投即可；消费契约
        // 逐字段同构（velocity=curUV-prevUV、天空 0、首帧 prev=cur）。
        if (!loadCs("city_velocity.cscityvelocity", csCityVelocity_))
            return false;
        if (!cityVelLayout_) {
            nvrhi::BindingLayoutDesc vDesc;
            vDesc.setVisibility(nvrhi::ShaderType::All)
                .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
                .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0));
            cityVelLayout_ = device->createBindingLayout(vDesc);
            if (!cityVelLayout_) { outError = "city gi: velocity layout failed"; return false; }
        }
        if (!cityVelCB_) {
            // 144B volatile：[0..15] cur invViewProj / [16..31] prev viewProj /
            // [32..35] w,h（volatile CB 每帧全量铁律同款）。
            nvrhi::BufferDesc vcbDesc;
            vcbDesc.byteSize = 144;
            vcbDesc.isConstantBuffer = true;
            vcbDesc.isVolatile = true;
            vcbDesc.maxVersions = 16;
            vcbDesc.debugName = "CityVelocityConstants";
            cityVelCB_ = device->createBuffer(vcbDesc);
            if (!cityVelCB_) { outError = "city gi: velocity CB failed"; return false; }
        }
        if (!cityVelPSO_) {
            nvrhi::ComputePipelineDesc vcpDesc;
            vcpDesc.setComputeShader(csCityVelocity_).addBindingLayout(cityVelLayout_);
            cityVelPSO_ = device->createComputePipeline(vcpDesc);
            if (!cityVelPSO_) { outError = "city gi: velocity PSO failed"; return false; }
        }
        if (!cityVelSet_) {
            nvrhi::BindingSetDesc vsDesc;
            vsDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, cityVelCB_))
                  .addItem(nvrhi::BindingSetItem::Texture_SRV(0, probeDepth_))
                  .addItem(nvrhi::BindingSetItem::Texture_UAV(0, velocity_));
            cityVelSet_ = device->createBindingSet(vsDesc, cityVelLayout_);
            if (!cityVelSet_) { outError = "city gi: velocity set failed"; return false; }
        }
        if (!cityFilterLogged_) {
            nl::core::log::infoCh("scene", "city-gi: s12 filter chain wired (temporal->"
                                "spatial->sync, city probeDepth/gatherLinear, shared "
                                "history0/1 + velocity; velocity=0 => static reproject)");
            cityFilterLogged_ = true;
        }
    }

    // ---- GIV2b Phase 3：GI 分量直出（--filter-gi-dump）城市惰建。probe 的
    // initProbe 建 irradDump 三件套（shader/layout/PSO），城市模式未跑
    // initProbe → 此处同款补齐。与 filterTemporal 块独立门控：REF 跑法 =
    // --gi --filter-gi-dump（无 filter 链）。giDumpSet_ 在 drawGiDump 内按
    // gatherLinear_/hdrSceneColor_ 句柄失配自动重建（成员即城市纹理，
    // probe/city 每进程互斥无冲突）。
    if (params.filterGiDump && gatherLinear_ && hdrSceneColor_) {
        // drawGiDump 经 probeDevice_ 建绑定集（probe 模式专属成员，城市模式
        // initProbe 未跑 → 此处补；两模式每进程互斥无冲突）。
        probeDevice_ = device;
        if (!loadCs("probe_atlas_dump.csirraddump", csIrradDump_))
            return false;
        if (!irradDumpLayout_) {
            // initProbe 同款（t0 SRV 读 gatherLinear_ + u0 UAV 写 hdr，无 CB）。
            nvrhi::BindingLayoutDesc iDesc;
            iDesc.setVisibility(nvrhi::ShaderType::All)
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
                .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0));
            irradDumpLayout_ = device->createBindingLayout(iDesc);
            if (!irradDumpLayout_) { outError = "city gi: irrad dump layout failed"; return false; }
        }
        if (!irradDumpPSO_) {
            nvrhi::ComputePipelineDesc p;
            p.setComputeShader(csIrradDump_).addBindingLayout(irradDumpLayout_);
            irradDumpPSO_ = device->createComputePipeline(p);
            if (!irradDumpPSO_) { outError = "city gi: irrad dump PSO failed"; return false; }
        }
    }

    cityGiW_ = vpW;
    cityGiH_ = vpH;
    cityGiActive_ = true;
    cityGiFirstFrame_ = true;
    nl::core::log::infoCh("city-gi", "probe GI ready: baseRes=", kCityGiBaseRes,
                          " tlasInstances=", cityTlasInstanceCount_);
    return true;
}

// runCityGi：城市渲染完成后、presentTonemap 前调用。place→trace→gather→compose
// 四连；compose RMW hdrSceneColor_（probe gather 同款契约：presentTonemap 自己
// 转 SRV）。无 velocity prepass：probeDepth_ 由 t0Depth_（DepthWrite 永驻态）
// CopySource 瞬态拷贝；velocity 每帧清零（csPlace 的 prevUV 链路恒 no-op）。
bool Scene::runCityGi(nvrhi::ICommandList* cmd, const FrameParams& params,
                      const nvrhi::Viewport& viewport, std::string& outError) {
    if (!cityGiActive_ || !cityTlasReady_) return true;   // ensure 已报错，静默降级
    if (!probeDepth_ || !hdrSceneColor_ || !velocity_ || !t0Depth_) {
        outError = "city gi: frame targets missing";
        return false;
    }
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    const float vpW = viewport.maxX - viewport.minX;
    const float vpH = viewport.maxY - viewport.minY;
    const std::uint32_t res = kCityGiBaseRes;

    // ---- (1) 深度拷贝：t0Depth_ DepthWrite→CopySource 瞬态（readback 同款显式
    // 转换口径），probeDepth_ CopyDest→SRV（下帧声明的末态）。
    cmd->setTextureState(t0Depth_, allSub, nvrhi::ResourceStates::CopySource);
    cmd->setTextureState(probeDepth_, allSub, nvrhi::ResourceStates::CopyDest);
    cmd->copyTexture(probeDepth_, nvrhi::TextureSlice(), t0Depth_, nvrhi::TextureSlice());
    cmd->setTextureState(t0Depth_, allSub, nvrhi::ResourceStates::DepthWrite);
    cmd->setTextureState(probeDepth_, allSub, nvrhi::ResourceStates::ShaderResource);

    // ---- (2) velocity：filter 态 = compute 深度反投（GIV2b 挂账清偿——城市
    // 静态几何 → 纯相机运动速度，probe raster prepass 消费契约同构，移动相机
    // 时域重投影不再按静态画面 ghost）；非 filter 态维持清零（probe 帧首同款
    // 三步：RT 态 → clear → 回 SRV）。首帧 prev=cur → velocity=0（probe
    // probeFirstFrame_ 同款首帧契约）。
    nl::math::Mat4 vp{}, invVP{};
    {
        std::memcpy(vp.m, params.viewProj, sizeof(vp.m));
        invVP = nl::math::inverseMat4(vp);
        if (params.filterTemporal && cityVelPSO_ && cityVelSet_ && cityVelCB_) {
            float vcb[36] = {};
            std::memcpy(vcb, invVP.m, sizeof(invVP.m));
            std::memcpy(vcb + 16, cityVelHasPrev_ ? cityPrevViewProj_ : vp.m,
                        sizeof(vp.m));
            vcb[32] = vpW; vcb[33] = vpH;
            cmd->writeBuffer(cityVelCB_, vcb, sizeof(vcb));
            cmd->setTextureState(velocity_, allSub, nvrhi::ResourceStates::UnorderedAccess);
            nvrhi::ComputeState vstate;
            vstate.setPipeline(cityVelPSO_).addBindingSet(cityVelSet_);
            cmd->setComputeState(vstate);
            cmd->dispatch((std::uint32_t(vpW) + 7u) / 8u,
                          (std::uint32_t(vpH) + 7u) / 8u, 1u);
            cmd->setTextureState(velocity_, allSub, nvrhi::ResourceStates::ShaderResource);
            // 本帧矩阵转存为下帧 prev（须在本帧 CB 写完之后）。
            std::memcpy(cityPrevViewProj_, params.viewProj, sizeof(cityPrevViewProj_));
            cityVelHasPrev_ = true;
        } else {
            cmd->setTextureState(velocity_, allSub, nvrhi::ResourceStates::RenderTarget);
            cmd->clearTextureFloat(velocity_, allSub, nvrhi::Color(0.f, 0.f, 0.f, 0.f));
            cmd->setTextureState(velocity_, allSub, nvrhi::ResourceStates::ShaderResource);
        }
    }

    // ---- (3) probeCB_ 全量覆写（192B = 48 floats）：csPlace 只读 [0..23]。
    // vp/invVP 已在 (2) 抬升计算（city velocity 反投同源，免重复求逆）。
    float pcb[48] = {};
    {
        std::memcpy(pcb, invVP.m, sizeof(invVP.m));
        pcb[16] = params.eye[0];
        pcb[17] = params.eye[1];
        pcb[18] = params.eye[2];
        pcb[19] = params.projYScale;
        pcb[20] = vpW;
        pcb[21] = vpH;
        pcb[22] = static_cast<float>(res);
        pcb[23] = params.probeNormalOffset;
    }
    cmd->writeBuffer(probeCB_, pcb, sizeof(pcb));

    // ---- (4) traceCB_ 全量覆写（144B = 36 floats，initProbe 同布局）：灯 =
    // 城市天气太阳（weatherSunCol/weatherSunIntensity）；bounce/DIAG 全 0；
    // M-GIV2a [32..35] 终止门 = 0（旧语义，城市路径不启用缓存跨越终止）。
    // GIV2b P2 复验修正：tcb[18]/[19] = Q12-E 抖动开关/帧号（probe 路径同款
    // 口径：params.filterTemporal 门控 + s12Frame_ % 64 确定性帧号）。此前
    // 硬编码全 0 → 城市 trace 每帧确定性相同 → 时域累积恒等于直通（ON/OFF
    // 截图 byte 一致，--city-filter 验收尺失效）。缺省关 = 基线零漂（保形
    // 硬边界同 probe：非 filter 态抖动分支整块不执行）。城市/probe 每进程
    // 互斥，s12Frame_ 复用安全（16115 重置点同样互斥成立）。
    {
        float tcb[36] = {};
        tcb[0] = params.lightDir[0]; tcb[1] = params.lightDir[1]; tcb[2] = params.lightDir[2];
        tcb[4] = params.weatherSunCol[0]; tcb[5] = params.weatherSunCol[1];
        tcb[6] = params.weatherSunCol[2];
        tcb[7] = 2.5f * params.weatherSunIntensity;
        tcb[8] = 0.45f; tcb[9] = 0.39f; tcb[10] = 0.30f;    // 统一暖灰 albedo（M10.1 口径）
        tcb[11] = params.lightDir[3];                        // ambient
        tcb[12] = 0.01f; tcb[13] = 50.0f;                    // shadow bias / tMax
        tcb[14] = static_cast<float>(res); tcb[15] = 8.0f;   // baseRes / octRes
        tcb[20] = params.weatherZenith[0]; tcb[21] = params.weatherZenith[1];
        tcb[22] = params.weatherZenith[2];
        tcb[24] = params.weatherHorizon[0]; tcb[25] = params.weatherHorizon[1];
        tcb[26] = params.weatherHorizon[2];
        tcb[28] = params.weatherFogDensity; tcb[29] = params.weatherFogHeight;
        tcb[18] = params.filterTemporal ? 1.0f : 0.0f;       // z = Q12-E 抖动（仅 filter 态）
        tcb[19] = static_cast<float>(s12Frame_ % 64u);       // w = 确定性帧号
        cmd->writeBuffer(traceCB_, tcb, sizeof(tcb));
        ++s12Frame_;
        static bool cityJitterLogged = false;
        if (!cityJitterLogged && tcb[18] > 0.5f) {
            nl::core::log::infoCh("scene", "giv2b: city trace jitter enabled (frame seed=",
                                  tcb[19], ", GIV2b P2, temporal convergence needed)");
            cityJitterLogged = true;
        }
    }

    // ---- (5) gatherCB_ 全量覆写（192B = 48 floats）：深度选级阈值城市尺度
    // {20,50,120}（缺省 {3,5,7} 是小模型机位）；skyBg=0（城市自有天穹 pass）。
    float gcb[48] = {};
    {
        nl::math::Mat4 vp{};
        std::memcpy(vp.m, params.viewProj, sizeof(vp.m));
        const nl::math::Mat4 invVP = nl::math::inverseMat4(vp);
        std::memcpy(gcb, invVP.m, sizeof(invVP.m));
        gcb[16] = params.eye[0];
        gcb[17] = params.eye[1];
        gcb[18] = params.eye[2];
        gcb[20] = static_cast<float>(res);
        gcb[21] = vpW;
        gcb[22] = vpH;
        gcb[23] = 8.0f;
        gcb[24] = 0.45f; gcb[25] = 0.39f; gcb[26] = 0.30f;
        gcb[27] = 0.01f;
        gcb[28] = 40.0f; gcb[29] = 120.0f; gcb[30] = 300.0f;  // Q13-1 城市尺度分段（首版 {20,50,120} 在 dist 200+ 机位下全落 L3 出马赛克）
        gcb[31] = 0.0f;                                      // skyBg 关（城市天穹 pass 直出）
        gcb[32] = params.weatherZenith[0]; gcb[33] = params.weatherZenith[1];
        gcb[34] = params.weatherZenith[2];
        gcb[36] = params.weatherHorizon[0]; gcb[37] = params.weatherHorizon[1];
        gcb[38] = params.weatherHorizon[2];
        gcb[40] = params.weatherFogDensity; gcb[41] = params.weatherFogHeight;
    }
    cmd->writeBuffer(gatherCB_, gcb, sizeof(gcb));

    // ---- (6) 帧首状态声明（跨帧契约：上一帧末态；跨命令列表 tracking 必须每帧重建）。
    // GIV2b P2 修正：prevDelta 契约对齐 probe 路径（帧首 SRV；csPlace 写 UAV 后
    // 显式转回 SRV 收尾）。旧口径帧首声明 UAV 与创建态 SRV 首帧错位——DX12 调试层
    // ECL 挂（CityGiPrevDelta barrier layout UAV vs expected SRV，--gi 一帧即现）。
    for (std::uint32_t level = 0; level < 4; ++level)
        cmd->beginTrackingTextureState(probeAtlas_[cityGiParity_][level], allSub,
                                       nvrhi::ResourceStates::ShaderResource);
    cmd->beginTrackingTextureState(probePrevDelta_, allSub,
                                   nvrhi::ResourceStates::ShaderResource);
    for (std::uint32_t level = 0; level < 4; ++level)
        cmd->beginTrackingTextureState(irradAtlas_[level], allSub,
                                       nvrhi::ResourceStates::ShaderResource);
    cmd->beginTrackingTextureState(gatherLinear_, allSub,
                                   cityGiFirstFrame_ ? nvrhi::ResourceStates::ShaderResource
                                                     : nvrhi::ResourceStates::UnorderedAccess);
    cityGiFirstFrame_ = false;

    // ---- (7) csPlace dispatch。
    nvrhi::ComputeState cstate;
    cstate.setPipeline(placePSO_).addBindingSet(placeSet_[cityGiParity_]);
    cmd->setComputeState(cstate);
    cmd->dispatch((res + 7u) / 8u, (res + 7u) / 8u, 1u);

    // GIV2b P2：prevDelta UAV→SRV 收尾（probe drawProbeGather 同款契约——
    // 帧末 SRV = 下帧帧首声明，首帧创建态 SRV 也闭合）。
    cmd->setTextureState(probePrevDelta_, allSub, nvrhi::ResourceStates::ShaderResource);

    // ---- (8) csTrace dispatch（10×10 八面体格：res*10 线程² × 4 级）。
    nvrhi::ComputeState tstate;
    tstate.setPipeline(tracePSO_).addBindingSet(traceSet_[cityGiParity_]);
    cmd->setComputeState(tstate);
    const std::uint32_t store = 10u;
    cmd->dispatch(((res * store) + 7u) / 8u, ((res * store) + 7u) / 8u, 4u);

    // ---- (9) csGather dispatch（全屏 8×8 线程组）。
    nvrhi::ComputeState gstate;
    gstate.setPipeline(gatherPSO_).addBindingSet(gatherSet_[cityGiParity_]);
    cmd->setComputeState(gstate);
    cmd->dispatch((std::uint32_t(vpW) + 7u) / 8u, (std::uint32_t(vpH) + 7u) / 8u, 1u);

    // ---- (9.5) GIV2b Phase 2：S12 filter 链接进城市路径（判定 3=A）。插在
    // csGather 与 csGatherCompose 之间（probe 链 1.5 节同款位置），三个 pass
    // 复用 probe 的 drawFilter* 函数（城市模式下成员 probeDepth_/gatherLinear_
    // 即城市句柄，函数按成员名取纹理）。旗标关（缺省）= 整块不进 = 基线零漂。
    // 口径注意：城市链无 velocity prepass，velocity_ 恒 0（本函数 (2) 清零）→
    // 时域重投影按静态画面处理；验收尺用固定机位（相机移动会 ghost，挂账）。
    if (params.filterTemporal) {
        std::string fErr;
        if (!drawFilterTemporal(cmd, viewport, params, fErr))
            nl::core::log::deviceError("filter-temporal(city)", fErr);
        // spatial 恒 dispatch（shader 内 g_flags.z 门控 = 关时 pass-through），
        // history ping-pong 末态逐帧连续（probe 链同款）。
        if (!drawFilterSpatial(cmd, viewport, params, fErr))
            nl::core::log::deviceError("filter-spatial(city)", fErr);
        if (params.filterSync && !drawFilterSyncHistory(cmd, viewport, params, fErr))
            nl::core::log::deviceError("filter-sync(city)", fErr);
    }

    // ---- (10) csGatherCompose：hdr RenderTarget（城市渲染刚写完）→ UAV RMW。
    cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    // GIV2b Phase 3：S12 M12.0 同款验收分支（默认关）——合成图对拍口径失真
    //（城市合成图 GI ambient 占比小，MAE 比值放大失真）→ GI 分量直出对拍。
    // 复用 probe 的 drawGiDump（城市模式成员 gatherLinear_ 即城市纹理，
    // giDumpSet_ 按成员名重建，probe/city 每进程互斥无冲突）；缺省走 compose
    // 块一字不动（T5 保形硬边界同 probe (2)）。
    if (params.filterGiDump) {
        std::string gdErr;
        if (!drawGiDump(cmd, viewport, gdErr))
            nl::core::log::deviceError("gi-dump(city)", gdErr);
    } else
    {
        nvrhi::ComputeState pstate;
        pstate.setPipeline(gatherComposePSO_).addBindingSet(gatherSet_[cityGiParity_]);
        cmd->setComputeState(pstate);
        cmd->dispatch((std::uint32_t(vpW) + 7u) / 8u, (std::uint32_t(vpH) + 7u) / 8u, 1u);
    }

    cityGiParity_ ^= 1u;
    return true;
}

// M10.2：final gather（drawProbeFrame 之后、presentTonemap 之前）。csGather 写
// gatherLinear_ → csGatherCompose 同纹理 RMW hdrSceneColor_。hdr 当前态 =
// RenderTarget（matResolve 刚写完，同帧顺序明确），显式 setTextureState 转
// UAV（beginHdrSceneTarget 之后帧内状态已知，presentTonemap 2225 行同款显式
// 转换口径）；presentTonemap 自己再转回 SRV（barrier 落盘）。gatherLinear_
// 创建态 SRV 与帧首声明对齐（hdrSceneColor_ 同款铁律），UAV↔SRV 由 set
// require 自动插。tlasReady_ 未就绪（trace 跳过、irrad 全 0）→ 整段跳过 =
// 纯直光 + ambient 置零的降级画面（log 一次性锚）。
bool Scene::drawProbeGather(nvrhi::ICommandList* cmd, const nvrhi::Viewport& viewport,
                            const FrameParams& params, std::string& outError) {
    if (!probe_ || probeFailed_ || !tlasReady_) {
        if (!probeGatherLogged_ && probe_ && !tlasReady_)
            nl::core::log::infoCh("scene", "probe: gather disabled (TLAS not ready, pure "
                                "direct light + no ambient this frame)");
        probeGatherLogged_ = true;
        return true;
    }
    if (!gatherSet_[probeParity_] || !gatherPSO_ || !gatherComposePSO_) {
        outError = "probe gather: set/pipeline missing";
        return false;
    }
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    const float vpW = viewport.maxX - viewport.minX;
    const float vpH = viewport.maxY - viewport.minY;

    // gather 态跳过 drawProbeDots → prevDelta 的 UAV→SRV 收尾转换（原来靠 dots
    // set require）没有执行点 → 这里显式补（当前态 UAV = csPlace 刚写完），保持
    // 「帧首声明 SRV」的跨帧契约。
    cmd->setTextureState(probePrevDelta_, allSub, nvrhi::ResourceStates::ShaderResource);

    // ---- (1) csGather：gatherLinear_ 帧首状态声明 = **上一帧末态 UAV**
    //（csGather UAV 写 + compose UAV 读，帧末停留 UAV；首帧 = 创建态 UAV……
    // 创建态是 ShaderResource？——不是：声明必须如实，首帧也走 UAV（NVRHI
    // keepInitialState 缺省下创建态 SRV，但首帧 dispatch require UAV 会插
    // SRV→UAV barrier，声明 UAV 会错）。创建态 SRV + 帧首声明分支：
    // 首帧 SRV / 后续帧 UAV。
    cmd->beginTrackingTextureState(gatherLinear_, allSub,
                                   probeGatherFirst_ ? nvrhi::ResourceStates::ShaderResource
                                                     : nvrhi::ResourceStates::UnorderedAccess);
    probeGatherFirst_ = false;
    {
        // M-PERF1：csGather pass 计时。
        const bool ptGather = passTimers_.begin(cmd, PassTimers::kPassGather);
        nvrhi::ComputeState cstate;
        cstate.setPipeline(gatherPSO_).addBindingSet(gatherSet_[probeParity_]);
        cmd->setComputeState(cstate);
        cmd->dispatch((std::uint32_t(vpW) + 7u) / 8u, (std::uint32_t(vpH) + 7u) / 8u, 1u);
        if (ptGather) passTimers_.end(cmd, PassTimers::kPassGather);
    }

    // ---- (1.4b) M14C1 诊断：gatherLinear_（csGather 原始输出，RGBA16F）回读
    // copy——compose/tonemap 链非线性变换会污染 diag PNG 测量，全精度对拍必须
    // 读本纹理。UAV→CopySource→copy→UAV，slot = parity 同 place readback。
    if (!placeReadbackPath_.empty() && gatherLinear_) {
        if (!gatherReadbackStaging_[0]) {
            const nvrhi::TextureDesc gd = gatherLinear_->getDesc();
            for (auto& st : gatherReadbackStaging_) {
                auto sDesc = nvrhi::TextureDesc()
                    .setWidth(gd.width).setHeight(gd.height)
                    .setFormat(gd.format).setDebugName("GatherLinearReadback");
                sDesc.mipLevels = 1;
                sDesc.arraySize = 1;
                sDesc.sampleCount = 1;
                st = probeDevice_->createStagingTexture(sDesc, nvrhi::CpuAccessMode::Read);
            }
        }
        if (gatherReadbackStaging_[probeParity_]) {
            const nvrhi::TextureSubresourceSet gSub(0, 1, 0, 1);
            cmd->setTextureState(gatherLinear_, gSub, nvrhi::ResourceStates::CopySource);
            cmd->copyTexture(gatherReadbackStaging_[probeParity_], nvrhi::TextureSlice(),
                             gatherLinear_, nvrhi::TextureSlice());
            cmd->setTextureState(gatherLinear_, gSub, nvrhi::ResourceStates::UnorderedAccess);
            ++gatherReadbackSubmitted_;
        }
    }

    // ---- (1.5) S12 M12.0（T5 保形硬边界）：仅 filter 态在 csGather 与
    // csGatherCompose 之间插入时域累积——它把 gatherLinear_ 原地换成累积 GI，
    // compose 的绑定 / 执行顺序 / shader 全部一字不动（M11.1 冻结基线实锤）。
    // 时间层关闭时仍走同一 dispatch（shader 内退化成「纯当前帧」），保证
    // history ping-pong 的状态机逐帧连续，不产生跨帧末态空窗。
    if (params.filterTemporal) {
        std::string fErr;
        if (!drawFilterTemporal(cmd, viewport, params, fErr))
            nl::core::log::deviceError("filter-temporal", fErr);
        // ---- (1.6) S12 M12.1（Q12-C A）：时间层之后、compose 之前插空间层。
        // 本 pass 始终 dispatch（shader 内 g_flags.z 门控）→ 空间层关时是
        // pass-through，M12.0 的 gatherLinear_ 末态逐值不变、验收尺子沿用。
        if (!drawFilterSpatial(cmd, viewport, params, fErr))
            nl::core::log::deviceError("filter-spatial", fErr);
        // ---- (1.7) GIV2b（判定 1=A）：spatial 之后、compose 之前并轨——空间输出
        // 写回 history[write] + lumDelta 自适应。params.filterSync 缺省关 = 一行
        // 不执行（S12 基线零漂）；与 spatial 不同，本 pass 只在开时 dispatch。
        if (params.filterSync) {
            if (!drawFilterSyncHistory(cmd, viewport, params, fErr))
                nl::core::log::deviceError("filter-sync", fErr);
        }
    }

    // ---- (2) csGatherCompose：hdr RenderTarget（matResolve 刚写完）→ UAV RMW。
    // place atlas cur parity / irrad atlas 的 SRV 态来自 drawProbeFrame 帧首声明
    //（写完 UAV 后 require SRV 自动回插 barrier）。
    cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    // S12 M12.0 验收分支（默认关）：合成图结构性读不到 GI 变化 → 直出累积 GI。
    // 非验收路径的 compose 块在 else 后一字不动（T5 保形硬边界）。
    if (params.filterGiDump) {
        std::string gdErr;
        if (!drawGiDump(cmd, viewport, gdErr))
            nl::core::log::deviceError("gi-dump", gdErr);
    } else
    {
        // M-PERF1：csGatherCompose pass 计时（--filter-gi-dump 验收分支不计时）。
        const bool ptCompose = passTimers_.begin(cmd, PassTimers::kPassGatherCompose);
        nvrhi::ComputeState cstate;
        cstate.setPipeline(gatherComposePSO_).addBindingSet(gatherSet_[probeParity_]);
        cmd->setComputeState(cstate);
        cmd->dispatch((std::uint32_t(vpW) + 7u) / 8u, (std::uint32_t(vpH) + 7u) / 8u, 1u);
        if (ptCompose) passTimers_.end(cmd, PassTimers::kPassGatherCompose);
    }
    // ---- (2.1) M14C1 诊断：hdrSceneColor_（compose 末态 = 直光 enc + gather）
    // 回读 copy，落 <path>.hdr——PNG 层测量被 compose/tonemap 非线性链污染，
    // 直光 enc 是否模式相关只能在此层判定。
    if (!placeReadbackPath_.empty() && hdrSceneColor_) {
        if (!hdrReadbackStaging_[0]) {
            const nvrhi::TextureDesc hd = hdrSceneColor_->getDesc();
            for (auto& st : hdrReadbackStaging_) {
                auto sDesc = nvrhi::TextureDesc()
                    .setWidth(hd.width).setHeight(hd.height)
                    .setFormat(hd.format).setDebugName("HdrReadback");
                sDesc.mipLevels = 1;
                sDesc.arraySize = 1;
                sDesc.sampleCount = 1;
                st = probeDevice_->createStagingTexture(sDesc, nvrhi::CpuAccessMode::Read);
            }
        }
        if (hdrReadbackStaging_[probeParity_]) {
            cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::CopySource);
            cmd->copyTexture(hdrReadbackStaging_[probeParity_], nvrhi::TextureSlice(),
                             hdrSceneColor_, nvrhi::TextureSlice());
            cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::UnorderedAccess);
            ++hdrReadbackSubmitted_;
        }
    }
    if (!probeGatherLogged_) {
        nl::core::log::infoCh("scene", "probe: gather active (depth-banded cascade levels, "
                            "UE bilinear corner x plane-depth weights, ambient "
                            "replaced by gather)");
        probeGatherLogged_ = true;
    }
    return true;
}

// ---- M14B1（S14-B）：ReSTIR GI 两 pass（restir.slang，Q-B1~B3 拍板）----
// 调用点 = matResolve 之后、presentTonemap 之前（gather 同槽）；复用 probe 链
// probeDepth_ / velocity_ / TLAS / 世界缓存。reservoirA/B 固定角色跨帧 ping-pong
// （pass1 读 A 写 B，pass2 读 B 写 A），keepInitialState UAV 口径（indirectArgs_
// 同款：NVRHI 状态跟踪跨列表不持久）。
bool Scene::drawRestirFrame(nvrhi::ICommandList* cmd, const nvrhi::Viewport& viewport,
                            const FrameParams& params, std::string& outError) {
    if (!probe_ || probeFailed_ || !tlasReady_ || !hdrSceneColor_) {
        if (!restirLogged_ && probe_ && !tlasReady_)
            nl::core::log::infoCh("scene", "restir: disabled (TLAS not ready, pure "
                                "direct light this frame)");
        restirLogged_ = true;
        return true;
    }
    if (restirFailed_) return true;

    nvrhi::IDevice* device = cmd->getDevice();
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    const float vpW = viewport.maxX - viewport.minX;
    const float vpH = viewport.maxY - viewport.minY;
    const std::uint32_t rw = std::uint32_t(vpW);
    const std::uint32_t rh = std::uint32_t(vpH);

    // ---- 懒建（视口变化重建 reservoir，probe atlas 懒建同款口径）。
    if (!restirReady_ || restirResW_ != rw || restirResH_ != rh) {
        auto restirPath = [this](const char* artifact) {
            // B1 双层解析（M-PKG0）：不再直读 NL_SHADER_DIR 宏——M-PKG0 把该宏迁到
            // nl_core PRIVATE 后 nl_renderer 侧看不见（首次全量编译炸出的主仓遗留）。
            return nl::core::paths::shaderDir() + "/" + artifact + "." + shaderSuffix_;
        };
        auto loadRestirShader = [&](const char* artifact, nvrhi::ShaderHandle& out) -> bool {
            std::vector<std::uint8_t> blob;
            if (!readFileBytes(restirPath(artifact).c_str(), blob)) {
                outError = std::string("failed to load shader ") + artifact;
                return false;
            }
            nvrhi::ShaderDesc desc;
            desc.setShaderType(nvrhi::ShaderType::Compute).setEntryName("main");  // §2.4
            out = device->createShader(desc, blob.data(), blob.size());
            return out != nullptr;
        };
        if (!loadRestirShader("restir.cstemporal", csRestirTemporal_) ||
            !loadRestirShader("restir.csspatial", csRestirSpatial_)) {
            nl::core::log::deviceError("restir", outError);
            restirFailed_ = true;
            return true;
        }

        // restirCB_（volatile 160B；shader 声明 9×float4 = 144B，过量分配防
        // dxc Size 耦合——filterCB_ 同款纪律）。
        nvrhi::BufferDesc rcbDesc;
        rcbDesc.byteSize = 160;
        rcbDesc.isConstantBuffer = true;
        rcbDesc.isVolatile = true;
        rcbDesc.maxVersions = 16;
        rcbDesc.debugName = "RestirConstants";
        restirCB_ = device->createBuffer(rcbDesc);

        // reservoir 双缓冲（64B/项 × w×h）：跨帧复用 → keepInitialState UAV。
        nvrhi::BufferDesc resDesc;
        resDesc.byteSize = 64 * rw * rh;
        resDesc.structStride = 64;
        resDesc.canHaveUAVs = true;
        resDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
        resDesc.keepInitialState = true;
        resDesc.debugName = "RestirReservoirA";
        reservoirA_ = device->createBuffer(resDesc);
        resDesc.debugName = "RestirReservoirB";
        reservoirB_ = device->createBuffer(resDesc);

        // 布局：b0 + t0..t5（t2=TLAS / t3,t4=SSBO）+ u0..u2（u0,u1=SSBO）。
        // 类型逐槽照 traceLayout_ 口径：AS 走 RayTracingAccelStruct、结构化缓冲走
        // StructuredBuffer_*——Texture_* 类型错配在 DX12 恰好容错、Vulkan 直接
        // device lost（M14B1 实测教训）。
        nvrhi::BindingLayoutDesc rlDesc;
        rlDesc.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
            .addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(2))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(3))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(4))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(5))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(0))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(2));
        restirLayout_ = device->createBindingLayout(rlDesc);

        nvrhi::BindingSetDesc rsDesc;
        rsDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, restirCB_));
        rsDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(0, probeDepth_));
        rsDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(1, velocity_));
        rsDesc.addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(2, tlas_));
        rsDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(3, wcChecksums_));
        rsDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(4, wcRadiance_));
        rsDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(5, hdrSceneColor_));
        rsDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(0, reservoirA_));
        rsDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(1, reservoirB_));
        rsDesc.addItem(nvrhi::BindingSetItem::Texture_UAV(2, hdrSceneColor_));
        restirSet_ = device->createBindingSet(rsDesc, restirLayout_);

        { nvrhi::ComputePipelineDesc p; p.setComputeShader(csRestirTemporal_)
            .addBindingLayout(restirLayout_);
          restirPSOTemporal_ = device->createComputePipeline(p); }
        { nvrhi::ComputePipelineDesc p; p.setComputeShader(csRestirSpatial_)
            .addBindingLayout(restirLayout_);
          restirPSOSpatial_ = device->createComputePipeline(p); }

        if (!restirCB_ || !reservoirA_ || !reservoirB_ || !restirSet_
            || !restirPSOTemporal_ || !restirPSOSpatial_) {
            outError = "restir: resource creation failed";
            nl::core::log::deviceError("restir", outError);
            restirFailed_ = true;
            return true;
        }
        restirResW_ = rw;
        restirResH_ = rh;
        restirReady_ = true;
        nl::core::log::infoCh("scene", "restir: ready (reservoir 64B x ", rw, "x", rh,
                            " x2, Q-B3 ping-pong; M=1 + temporal/spatial reuse)");
    }

    // ---- restirCB_ 每帧全量覆写（40 float）：[0..15] invViewProj /
    // [16..19] 灯向 / [20..23] 灯色·强度 / [24..27] albedo·ambient /
    // [28..31] bias·tMax·W·H / [32..35] cacheOn·radius·cap·frame /
    // [36..38] eye。灯参数与 traceCB_/gatherCB_ 同源（2.5×ls，--probe-light-scale）。
    {
        nl::math::Mat4 vp{};
        std::memcpy(vp.m, params.viewProj, sizeof(vp.m));
        const nl::math::Mat4 invVP = nl::math::inverseMat4(vp);
        float rcb[40] = {};
        std::memcpy(rcb, invVP.m, sizeof(invVP.m));
        const float ls = params.probeLightScale;
        rcb[16] = params.lightDir[0];
        rcb[17] = params.lightDir[1];
        rcb[18] = params.lightDir[2];
        rcb[20] = 1.0f; rcb[21] = 1.0f; rcb[22] = 1.0f;
        rcb[23] = 2.5f * ls;
        rcb[24] = 0.45f; rcb[25] = 0.39f; rcb[26] = 0.30f;   // albedo 暖灰（同 traceCB）
        rcb[27] = 0.01f;                                     // ambient（同 traceCB .a）
        rcb[28] = 0.01f;                                     // shadowBias（M9.1 同值）
        rcb[29] = 50.0f;                                     // shadowTMax（M9.1 同值）
        rcb[30] = vpW;
        rcb[31] = vpH;
        rcb[32] = (params.probeCacheBounce || cacheFrame_ > 0) ? 1.0f : 0.0f;
        rcb[33] = 30.0f;                                     // spatial radius px（bevy 口径）
        rcb[34] = 20.0f;                                     // confidence cap（B2 调参面）
        rcb[35] = static_cast<float>(cacheFrame_ % 64u);     // 确定性帧号
        rcb[36] = params.eye[0];
        rcb[37] = params.eye[1];
        rcb[38] = params.eye[2];
        rcb[39] = 0.5f;   // B2 misLambda cap（M14B2；调参面留 M14C1 拍板再接参数）
        cmd->writeBuffer(restirCB_, rcb, sizeof(rcb));
    }

    // ---- pass1 csRestirTemporal（读 A 上帧末态 → 写 B）：reservoir 帧初态 =
    // 上一帧末态 UAV（keepInitialState，首帧即创建态，无 SRV 分支问题）。
    {
        const bool ptRestir = passTimers_.begin(cmd, PassTimers::kPassRestirTemporal);
        nvrhi::ComputeState cstate;
        cstate.setPipeline(restirPSOTemporal_).addBindingSet(restirSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((rw + 7u) / 8u, (rh + 7u) / 8u, 1u);
        if (ptRestir) passTimers_.end(cmd, PassTimers::kPassRestirTemporal);
    }

    // ---- pass2 csRestirSpatial（读 B → 写 A + hdr RMW）：hdr 当前态 =
    // RenderTarget（matResolve 刚写完）→ 显式转 UAV（drawProbeGather 4010 行
    // 同款口径）；presentTonemap 自己转回 SRV。
    cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    {
        const bool ptRestir = passTimers_.begin(cmd, PassTimers::kPassRestirSpatial);
        nvrhi::ComputeState cstate;
        cstate.setPipeline(restirPSOSpatial_).addBindingSet(restirSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((rw + 7u) / 8u, (rh + 7u) / 8u, 1u);
        if (ptRestir) passTimers_.end(cmd, PassTimers::kPassRestirSpatial);
    }
    if (!restirLogged_) {
        nl::core::log::infoCh("scene", "restir: active (M=1 cosine candidate + temporal "
                            "+ spatial reuse, cache bounce direct + fallback)");
        restirLogged_ = true;
    }
    return true;
}

// ---- S12 M12.0 验收：GI 分量直出（M11.2 方法论，复用 irrad dump 管线）----
// 为什么需要：本凸体+纯天空场景中 csGather 只采外法线方向 texel（该方向恒
// miss → 天空渐变），合成图结构性读不到 GI 帧间变化；M11.2 已用
// --probe-atlas-dump 直出绕过同一问题。这里把「累积后的 gatherLinear_」
// 直出，作为时间累积 ON/OFF 自比的真正对象。
// 复用 csIrradDump（t0 SRV + u0 UAV，无 CB）+ irradDumpLayout_/irradDumpPSO_，
// 零新增 shader / PSO / RT；只是 set 的 t0 从 irradAtlas_[0] 换成 gatherLinear_。
bool Scene::drawGiDump(nvrhi::ICommandList* cmd, const nvrhi::Viewport& viewport,
                       std::string& outError) {
    if (!irradDumpPSO_ || !gatherLinear_ || !hdrSceneColor_) {
        outError = "gi dump: pipeline/texture missing"; return false;
    }
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    if (!giDumpSet_ || giDumpSrc_ != gatherLinear_ || giDumpHdr_ != hdrSceneColor_) {
        nvrhi::BindingSetDesc d;
        d.addItem(nvrhi::BindingSetItem::Texture_SRV(0, gatherLinear_));
        d.addItem(nvrhi::BindingSetItem::Texture_UAV(0, hdrSceneColor_));
        giDumpSet_ = probeDevice_->createBindingSet(d, irradDumpLayout_);
        if (!giDumpSet_) { outError = "createBindingSet failed for gi dump"; return false; }
        giDumpSrc_ = gatherLinear_;
        giDumpHdr_ = hdrSceneColor_;
    }
    const float vpW = viewport.maxX - viewport.minX;
    const float vpH = viewport.maxY - viewport.minY;
    // csFilterTemporal 刚写完 gatherLinear_（UAV 末态）→ 转 SRV 读。
    cmd->setTextureState(gatherLinear_, allSub, nvrhi::ResourceStates::ShaderResource);
    {
        nvrhi::ComputeState cstate;
        cstate.setPipeline(irradDumpPSO_).addBindingSet(giDumpSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((std::uint32_t(vpW) + 7u) / 8u, (std::uint32_t(vpH) + 7u) / 8u, 1u);
    }
    // 跨帧契约收尾：drawProbeGather 帧首声明的是「上一帧末态 UAV」，
    // 必须转回 UAV，否则下一帧 DX12 ECL 校验 fail（history 同款纪律）。
    cmd->setTextureState(gatherLinear_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    return true;
}

// ---- S12 M12.0：GI 分量独立时域累积（Q12-A 方案 A，零新增 RT）----
// 状态机（§2.15 / §2.19）：history0/1 不设 permanent，每帧 beginTracking 如实
// 声明上一帧末态——本帧 read 侧 = 上一帧 write（UAV 末态），本帧 write 侧 =
// 上一帧 read（SRV 末态）；首帧两张都是创建态 SRV。帧末不额外转态：read 侧留
// SRV、write 侧留 UAV，与下一帧声明正好闭合。clear 并入本帧命令列表（§2.8
// 禁第二个 immediate cmd list）。
bool Scene::drawFilterTemporal(nvrhi::ICommandList* cmd, const nvrhi::Viewport& viewport,
                               const FrameParams& params, std::string& outError) {
    if (!filterPSO_ || !filterCB_ || !filterSet_[t0Parity_] ||
        !history0_ || !history1_ || !gatherLinear_ || !velocity_ || !probeDepth_) {
        outError = "filter temporal: set/pipeline/texture missing";
        return false;
    }
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    nvrhi::TextureHandle hRead  = (t0Parity_ == 0) ? history0_ : history1_;
    nvrhi::TextureHandle hWrite = (t0Parity_ == 0) ? history1_ : history0_;

    // 帧首声明：上一帧末态（首帧 = 创建态 SRV）。
    cmd->beginTrackingTextureState(hRead, allSub,
        temporalHistoryValid_ ? nvrhi::ResourceStates::UnorderedAccess
                              : nvrhi::ResourceStates::ShaderResource);
    cmd->beginTrackingTextureState(hWrite, allSub, nvrhi::ResourceStates::ShaderResource);

    // 首帧清零：避免读未初始化历史；shader 侧 validHistory=0 也不读，双保险。
    // velocity_ 的 clearTextureFloat 先例同款（帧首 SRV 态直接 clear）。
    if (!temporalHistoryValid_) {
        cmd->clearTextureFloat(history0_, allSub, nvrhi::Color(0.f, 0.f, 0.f, 0.f));
        cmd->clearTextureFloat(history1_, allSub, nvrhi::Color(0.f, 0.f, 0.f, 0.f));
    }

    const float vpW = viewport.maxX - viewport.minX;
    const float vpH = viewport.maxY - viewport.minY;
    // FilterConstants（声明 32B / 分配 64B）：每帧全量覆写 volatile CB。
    const float alpha = params.temporalAlpha < 0.01f ? 0.01f
                      : (params.temporalAlpha > 1.0f ? 1.0f : params.temporalAlpha);
    const int   hmax  = params.temporalHistoryMax < 1 ? 1
                      : (params.temporalHistoryMax > 256 ? 256 : params.temporalHistoryMax);
    float fcb[16] = {};
    fcb[0] = vpW;
    fcb[1] = vpH;
    fcb[2] = alpha;
    fcb[3] = static_cast<float>(hmax);
    // M-WEA3（Q-W3-2=B1）：帧间天气差超阈值 → 本帧历史无效（单帧清零，
    // 下一帧由 alpha=max(userAlpha,1/(len+1)) 重新收敛）。天气关缺省
    // weatherHistoryReject=false → 与 S12 原语义逐字节保形。
    fcb[4] = (temporalHistoryValid_ && !params.weatherHistoryReject) ? 1.0f : 0.0f;  // validHistory
    fcb[5] = params.temporalEnable ? 1.0f : 0.0f;  // 时间层（三层独立开关之一）
    fcb[6] = params.filterSpatial  ? 1.0f : 0.0f;  // 空间层（M12.1 实现）
    // M12.2：g_flags.w 同时承载「拒绝层开关 + 阈值」（0 = 层关），零 CB 扩容
    //（FilterConstants 仍 32B 声明 / 64B 分配，SSC §2.21 / M11.0 实锤）。
    // 关时 shader 的整块拒绝分支不执行 → M12.0/M12.1 保形基线逐值不变。
    const float rejThr = params.rejectThreshold < 0.0001f ? 0.0001f
                       : (params.rejectThreshold > 1.0f ? 1.0f : params.rejectThreshold);
    fcb[7] = params.filterReject ? rejThr : 0.0f;
    // GIV2b（判定 1=A）：g_flags2 = [8..11]——x=并轨总开关 y=lumDelta sigma。
    // FilterConstants 声明 32→48B 仍在 64B 分配内；缺省 0,0 = sync pass 不写
    //（shader 侧 g_flags2.x<0.5 直接 return），S12 基线逐值零漂。
    fcb[8] = params.filterSync ? 1.0f : 0.0f;
    fcb[9] = params.filterLumSigma;
    cmd->writeBuffer(filterCB_, fcb, sizeof(fcb));

    // M-PERF1：csFilterTemporal pass 计时。
    {
        const bool ptFT = passTimers_.begin(cmd, PassTimers::kPassFilterTemporal);
        nvrhi::ComputeState cstate;
        cstate.setPipeline(filterPSO_).addBindingSet(filterSet_[t0Parity_]);
        cmd->setComputeState(cstate);
        cmd->dispatch((std::uint32_t(vpW) + 7u) / 8u, (std::uint32_t(vpH) + 7u) / 8u, 1u);
        if (ptFT) passTimers_.end(cmd, PassTimers::kPassFilterTemporal);
    }

    // M12.1：记录本帧 temporal write 侧，供 drawFilterSpatial 当只读邻域源。
    filterHistoryCur_ = hWrite;
    // ping-pong 交换 + 历史有效标记（后续每帧声明按上面的 UAV/SRV 闭合）。
    t0Parity_ ^= 1u;
    temporalHistoryValid_ = true;
    if (!filterLogged_) {
        nl::core::log::infoCh("scene", "s12: temporal accumulation active (GI-only, "
                            "history0/1 ping-pong, velocity reprojection, alpha=", alpha,
                            ", historyMax=", hmax, ")");
        filterLogged_ = true;
    }
    return true;
}

// ---- S12 M12.1：GI 分量 5x5 空间联合双边（Q12-C 方案 A：先时间后空间，单次串联）----
// 数据来源：drawFilterTemporal 已双写 history[write] + gatherLinear_（M12.0
// shader 零改动）。本 pass 从 history[write] SRV 只读 5x5 邻域、写回
// gatherLinear_ 自身 texel → csGatherCompose 仍读 g_gatherOut.Load()，一字不动。
// 零新增 RT；法线/深度复用 probeDepth_ + gbuffer_common.slangh 公共反解头
// （Q4 冻结面：0 新增独立 GBuffer 资源）。状态机：history[write] 帧末末态
// 必须与 M12.0 一致留 UAV，故本 pass 前后显式 SRV<->UAV 转换闭合。
bool Scene::drawFilterSpatial(nvrhi::ICommandList* cmd, const nvrhi::Viewport& viewport,
                              const FrameParams& params, std::string& outError) {
    (void)params;   // g_flags.z 由 drawFilterTemporal 写入 filterCB_，本 pass 不重写 CB
    if (!filterSpatialPSO_ || !filterCB_ || !gatherCB_ ||
        !filterSpatialSet_[0] || !filterSpatialSet_[1] ||
        !gatherLinear_ || !probeDepth_ || !filterHistoryCur_) {
        outError = "filter spatial: set/pipeline/texture missing";
        return false;
    }
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    // 本帧 temporal write 侧 = history[t0Parity_]（drawFilterTemporal 末尾已翻转
    // parity）。它此刻是 UAV 末态；本 pass 要当 SRV 读 5x5 邻域 → 显式转态。
    const std::uint32_t w = t0Parity_ & 1u;
    cmd->setTextureState(filterHistoryCur_, allSub, nvrhi::ResourceStates::ShaderResource);
    {
        // M-PERF1：csFilterSpatial pass 计时。
        const bool ptFS = passTimers_.begin(cmd, PassTimers::kPassFilterSpatial);
        nvrhi::ComputeState cstate;
        cstate.setPipeline(filterSpatialPSO_).addBindingSet(filterSpatialSet_[w]);
        cmd->setComputeState(cstate);
        const float vpW = viewport.maxX - viewport.minX;
        const float vpH = viewport.maxY - viewport.minY;
        cmd->dispatch((std::uint32_t(vpW) + 7u) / 8u, (std::uint32_t(vpH) + 7u) / 8u, 1u);
        if (ptFS) passTimers_.end(cmd, PassTimers::kPassFilterSpatial);
    }
    // 帧末末态必须还原成 UAV：下一帧 drawFilterTemporal 对 hRead 的
    // beginTrackingTextureState(..., UnorderedAccess) 依赖它（M12.0 状态机不变）。
    cmd->setTextureState(filterHistoryCur_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    if (!filterSpatialLogged_) {
        nl::core::log::infoCh("scene", "s12: spatial bilateral active (5x5 joint "
                            "weights, Q12-C A temporal->spatial, zero new RT)");
        filterSpatialLogged_ = true;
    }
    return true;
}

// ---- GIV2b（M-GIV2 判定 1=A）：csFilterSyncHistory——空间输出写回 history 并轨
// + luminance-delta 自适应历史。插在 csFilterSpatial 之后、csGatherCompose 之前；
// 仅 params.filterSync 开时 dispatch（缺省关 = S12 基线零漂）。
// 状态机：gatherLinear_ 此刻是 UAV 末态（spatial 刚写完）→ 本 pass 转 SRV 读、
// 帧末还原 UAV（drawGiDump/compose 的 SRV 声明依赖）；history[write] 保持 UAV
// （spatial 帧末已还原，本 pass 直接以 UAV 写，下一帧 temporal 的 beginTracking
//  UnorderedAccess 声明正好闭合——M12.0 状态机不变）。
bool Scene::drawFilterSyncHistory(nvrhi::ICommandList* cmd, const nvrhi::Viewport& viewport,
                                  const FrameParams& params, std::string& outError) {
    (void)params;   // g_flags2 由 drawFilterTemporal 写入 filterCB_，本 pass 不重写 CB
    if (!filterSyncPSO_ || !filterCB_ ||
        !filterSyncSet_[0] || !filterSyncSet_[1] ||
        !gatherLinear_ || !history0_ || !history1_) {
        outError = "filter sync: set/pipeline/texture missing";
        return false;
    }
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    // 本帧 temporal write 侧 = history[t0Parity_]（temporal 末尾已翻转，与
    // drawFilterSpatial 的 w 同款口径）；filterSyncSet_[w].u1 = 同一张纹理。
    const std::uint32_t w = t0Parity_ & 1u;
    // gatherLinear_：spatial 刚写完（UAV 末态）→ 转 SRV 读，dispatch 后还原
    // UAV（compose/gi-dump 的消费态声明依赖，drawGiDump 帧末还原纪律同款）。
    cmd->setTextureState(gatherLinear_, allSub, nvrhi::ResourceStates::ShaderResource);
    {
        nvrhi::ComputeState cstate;
        cstate.setPipeline(filterSyncPSO_).addBindingSet(filterSyncSet_[w]);
        cmd->setComputeState(cstate);
        const float vpW = viewport.maxX - viewport.minX;
        const float vpH = viewport.maxY - viewport.minY;
        cmd->dispatch((std::uint32_t(vpW) + 7u) / 8u, (std::uint32_t(vpH) + 7u) / 8u, 1u);
    }
    cmd->setTextureState(gatherLinear_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    if (!filterSyncLogged_) {
        nl::core::log::infoCh("scene", "giv2b: filter sync-history active (spatial->history "
                            "merge + lumDelta adaptive, judgment 1=A, zero new RT)");
        filterSyncLogged_ = true;
    }
    return true;
}

// ---- S11 M11.0：世界缓存 flat hashmap（Q11-0 方案 A）----
// 语义三方同口径：world_cache.slang（GPU）↔ gi-tools WorldCacheSim（CPU 参照，
// 先仿真后上 GPU 的计划底线）↔ 本文件（资源/常量）。容量 2^18 / lifetime 10 /
// cellSize 0.5m / 探测上限 3。

bool Scene::ensureCachePipelines(nvrhi::IDevice* device, const char* shaderSuffix,
                                 std::string& outError) {
    if (cacheFillPSO_) return true;
    auto cachePath = [shaderSuffix](const char* artifact) {
        return nl::core::paths::shaderDir() + "/" + artifact + "." + shaderSuffix;
    };
    auto loadCacheShader = [&](const char* artifact, nvrhi::ShaderHandle& out) -> bool {
        std::vector<std::uint8_t> blob;
        if (!readFileBytes(cachePath(artifact).c_str(), blob)) {
            outError = std::string("failed to load shader ") + artifact +
                       " (" + shaderSuffix + ") from " + nl::core::paths::shaderDir();
            return false;
        }
        nvrhi::ShaderDesc desc;
        desc.setShaderType(nvrhi::ShaderType::Compute).setEntryName("main");
        out = device->createShader(desc, blob.data(), blob.size());
        if (!out) outError = std::string("createShader failed for ") + artifact;
        return out != nullptr;
    };
    if (!loadCacheShader("world_cache.cscachefill", csCacheFill_) ||
        !loadCacheShader("world_cache.cscachedecay", csCacheDecay_) ||
        !loadCacheShader("world_cache.cscacheviz", csCacheViz_) ||
        !loadCacheShader("world_cache.cscacheupdate", csCacheUpdate_) ||
        !loadCacheShader("world_cache.cscacheblend", csCacheBlend_))
        return false;
    // M-GIV2a：active-cell list + DI/GI 入口分离（bevy compact 结构，判定 2=A）。
    if (!loadCacheShader("world_cache.cscachecompact", csCacheCompact_) ||
        !loadCacheShader("world_cache.cscachesampledi", csCacheSampleDI_) ||
        !loadCacheShader("world_cache.cscachesamplegi", csCacheSampleGI_))
        return false;
    // M11.2 验收：atlas 直出 shader（独立 loadCacheShader 风格：同 dist 目录）。
    if (!loadCacheShader("probe_atlas_dump.csirraddump", csIrradDump_))
        return false;

    // cacheCB_（192B volatile）：[0..15] invViewProj / [16..19] eye+cellSize /
    // [20..23] vpW/vpH/lifetime/frameIndex / M11.1 [24..27] 灯向+强度 /
    // [28..31] 灯色+bias / [32..35] albedo+tMax / [36..39] 软目标 p + vizMode /
    // M-WEA1 [40..47] 天穹 zenith/horizon / M-WEA2 [48..51] 高度雾。
    // ⚠️ slang 端 cbuffer 实测布局为准（SSC §2.21）；全 compute 消费不触 §2.20。
    nvrhi::BufferDesc cbDesc;
    cbDesc.byteSize = 208;
    cbDesc.isConstantBuffer = true;
    cbDesc.isVolatile = true;
    cbDesc.maxVersions = 16;
    cbDesc.debugName = "CacheConstants";
    cacheCB_ = device->createBuffer(cbDesc);
    if (!cacheCB_) { outError = "createBuffer failed for cache constants"; return false; }

    // 表缓冲：初始 CopyDest + keepInitialState（visibleList_ 先例——每条命令列表
    // 从 CopyDest 假设出发，UAV/SRV 动态晋升；内容跨帧保留，首帧显式清零）。
    auto makeTableBuffer = [&](nvrhi::BufferHandle& out, std::uint32_t stride,
                               const char* name) -> bool {
        nvrhi::BufferDesc d;
        d.byteSize = kWcCapacity * stride;
        d.structStride = stride;
        d.canHaveUAVs = true;
        d.initialState = nvrhi::ResourceStates::CopyDest;
        d.keepInitialState = true;
        d.debugName = name;
        out = device->createBuffer(d);
        if (!out) { outError = std::string("createBuffer failed for ") + name; return false; }
        return true;
    };
    if (!makeTableBuffer(wcChecksums_, 4, "WcChecksums") ||
        !makeTableBuffer(wcLife_, 4, "WcLife") ||
        !makeTableBuffer(wcGeoPos_, 16, "WcGeoPos") ||
        !makeTableBuffer(wcGeoNrm_, 16, "WcGeoNrm") ||
        !makeTableBuffer(wcRadiance_, 16, "WcRadiance") ||
        !makeTableBuffer(wcNewRadiance_, 16, "WcNewRadiance") ||
        !makeTableBuffer(wcLumDelta_, 4, "WcLumDelta") ||
        !makeTableBuffer(wcActiveList_, 4, "WcActiveList"))
        return false;
    // M-GIV2a 原子计数器（单元素，每帧 CPU 清 0 后 compact 原子追加）。
    {
        nvrhi::BufferDesc d;
        d.byteSize = 4;
        d.structStride = 4;
        d.canHaveUAVs = true;
        d.initialState = nvrhi::ResourceStates::CopyDest;
        d.keepInitialState = true;
        d.debugName = "WcActiveCount";
        wcActiveCount_ = device->createBuffer(d);
        if (!wcActiveCount_) { outError = "createBuffer failed for WcActiveCount"; return false; }
    }
    // M-GIV2a 验收证据 readback（tlas_probe Readback 同口径：cpuAccess Read 不做
    // 状态检查；像素阶梯在收敛稳态下原理性不分辨 → GPU 执行实锤走回读）。
    {
        nvrhi::BufferDesc r;
        r.byteSize = 4;
        r.cpuAccess = nvrhi::CpuAccessMode::Read;
        r.debugName = "WcEvidenceCountRB";
        wcCountRB_ = device->createBuffer(r);
        r.byteSize = kWcCapacity * 4;
        r.debugName = "WcEvidenceLumDeltaRB";
        wcLumDeltaRB_ = device->createBuffer(r);
        if (!wcCountRB_ || !wcLumDeltaRB_) {
            outError = "createBuffer failed for WcEvidence readback";
            return false;
        }
    }

    // fill 布局：b0 + t0 probeDepth + u0..u3 + M-GIV2a u5(uav radiance 清槽残留)
    // + u7(uav lumDelta 清槽)——decay 旗标清槽用（§2.7 单一 BindingSet 服务多条
    // 管线；fill 不消费 u5/u7，layout 超集合法）。
    nvrhi::BindingLayoutDesc fDesc;
    fDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(2))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(3))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(5))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(7));
    cacheFillLayout_ = device->createBindingLayout(fDesc);
    if (!cacheFillLayout_) { outError = "createBindingLayout failed for cache fill"; return false; }

    // viz 布局：b0 + t0 probeDepth + t1/t2/t5 表 SRV（t5 = radiance，M11.1
    // radiance 亮度模式）+ u0 hdrSceneColor_。
    nvrhi::BindingLayoutDesc vDesc;
    vDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(5))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(6));   // slang g_hdrOut u6（E39001 修复）
    cacheVizLayout_ = device->createBindingLayout(vDesc);
    if (!cacheVizLayout_) { outError = "createBindingLayout failed for cache viz"; return false; }

    // M11.2 验收：irrad atlas 直出布局（t0 SRV 读 atlas + u0 UAV 写 hdr，无 CB）。
    nvrhi::BindingLayoutDesc iDesc;
    iDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0));
    irradDumpLayout_ = device->createBindingLayout(iDesc);
    if (!irradDumpLayout_) { outError = "createBindingLayout failed for irrad dump"; return false; }

    // update 布局（M11.1）：b0 + t7 TLAS + t1/t3/t4/t5 表 SRV + u4 newRadiance。
    nvrhi::BindingLayoutDesc uDesc;
    uDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(4))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(5))
        .addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(7))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(4));
    cacheUpdateLayout_ = device->createBindingLayout(uDesc);
    if (!cacheUpdateLayout_) { outError = "createBindingLayout failed for cache update"; return false; }

    // blend 布局：b0 + t5 radiance（旧值读）+ t6 newRadiance + u5 radiance 写
    // + u4 newRadiance 清标记（消费后置 0，SSC M11.1 同 CPU 版语义）
    // + M-GIV2a u7 lumDelta（RMW：读旧 delta → 写递推值）。
    nvrhi::BindingLayoutDesc bDesc;
    bDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(5))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(6))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(4))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(5))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(7));
    cacheBlendLayout_ = device->createBindingLayout(bDesc);
    if (!cacheBlendLayout_) { outError = "createBindingLayout failed for cache blend"; return false; }

    // M-GIV2a compact 布局：b0 + t1 checksums（活跃判定）+ u8 list + u9 count。
    nvrhi::BindingLayoutDesc cDesc;
    cDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(8))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(9));
    cacheCompactLayout_ = device->createBindingLayout(cDesc);
    if (!cacheCompactLayout_) { outError = "createBindingLayout failed for cache compact"; return false; }

    // M-GIV2a sampleDI 布局：b0 + t3/t4 geo + t7 TLAS + t8 count + t9 list + u4。
    nvrhi::BindingLayoutDesc sdDesc;
    sdDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(4))
        .addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(7))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(8))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(9))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(4));
    cacheSampleDILayout_ = device->createBindingLayout(sdDesc);
    if (!cacheSampleDILayout_) { outError = "createBindingLayout failed for cache sampleDI"; return false; }

    // M-GIV2a sampleGI 布局：b0 + t1 checksums（缓存探测）+ t3/t4 geo + t5 radiance
    // + t7 TLAS + t8 count + t9 list + u4（RMW 叠加 GI 分量）。
    nvrhi::BindingLayoutDesc sgDesc;
    sgDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(4))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(5))
        .addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(7))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(8))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(9))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(4));
    cacheSampleGILayout_ = device->createBindingLayout(sgDesc);
    if (!cacheSampleGILayout_) { outError = "createBindingLayout failed for cache sampleGI"; return false; }

    { nvrhi::ComputePipelineDesc p; p.setComputeShader(csCacheFill_).addBindingLayout(cacheFillLayout_);
      cacheFillPSO_ = device->createComputePipeline(p); }
    { nvrhi::ComputePipelineDesc p; p.setComputeShader(csCacheDecay_).addBindingLayout(cacheFillLayout_);
      cacheDecayPSO_ = device->createComputePipeline(p); }
    { nvrhi::ComputePipelineDesc p; p.setComputeShader(csCacheViz_).addBindingLayout(cacheVizLayout_);
      cacheVizPSO_ = device->createComputePipeline(p); }
    { nvrhi::ComputePipelineDesc p; p.setComputeShader(csCacheUpdate_).addBindingLayout(cacheUpdateLayout_);
      cacheUpdatePSO_ = device->createComputePipeline(p);
      if (!cacheUpdatePSO_) nl::core::log::infoCh("scene", "cache: update PSO failed"); }
    { nvrhi::ComputePipelineDesc p; p.setComputeShader(csCacheBlend_).addBindingLayout(cacheBlendLayout_);
      cacheBlendPSO_ = device->createComputePipeline(p);
      if (!cacheBlendPSO_) nl::core::log::infoCh("scene", "cache: blend PSO failed"); }
    { nvrhi::ComputePipelineDesc p; p.setComputeShader(csCacheCompact_).addBindingLayout(cacheCompactLayout_);
      cacheCompactPSO_ = device->createComputePipeline(p);
      if (!cacheCompactPSO_) nl::core::log::infoCh("scene", "cache: compact PSO failed"); }
    { nvrhi::ComputePipelineDesc p; p.setComputeShader(csCacheSampleDI_).addBindingLayout(cacheSampleDILayout_);
      cacheSampleDIPSO_ = device->createComputePipeline(p);
      if (!cacheSampleDIPSO_) nl::core::log::infoCh("scene", "cache: sampleDI PSO failed"); }
    { nvrhi::ComputePipelineDesc p; p.setComputeShader(csCacheSampleGI_).addBindingLayout(cacheSampleGILayout_);
      cacheSampleGIPSO_ = device->createComputePipeline(p);
      if (!cacheSampleGIPSO_) nl::core::log::infoCh("scene", "cache: sampleGI PSO failed"); }
    { nvrhi::ComputePipelineDesc p; p.setComputeShader(csIrradDump_).addBindingLayout(irradDumpLayout_);
      irradDumpPSO_ = device->createComputePipeline(p);
      if (!irradDumpPSO_) nl::core::log::infoCh("scene", "irrad-dump: PSO failed"); }
    if (!cacheFillPSO_ || !cacheDecayPSO_ || !cacheVizPSO_ ||
        !cacheUpdatePSO_ || !cacheBlendPSO_) {
        outError = "createComputePipeline failed for world cache";
        return false;
    }
    return true;
}

bool Scene::ensureCacheSets(nvrhi::IDevice* device, std::string& outError) {
    // set 是不可变对象：probeDepth_ / hdrSceneColor_ 重建（懒建/视口变化）即重建。
    if (cacheFillSet_ && cacheFillSetDepth_ == probeDepth_) return true;
    if (!probeDepth_) { outError = "cache sets: probeDepth_ not ready"; return false; }
    {
        nvrhi::BindingSetDesc d;
        d.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, cacheCB_));
        d.addItem(nvrhi::BindingSetItem::Texture_SRV(0, probeDepth_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(0, wcChecksums_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(1, wcLife_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(2, wcGeoPos_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(3, wcGeoNrm_));
        // M-GIV2a：decay 旗标清槽残留（u5 radiance / u7 lumDelta）；fill 不消费。
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(5, wcRadiance_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(7, wcLumDelta_));
        cacheFillSet_ = device->createBindingSet(d, cacheFillLayout_);
        if (!cacheFillSet_) { outError = "createBindingSet failed for cache fill"; return false; }
        cacheFillSetDepth_ = probeDepth_;
    }
    // update set（M11.1）：tlasReady_ 门控懒建（traceSet_ 同口径——无 RT / 无
    // fallback 几何时 tlas_ 为 null，set 创建必败；就绪后某帧补建）。TLAS 是
    // M8.1 每帧 rebuild 的同一对象 → set 只需建一次。
    if (!cacheUpdateSet_ && tlasReady_) {
        nvrhi::BindingSetDesc d;
        d.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, cacheCB_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, wcChecksums_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(3, wcGeoPos_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(4, wcGeoNrm_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(5, wcRadiance_));
        d.addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(7, tlas_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(4, wcNewRadiance_));
        cacheUpdateSet_ = device->createBindingSet(d, cacheUpdateLayout_);
        if (!cacheUpdateSet_) { outError = "createBindingSet failed for cache update"; return false; }
    }
    // blend set：不依赖纹理 / TLAS，probeDepth_ 就绪即建。
    if (!cacheBlendSet_) {
        nvrhi::BindingSetDesc d;
        d.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, cacheCB_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(5, wcRadiance_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(6, wcNewRadiance_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(4, wcNewRadiance_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(5, wcRadiance_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(7, wcLumDelta_));
        cacheBlendSet_ = device->createBindingSet(d, cacheBlendLayout_);
        if (!cacheBlendSet_) { outError = "createBindingSet failed for cache blend"; return false; }
    }
    // M-GIV2a 三 set：compact / sampleDI / sampleGI（TLAS 门控懒建，update set
    // 同口径——sampleDI/GI 的射线打 M8.1 每帧 rebuild 的同一 TLAS）。
    if (!cacheCompactSet_ && tlasReady_) {
        nvrhi::BindingSetDesc d;
        d.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, cacheCB_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, wcChecksums_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(8, wcActiveList_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(9, wcActiveCount_));
        cacheCompactSet_ = device->createBindingSet(d, cacheCompactLayout_);
        if (!cacheCompactSet_) { outError = "createBindingSet failed for cache compact"; return false; }
    }
    if (!cacheSampleDISet_ && tlasReady_) {
        nvrhi::BindingSetDesc d;
        d.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, cacheCB_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(3, wcGeoPos_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(4, wcGeoNrm_));
        d.addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(7, tlas_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(8, wcActiveCount_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(9, wcActiveList_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(4, wcNewRadiance_));
        cacheSampleDISet_ = device->createBindingSet(d, cacheSampleDILayout_);
        if (!cacheSampleDISet_) { outError = "createBindingSet failed for cache sampleDI"; return false; }
    }
    if (!cacheSampleGISet_ && tlasReady_) {
        nvrhi::BindingSetDesc d;
        d.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, cacheCB_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, wcChecksums_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(3, wcGeoPos_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(4, wcGeoNrm_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(5, wcRadiance_));
        d.addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(7, tlas_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(8, wcActiveCount_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(9, wcActiveList_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(4, wcNewRadiance_));
        cacheSampleGISet_ = device->createBindingSet(d, cacheSampleGILayout_);
        if (!cacheSampleGISet_) { outError = "createBindingSet failed for cache sampleGI"; return false; }
    }
    return true;
}

bool Scene::initCache(nvrhi::IDevice* device, const char* shaderSuffix,
                      std::string& outError) {
    if (!ensureCachePipelines(device, shaderSuffix, outError)) return false;
    return true;
}

void Scene::drawCacheFrame(nvrhi::ICommandList* cmd, const nvrhi::Viewport& viewport,
                           const FrameParams& params) {
    if (!probe_ || probeFailed_ || !cacheFillPSO_) return;
    std::string err;
    if (!ensureCacheSets(probeDevice_, err)) {
        nl::core::log::deviceError("cache", err);
        probeFailed_ = true;
        return;
    }
    const float vpW = viewport.maxX - viewport.minX;
    const float vpH = viewport.maxY - viewport.minY;

    // 首帧清零表（uninit 内存当 checksum 会假命中；一次 10MB 足够）。
    if (cacheFirstClear_) {
        cacheFirstClear_ = false;
        const std::vector<std::uint32_t> zeros(kWcCapacity, 0);
        cmd->beginTrackingBufferState(wcChecksums_, nvrhi::ResourceStates::CopyDest);
        cmd->beginTrackingBufferState(wcLife_, nvrhi::ResourceStates::CopyDest);
        cmd->beginTrackingBufferState(wcGeoPos_, nvrhi::ResourceStates::CopyDest);
        cmd->beginTrackingBufferState(wcGeoNrm_, nvrhi::ResourceStates::CopyDest);
        cmd->beginTrackingBufferState(wcRadiance_, nvrhi::ResourceStates::CopyDest);
        cmd->beginTrackingBufferState(wcNewRadiance_, nvrhi::ResourceStates::CopyDest);
        cmd->beginTrackingBufferState(wcLumDelta_, nvrhi::ResourceStates::CopyDest);
        cmd->beginTrackingBufferState(wcActiveList_, nvrhi::ResourceStates::CopyDest);
        cmd->beginTrackingBufferState(wcActiveCount_, nvrhi::ResourceStates::CopyDest);
        cmd->writeBuffer(wcChecksums_, zeros.data(), zeros.size() * 4);
        cmd->writeBuffer(wcLife_, zeros.data(), zeros.size() * 4);
        cmd->writeBuffer(wcGeoPos_, zeros.data(), zeros.size() * 4);
        cmd->writeBuffer(wcGeoNrm_, zeros.data(), zeros.size() * 4);
        cmd->writeBuffer(wcRadiance_, zeros.data(), zeros.size() * 4);
        cmd->writeBuffer(wcNewRadiance_, zeros.data(), zeros.size() * 4);
        cmd->writeBuffer(wcLumDelta_, zeros.data(), zeros.size() * 4);
        cmd->writeBuffer(wcActiveList_, zeros.data(), zeros.size() * 4);
        cmd->writeBuffer(wcActiveCount_, zeros.data(), 4);
    }

    // cacheCB_ 每帧全量覆写（192B）：invViewProj / eye+cellSize / 尺寸+lifetime+
    // 帧号 / M11.1 灯向+强度 / 灯色+bias / albedo+tMax / 软目标 p + vizMode /
    // M-WEA1 天穹 zenith/horizon。
    {
        nl::math::Mat4 vp{}, invVP{};
        std::memcpy(vp.m, params.viewProj, sizeof(vp.m));
        invVP = nl::math::inverseMat4(vp);
        float cb[52] = {};
        std::memcpy(cb, invVP.m, sizeof(invVP.m));
        cb[16] = params.eye[0]; cb[17] = params.eye[1]; cb[18] = params.eye[2];
        cb[19] = 0.5f;                       // cellSize（与 slang kCellSize 同口径）
        cb[20] = vpW; cb[21] = vpH;
        cb[22] = static_cast<float>(kWcLifetime);
        cb[23] = static_cast<float>(cacheFrame_);
        // M11.1 update 段（traceCB_ 同源口径：白光 2.5 / bias 0.01 / tMax 50 /
        // 统一 albedo 0.45/0.39/0.30）
        cb[24] = params.lightDir[0]; cb[25] = params.lightDir[1]; cb[26] = params.lightDir[2];
        cb[27] = 2.5f * params.weatherSunIntensity * params.probeLightScale;   // 强度（M11.2 关灯序列同步缩放）
        cb[28] = params.weatherSunCol[0]; cb[29] = params.weatherSunCol[1]; cb[30] = params.weatherSunCol[2];   // 灯色（M-WEA1 天气链）
        cb[31] = 0.01f;                      // shadowBias
        cb[32] = 0.45f; cb[33] = 0.39f; cb[34] = 0.30f; // 统一间接反照率
        cb[35] = 50.0f;                      // shadow tMax
        cb[36] = 0.25f;                      // 软目标 p（每 cell 4 帧一轮）
        cb[37] = params.cacheVizRadiance ? 1.0f : 0.0f;// viz 亮度模式
        cb[38] = params.wcGiv2a ? 1.0f : 0.0f;// M-GIV2a 总开关（decay 清槽/blend 自适应）
        // M-WEA1：[40..47] 天穹 zenith/horizon（FrameParams 字段读，缺省保形）。
        cb[40] = params.weatherZenith[0]; cb[41] = params.weatherZenith[1]; cb[42] = params.weatherZenith[2]; cb[43] = 0.0f;
        cb[44] = params.weatherHorizon[0]; cb[45] = params.weatherHorizon[1]; cb[46] = params.weatherHorizon[2]; cb[47] = 0.0f;
        // M-WEA2：[48..51] 高度雾（density/height/zw 预留；缺省 0 保形）
        cb[48] = params.weatherFogDensity; cb[49] = params.weatherFogHeight; cb[50] = 0.0f; cb[51] = 0.0f;
        cmd->writeBuffer(cacheCB_, cb, sizeof(cb));   // 208B 全量覆写
    }

    // (1) 全表衰减（fill 之前——衰减后 fill 续命，同帧新样本不被衰减误伤）。
    {
        nvrhi::ComputeState cstate;
        cstate.setPipeline(cacheDecayPSO_).addBindingSet(cacheFillSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((kWcCapacity + 63u) / 64u, 1u, 1u);
    }
    // (2) 半分辨率填充（Carrot CacheDownscaleFactor=2；r2 帧抖动覆盖 2×2 子格）。
    {
        nvrhi::ComputeState cstate;
        cstate.setPipeline(cacheFillPSO_).addBindingSet(cacheFillSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((std::uint32_t(vpW) / 2u + 7u) / 8u,
                      (std::uint32_t(vpH) / 2u + 7u) / 8u, 1u);
    }
    // (3) M11.1 cell 更新：DI shadow ray + 邻居射线查缓存（tlasReady_ 门控——
    // set 未建（TLAS 未就绪）时跳过，cell 靠 fill 查询即插入维持存活）。
    // M-GIV2a 旗标分流：开 = compact→clear count→sampleDI→sampleGI 新链
    // （bevy compact 结构 + DI/GI 入口分离）；关 = 旧 csCacheUpdate 全表扫
    // （s11-* 冻结基线 bytes 零漂）。
    bool giv2aRan = false;
    if (params.wcGiv2a && cacheSampleDISet_) {
        giv2aRan = true;
        const std::uint32_t zeroCount = 0u;
        cmd->beginTrackingBufferState(wcActiveCount_, nvrhi::ResourceStates::CopyDest);
        cmd->writeBuffer(wcActiveCount_, &zeroCount, 4);
        {
            nvrhi::ComputeState cstate;
            cstate.setPipeline(cacheCompactPSO_).addBindingSet(cacheCompactSet_);
            cmd->setComputeState(cstate);
            cmd->dispatch((kWcCapacity + 63u) / 64u, 1u, 1u);
        }
        {
            nvrhi::ComputeState cstate;
            cstate.setPipeline(cacheSampleDIPSO_).addBindingSet(cacheSampleDISet_);
            cmd->setComputeState(cstate);
            cmd->dispatch((kWcCapacity + 63u) / 64u, 1u, 1u);
        }
        {
            nvrhi::ComputeState cstate;
            cstate.setPipeline(cacheSampleGIPSO_).addBindingSet(cacheSampleGISet_);
            cmd->setComputeState(cstate);
            cmd->dispatch((kWcCapacity + 63u) / 64u, 1u, 1u);
        }
    } else if (cacheUpdateSet_) {
        nvrhi::ComputeState cstate;
        cstate.setPipeline(cacheUpdatePSO_).addBindingSet(cacheUpdateSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((kWcCapacity + 63u) / 64u, 1u, 1u);
    }
    // (4) M11.1 blend：时域混合（只处理本轮标记 cell）。
    if (cacheBlendSet_) {
        nvrhi::ComputeState cstate;
        cstate.setPipeline(cacheBlendPSO_).addBindingSet(cacheBlendSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((kWcCapacity + 63u) / 64u, 1u, 1u);
    }
    // M-GIV2a 验收证据：新链 + blend 跑完后一次性拷 count / lumDelta 全表到
    // staging（UAV 末态 → CopySource 由 NVRHI 跟踪插转换，cull readback 同款）；
    // pollCacheEvidence 两帧后 map。放 blend 之后——lumDelta 由 blend 写入。
    if (giv2aRan && !wcEvidenceCopied_) {
        wcEvidenceCopied_ = true;
        wcEvidenceCopyFrame_ = static_cast<std::uint32_t>(cacheFrame_);
        cmd->copyBuffer(wcCountRB_, 0, wcActiveCount_, 0, 4);
        cmd->copyBuffer(wcLumDeltaRB_, 0, wcLumDelta_, 0, kWcCapacity * 4u);
    }
    ++cacheFrame_;
    // cache-viz 跳过 dots/gather → place/trace 产物的 UAV→SRV 收尾转换（原来靠
    // dots set require）没有执行点（M10.2 同族坑）→ 显式补，保持「帧首声明 SRV」
    // 的跨帧契约（drawProbeFrame 帧首 beginTracking 口径）。
    {
        const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                                  0, nvrhi::TextureSubresourceSet::AllArraySlices);
        for (std::uint32_t level = 0; level < 4; ++level)
            cmd->setTextureState(probeAtlas_[probeParity_][level], allSub,
                                 nvrhi::ResourceStates::ShaderResource);
        for (std::uint32_t level = 0; level < 4; ++level)
            cmd->setTextureState(irradAtlas_[level], allSub,
                                 nvrhi::ResourceStates::ShaderResource);
        cmd->setTextureState(probePrevDelta_, allSub,
                             nvrhi::ResourceStates::ShaderResource);
    }
    if (!cacheLogged_) {
        nl::core::log::infoCh("scene", "cache: flat hashmap active (262144 slots, lifetime 10, "
                            "cell 0.5m, probe steps 3 -- Q11-0 plan A; M11.1 update+blend ",
                            cacheUpdateSet_ ? "on" : "waiting-tlas", ")");
        cacheLogged_ = true;
    }
}

bool Scene::drawCacheViz(nvrhi::ICommandList* cmd, const nvrhi::Viewport& viewport,
                         const FrameParams& params, std::string& outError) {
    (void)params;
    if (!cacheVizPSO_) { outError = "cache viz: pipeline not ready"; return false; }
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    // viz set 依赖 hdrSceneColor_（懒建/重建即重建 set）。
    if (!cacheVizSet_ || cacheVizSetHdr_ != hdrSceneColor_) {
        if (!hdrSceneColor_) { outError = "cache viz: hdrSceneColor_ not ready"; return false; }
        nvrhi::BindingSetDesc d;
        d.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, cacheCB_));
        d.addItem(nvrhi::BindingSetItem::Texture_SRV(0, probeDepth_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, wcChecksums_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(2, wcLife_));
        d.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(5, wcRadiance_));
        d.addItem(nvrhi::BindingSetItem::Texture_UAV(6, hdrSceneColor_));  // slang u6
        cacheVizSet_ = probeDevice_->createBindingSet(d, cacheVizLayout_);
        if (!cacheVizSet_) { outError = "createBindingSet failed for cache viz"; return false; }
        cacheVizSetHdr_ = hdrSceneColor_;
    }
    const float vpW = viewport.maxX - viewport.minX;
    const float vpH = viewport.maxY - viewport.minY;
    // hdr 当前态 = RenderTarget（matResolve 刚写完）→ UAV 全替换（gather 同款显式
    // 转换口径）；presentTonemap 自己再转回 SRV。
    cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    nvrhi::ComputeState cstate;
    cstate.setPipeline(cacheVizPSO_).addBindingSet(cacheVizSet_);
    cmd->setComputeState(cstate);
    cmd->dispatch((std::uint32_t(vpW) + 7u) / 8u, (std::uint32_t(vpH) + 7u) / 8u, 1u);
    if (!cacheVizLogged_) {
        nl::core::log::infoCh("scene", "cache: viz compose dispatch ", std::uint32_t(vpW), "x",
                            std::uint32_t(vpH), " hdr=", hdrSceneColor_ ? "ok" : "null",
                            " set=", cacheVizSet_ ? "ok" : "null");
        cacheVizLogged_ = true;
    }
    return true;
}

bool Scene::drawIrradDump(nvrhi::ICommandList* cmd, const nvrhi::Viewport& viewport,
                          const FrameParams& params, std::string& outError) {
    (void)params;
    if (!irradDumpPSO_) { outError = "irrad dump: pipeline not ready"; return false; }
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    // set 依赖 irradAtlas_[0] / hdrSceneColor_（懒建/重建即重建 set）。
    if (!irradDumpSet_ || irradDumpSetHdr_ != hdrSceneColor_ || !irradAtlas_[0]) {
        if (!hdrSceneColor_ || !irradAtlas_[0]) {
            outError = "irrad dump: atlas/hdr not ready"; return false;
        }
        nvrhi::BindingSetDesc d;
        d.addItem(nvrhi::BindingSetItem::Texture_SRV(0, irradAtlas_[0]));
        d.addItem(nvrhi::BindingSetItem::Texture_UAV(0, hdrSceneColor_));
        irradDumpSet_ = probeDevice_->createBindingSet(d, irradDumpLayout_);
        if (!irradDumpSet_) { outError = "createBindingSet failed for irrad dump"; return false; }
        irradDumpSetHdr_ = hdrSceneColor_;
    }
    const float vpW = viewport.maxX - viewport.minX;
    const float vpH = viewport.maxY - viewport.minY;
    // irradAtlas_[0]：csTrace 写完是 UAV → 转 SRV（OFF 态无 drawCacheFrame 兜底，
    // 这里显式转，保证读的是本帧 trace 结果）。
    cmd->setTextureState(irradAtlas_[0], allSub, nvrhi::ResourceStates::ShaderResource);
    // hdr 当前态 = RenderTarget（matResolve 刚写完）→ UAV 全替换；presentTonemap
    // 自己再转回 SRV。
    cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    nvrhi::ComputeState cstate;
    cstate.setPipeline(irradDumpPSO_).addBindingSet(irradDumpSet_);
    cmd->setComputeState(cstate);
    cmd->dispatch((std::uint32_t(vpW) + 7u) / 8u, (std::uint32_t(vpH) + 7u) / 8u, 1u);
    // 跨帧契约收尾（drawCacheFrame 同款）：probe place/trace 产物 UAV→SRV，保持
    // 「帧首声明 SRV」。atlas-dump 在 drawCacheFrame 跳过时（OFF 态）也必须补，
    // 否则下一帧 beginTracking 的 SRV 声明与实际 UAV 态冲突（D3D12 校验 252 错）。
    {
        const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                                  0, nvrhi::TextureSubresourceSet::AllArraySlices);
        for (std::uint32_t level = 0; level < 4; ++level)
            cmd->setTextureState(probeAtlas_[probeParity_][level], allSub,
                                 nvrhi::ResourceStates::ShaderResource);
        for (std::uint32_t level = 0; level < 4; ++level)
            cmd->setTextureState(irradAtlas_[level], allSub,
                                 nvrhi::ResourceStates::ShaderResource);
        cmd->setTextureState(probePrevDelta_, allSub,
                             nvrhi::ResourceStates::ShaderResource);
    }
    return true;
}


// ============================================================================
// M-WAT0（water 轨）：SSR 屏幕空间反射本体。口径详见 ssr.slang 文件头与
// docs/WATER-PLAN.md §9b。结构：
//   ensureSsrTargets   —— 金字塔/场景色链/ssrColor_（POT 化，随视口懒建重建）
//   ensureSsrPipelines —— 五 compute 的 shader/PSO/布局/CB（尺寸无关）
//   drawSSR            —— 深度 → min 链 → 均值链 → march → 合成（tonemap 前）
// ============================================================================

// 懒建 SSR 目标。金字塔 POT 化口径照抄 ensureHizTargets（M6.0 教训：非 POT
// 视口的 ceil 对半链超 mip 上限——DX12 debug layer 报错 / Vulkan 静默建坏）。
bool Scene::ensureSsrTargets(nvrhi::IDevice* device, float viewportW, float viewportH,
                             std::string& outError) {
    const std::uint32_t w = static_cast<std::uint32_t>(viewportW + 0.5f);
    const std::uint32_t h = static_cast<std::uint32_t>(viewportH + 0.5f);
    if (w == 0 || h == 0) { outError = "ssr: zero viewport"; return false; }
    if (ssrDistPyramid_ && ssrW_ == w && ssrH_ == h) return true;   // 懒建判据按视口尺寸

    // 金字塔 POT 化（hiz 同款）。
    std::uint32_t pw = 1, ph = 1;
    while (pw < w) pw <<= 1;
    while (ph < h) ph <<= 1;
    ssrW_ = w;
    ssrH_ = h;
    std::uint32_t m = std::max(pw, ph);
    ssrPyrMips_ = 1;
    while (m > 1) { m = (m + 1) / 2; ++ssrPyrMips_; }

    // 径向距离 **min** 金字塔：R32F 全 mip，UAV 可写（逐级 compute 写）。
    // 语义/算子与 S6 hizPyramid_ 相反（max=遮挡 vs min=跳步），见 ssr.slang 头。
    {
        nvrhi::TextureDesc d;
        d.width = pw; d.height = ph;
        d.format = nvrhi::Format::R32_FLOAT;
        d.mipLevels = ssrPyrMips_;
        d.isUAV = true;
        d.initialState = nvrhi::ResourceStates::ShaderResource;
        d.keepInitialState = true;
        // 非渲染目标（纯 UAV/SRV 链）禁 setClearValue——D3D12 明确要求
        // pOptimizedClearValue 仅 RT/DS 可带（CreateCommittedResource3 实锤
        // 0x80070057）。mip0 未写区域由 csSSRDepth 的 1e9 写入兜底。
        d.debugName = "SsrDistPyramid";
        ssrDistPyramid_ = device->createTexture(d);
        if (!ssrDistPyramid_) { outError = "createTexture failed for ssr dist pyramid"; return false; }
    }
    // 场景色均值链：RGBA32F 视口尺寸 ×7 mip（mip0 不用，mip1..6 = 半→1/64；
    // 均值链从 mip1 起建——mip0 若做拷贝需另一入口，march colorMip 直接映射
    // mipStart+1，见 ssr.slang §4）。
    {
        nvrhi::TextureDesc d;
        d.width = w; d.height = h;
        d.format = nvrhi::Format::RGBA32_FLOAT;
        d.mipLevels = kSsrChainMips + 1;
        d.isUAV = true;
        d.initialState = nvrhi::ResourceStates::ShaderResource;
        d.keepInitialState = true;
        d.debugName = "SsrSceneMip";
        ssrSceneMip_ = device->createTexture(d);
        if (!ssrSceneMip_) { outError = "createTexture failed for ssr scene mip"; return false; }
    }
    // march 输出：RGBA32F 单 mip（rgb = 反射辐射，a = 权重；RGBA32 口径同
    // rtTarget_——FP32 中间格式才字节精确，16F 在半步边界翻转有前科）。
    {
        nvrhi::TextureDesc d;
        d.width = w; d.height = h;
        d.format = nvrhi::Format::RGBA32_FLOAT;
        d.isUAV = true;
        d.initialState = nvrhi::ResourceStates::ShaderResource;
        d.keepInitialState = true;
        d.debugName = "SsrColor";
        ssrColor_ = device->createTexture(d);
        if (!ssrColor_) { outError = "createTexture failed for ssr color"; return false; }
    }
    // M-WAT2（拍板 Q-WA7=A）：折射背景副本（hdrSceneColor_ 同格式同尺寸；水像素
    // 黑占位 = 天然「无水体场景」，UE SceneWithoutWater copy 同构）。仅 waterEnable_
    // 时被 copy/composite 消费；--water 关 = 不建不绑（SSR 链 alone 零漂移）。
    if (waterEnable_) {
        nvrhi::TextureDesc d;
        d.width = w; d.height = h;
        d.format = nvrhi::Format::RGBA32_FLOAT;
        d.isUAV = true;
        d.initialState = nvrhi::ResourceStates::ShaderResource;
        d.keepInitialState = true;
        d.debugName = "WaterSceneWithoutWater";
        waterBg_ = device->createTexture(d);
        if (!waterBg_) { outError = "createTexture failed for water background copy"; return false; }
    }

    // 逐级绑定集（纹理重建即重建；[0] 未用占位）。
    ssrDownSets_.assign(ssrPyrMips_, nullptr);
    for (std::uint32_t L = 1; L < ssrPyrMips_; ++L) {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(5, ssrDownCB_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(16, ssrDistPyramid_,
                      nvrhi::Format::UNKNOWN,
                      nvrhi::TextureSubresourceSet(L - 1, 1, 0,
                          nvrhi::TextureSubresourceSet::AllArraySlices)))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(1, ssrDistPyramid_,
                      nvrhi::Format::R32_FLOAT,
                      nvrhi::TextureSubresourceSet(L, 1, 0,
                          nvrhi::TextureSubresourceSet::AllArraySlices)));
        ssrDownSets_[L] = device->createBindingSet(sd, ssrDownLayout_);
        if (!ssrDownSets_[L]) { outError = "createBindingSet failed for ssr down level"; return false; }
    }
    ssrMipSets_.assign(kSsrChainMips + 1, nullptr);
    // L=1：源 = hdrSceneColor_ mip0（视口尺寸），目标 = 链 mip1。
    // L≥2：源 = 链 mip(L-1)，目标 = 链 mip L。
    for (std::uint32_t L = 1; L <= kSsrChainMips; ++L) {
        nvrhi::BindingSetDesc sd;
        const nvrhi::TextureHandle src = (L == 1) ? hdrSceneColor_ : ssrSceneMip_;
        const std::uint32_t srcLevel = (L == 1) ? 0u : (L - 1u);
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(5, ssrDownCB_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(17, src,
                      nvrhi::Format::UNKNOWN,
                      nvrhi::TextureSubresourceSet(srcLevel, 1, 0,
                          nvrhi::TextureSubresourceSet::AllArraySlices)))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(2, ssrSceneMip_,
                      nvrhi::Format::UNKNOWN,
                      nvrhi::TextureSubresourceSet(L, 1, 0,
                          nvrhi::TextureSubresourceSet::AllArraySlices)));
        ssrMipSets_[L] = device->createBindingSet(sd, ssrMipLayout_);
        if (!ssrMipSets_[L]) { outError = "createBindingSet failed for ssr mip level"; return false; }
    }
    // 纹理句柄已换新：绑定集全部失效重置（set 是不可变对象，drawSSR 懒建重建）。
    ssrDepthSet_ = nullptr;
    ssrSet_ = nullptr;
    ssrComposeSet_ = nullptr;
    waterCompositeSet_ = nullptr;   // M-WAT2：waterBg_/hdr 句柄换新 → set 重建
    return true;
}

// 懒建 SSR 管线（shader ×5 / PSO ×5 / 布局 ×5 / CB ×4；尺寸无关不随视口重建）。
bool Scene::ensureSsrPipelines(nvrhi::IDevice* device, const char* shaderSuffix,
                               std::string& outError) {
    if (ssrPSO_) return true;   // 已建判据（全组一起建/一起败）
    auto ssrPath = [shaderSuffix](const char* artifact) {
        return nl::core::paths::shaderDir() + "/ssr." + artifact + "." + shaderSuffix;
    };
    auto loadSsr = [&](const char* artifact, nvrhi::ShaderHandle& out) -> bool {
        std::vector<std::uint8_t> blob;
        if (!readFileBytes(ssrPath(artifact).c_str(), blob)) {
            outError = std::string("failed to load ssr shader ") + artifact +
                       " (" + shaderSuffix + ") from " + nl::core::paths::shaderDir();
            return false;
        }
        nvrhi::ShaderDesc desc;
        desc.setShaderType(nvrhi::ShaderType::Compute).setEntryName("main");
        out = device->createShader(desc, blob.data(), blob.size());
        if (!out) outError = std::string("createShader failed for ssr ") + artifact;
        return out != nullptr;
    };
    if (!loadSsr("csssrdepth", csSsrDepth_) ||
        !loadSsr("csssrdown", csSsrDown_) ||
        !loadSsr("csssrmip", csSsrMip_) ||
        !loadSsr("csssr", csSsr_) ||
        !loadSsr("csssrcompose", csSsrCompose_))
        return false;
    // M-WAT2：折射背景 copy + 水体全链合成（waterEnable_ 时才消费；
    // blob 恒加载——water 关时 PSO 建了不用，调度一行不进 = 零漂移）。
    if (waterEnable_ &&
        (!loadSsr("cswatercopy", csWaterCopy_) ||
         !loadSsr("cswatercomposite", csWaterComposite_)))
        return false;

    // CB（volatile，逐帧/逐级全量覆写；版本数 ≥ 每帧写次数，M11.2 cache 同款）。
    {
        nvrhi::BufferDesc d;
        d.byteSize = 96; d.isConstantBuffer = true; d.isVolatile = true; d.maxVersions = 16;
        d.debugName = "SsrDepthConstants";
        ssrDepthCB_ = device->createBuffer(d);
        d.byteSize = 16; d.maxVersions = 32; d.debugName = "SsrDownConstants";
        ssrDownCB_ = device->createBuffer(d);
        d.byteSize = 208; d.maxVersions = 16; d.debugName = "SsrConstants";
        ssrConstantsCB_ = device->createBuffer(d);
        d.byteSize = 16; d.maxVersions = 16; d.debugName = "SsrComposeConstants";
        ssrComposeCB_ = device->createBuffer(d);
        if (!ssrDepthCB_ || !ssrDownCB_ || !ssrConstantsCB_ || !ssrComposeCB_) {
            outError = "createBuffer failed for ssr constants"; return false;
        }
    }

    // 布局：槽位分配见 ssr.slang 文件头（避开 resolve 表 t0..t12/s0、b0..b2；
    // march 布局复用 addResolveLayoutItems + b3/t13/t14/u0）。
    {
        nvrhi::BindingLayoutDesc d;
        d.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(4))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0));
        ssrDepthLayout_ = device->createBindingLayout(d);
    }
    {
        nvrhi::BindingLayoutDesc d;
        d.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(5))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(16))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(1));
        ssrDownLayout_ = device->createBindingLayout(d);
        // mip / compose 布局形制相同，仅槽位不同，各建一份。
        nvrhi::BindingLayoutDesc m;
        m.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(5))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(17))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(2));
        ssrMipLayout_ = device->createBindingLayout(m);
        nvrhi::BindingLayoutDesc c;
        c.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(5))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(18))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(3));
        ssrComposeLayout_ = device->createBindingLayout(c);
    }
    {
        nvrhi::BindingLayoutDesc d;
        addResolveLayoutItems(d);
        d.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(3))
         .addItem(nvrhi::BindingLayoutItem::Texture_SRV(13))
         .addItem(nvrhi::BindingLayoutItem::Texture_SRV(14))
         .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0));
        d.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(6));   // M-WAT1：水体 CB 恒绑
        ssrLayout_ = device->createBindingLayout(d);
    }
    // M-WAT2：composite 布局 = resolve 表 + b3 + b6 + t13/t14/t18/t19 + u3
    //（t18 = ssrColor_ 反射源 / t19 = waterBg_ 折射背景 / u3 = hdrSceneColor_）。
    if (waterEnable_) {
        nvrhi::BindingLayoutDesc d;
        addResolveLayoutItems(d);
        d.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(3))
         .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(6))
         .addItem(nvrhi::BindingLayoutItem::Texture_SRV(13))
         .addItem(nvrhi::BindingLayoutItem::Texture_SRV(14))
         .addItem(nvrhi::BindingLayoutItem::Texture_SRV(18))
         .addItem(nvrhi::BindingLayoutItem::Texture_SRV(19))
         .addItem(nvrhi::BindingLayoutItem::Texture_UAV(3));
        waterCompositeLayout_ = device->createBindingLayout(d);
    }
    if (!ssrDepthLayout_ || !ssrDownLayout_ || !ssrMipLayout_ ||
        !ssrComposeLayout_ || !ssrLayout_) {
        outError = "createBindingLayout failed for ssr"; return false;
    }

    {
        // 五个 PSO 各自独立 desc——addBindingLayout 是**追加**语义，复用同一
        // desc 会把前面的 layout 全带上（NVRHI 实锤：down/mip/compose 同占 b5
        // → "Same bindings defined by more than one layout"，pipeline 建败）。
        nvrhi::ComputePipelineDesc p;
        p.setComputeShader(csSsrDepth_).addBindingLayout(ssrDepthLayout_);
        ssrDepthPSO_ = device->createComputePipeline(p);
    }
    {
        nvrhi::ComputePipelineDesc p;
        p.setComputeShader(csSsrDown_).addBindingLayout(ssrDownLayout_);
        ssrDownPSO_ = device->createComputePipeline(p);
    }
    {
        nvrhi::ComputePipelineDesc p;
        p.setComputeShader(csSsrMip_).addBindingLayout(ssrMipLayout_);
        ssrMipPSO_ = device->createComputePipeline(p);
    }
    {
        nvrhi::ComputePipelineDesc p;
        p.setComputeShader(csSsr_).addBindingLayout(ssrLayout_);
        ssrPSO_ = device->createComputePipeline(p);
    }
    {
        nvrhi::ComputePipelineDesc p;
        p.setComputeShader(csSsrCompose_).addBindingLayout(ssrComposeLayout_);
        ssrComposePSO_ = device->createComputePipeline(p);
    }
    // M-WAT2：copy PSO（布局形制 = ssrComposeLayout_ 换 t20/u4，独立 desc 防
    // addBindingLayout 追加坑）+ composite PSO。
    if (waterEnable_) {
        {
            nvrhi::BindingLayoutDesc d;
            d.setVisibility(nvrhi::ShaderType::All)
                .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(5))
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(20))
                .addItem(nvrhi::BindingLayoutItem::Texture_UAV(4));
            waterCopyLayout_ = device->createBindingLayout(d);
        }
        {
            nvrhi::ComputePipelineDesc p;
            p.setComputeShader(csWaterCopy_).addBindingLayout(waterCopyLayout_);
            waterCopyPSO_ = device->createComputePipeline(p);
        }
        {
            nvrhi::ComputePipelineDesc p;
            p.setComputeShader(csWaterComposite_).addBindingLayout(waterCompositeLayout_);
            waterCompositePSO_ = device->createComputePipeline(p);
        }
        if (!waterCopyLayout_ || !waterCompositeLayout_ ||
            !waterCopyPSO_ || !waterCompositePSO_) {
            outError = "createBindingLayout/Pipeline failed for water composite"; return false;
        }
    }
    if (!ssrDepthPSO_ || !ssrDownPSO_ || !ssrMipPSO_ || !ssrPSO_ || !ssrComposePSO_) {
        outError = "createComputePipeline failed for ssr"; return false;
    }
    return true;
}

// SSR 全链（pulling 分支、params.ssr 开时调用；cache-viz 之后 tonemap 之前）。
// 状态流：金字塔 UAV(UAV→SRV) / hdr RT→SRV(链读)→UAV(合成) / ssrColor_ UAV→SRV。
// presentTonemap 自己把 hdr 转回 SRV（cache-viz 同款收尾口径）。
bool Scene::drawSSR(nvrhi::ICommandList* cmd, const nvrhi::Viewport& viewport,
                    const FrameParams& params, std::string& outError) {
    if (ssrFailed_) return true;   // 失败过：静默跳过（日志锚只打一次）
    if (!t0Device_) { outError = "ssr: device not captured"; return false; }

    // 懒建（管线一次；目标随视口）。
    if (!ssrPSO_) {
        if (!ensureSsrPipelines(t0Device_, shaderSuffix_.c_str(), outError)) {
            ssrFailed_ = true;
            nl::core::log::deviceError("ssr", outError);
            return false;
        }
    }
    {
        std::string tErr;
        if (!ensureSsrTargets(t0Device_, viewport.maxX - viewport.minX,
                              viewport.maxY - viewport.minY, tErr)) {
            ssrFailed_ = true;
            nl::core::log::deviceError("ssr", tErr);
            return false;
        }
    }

    const std::uint32_t w = ssrW_, h = ssrH_;
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);

    // ---- 常量写入（每帧全量覆写；volatile 纪律禁整块 memcpy 之外的字段重排）。
    nl::math::Mat4 mvp{}, invMvp{}, vp{};
    std::memcpy(mvp.m, params.mvp, sizeof(mvp.m));
    invMvp = nl::math::inverseMat4(mvp);
    std::memcpy(vp.m, params.viewProj, sizeof(vp.m));

    {
        float dc[24];
        std::memcpy(dc, invMvp.m, sizeof(invMvp.m));               // [0..15]
        dc[16] = params.eye[0]; dc[17] = params.eye[1]; dc[18] = params.eye[2];
        dc[19] = 0.0f;
        dc[20] = static_cast<float>(w); dc[21] = static_cast<float>(h);
        dc[22] = 0.0f; dc[23] = 0.0f;
        cmd->writeBuffer(ssrDepthCB_, dc, sizeof(dc));
    }
    {
        float mc[52];
        std::memcpy(mc, vp.m, sizeof(vp.m));                       // [0..15] fwdViewProj
        std::memcpy(mc + 16, invMvp.m, sizeof(invMvp.m));          // [16..31] invMvpM
        mc[32] = params.eye[0]; mc[33] = params.eye[1]; mc[34] = params.eye[2];
        mc[35] = 24.0f;                                            // w = maxDist（米，演示场景量级）
        mc[36] = 16.0f;                                            // x = 步数（8/12/16 档取 16）
        mc[37] = 0.25f;                                            // y = 容差带 band（米）
        mc[38] = 4.0f;                                             // z = mipScale（roughness×4 → 起始 mip）
        mc[39] = static_cast<float>(ssrPyrMips_);                  // w = 金字塔 mip 数
        mc[40] = static_cast<float>(kSsrChainMips + 1);            // x = 场景色链总 mip 数
        mc[41] = 0.0f; mc[42] = 0.0f; mc[43] = 0.0f;
        mc[44] = params.weatherZenith[0]; mc[45] = params.weatherZenith[1];
        mc[46] = params.weatherZenith[2]; mc[47] = 0.0f;
        mc[48] = params.weatherHorizon[0]; mc[49] = params.weatherHorizon[1];
        mc[50] = params.weatherHorizon[2]; mc[51] = 0.0f;
        cmd->writeBuffer(ssrConstantsCB_, mc, sizeof(mc));
    }
    const float cc[4] = {static_cast<float>(w), static_cast<float>(h), 0.0f, 0.0f};
    cmd->writeBuffer(ssrComposeCB_, cc, sizeof(cc));

    // ---- (1) 深度 → mip0（vis SRV 读；matResolve 已把 vis 置 SRV 态）。
    if (!ssrDepthSet_ ) {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(4, ssrDepthCB_))
          .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(0, visBuffer_))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(0, ssrDistPyramid_,
                      nvrhi::Format::R32_FLOAT,
                      nvrhi::TextureSubresourceSet(0, 1, 0,
                          nvrhi::TextureSubresourceSet::AllArraySlices)));
        ssrDepthSet_ = t0Device_->createBindingSet(sd, ssrDepthLayout_);
        if (!ssrDepthSet_) { outError = "createBindingSet failed for ssr depth"; return false; }
    }
    cmd->setTextureState(ssrDistPyramid_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    {
        nvrhi::ComputeState cstate;
        cstate.setPipeline(ssrDepthPSO_).addBindingSet(ssrDepthSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
    }
    // ---- (2) 金字塔 min 链（逐级 dispatch；b5 常量逐级覆写；ComputeState
    // 循环内新建——addBindingSet 追加语义同 PSO desc 坑）。
    std::uint32_t pw = 1, ph = 1;
    while (pw < w) pw <<= 1;
    while (ph < h) ph <<= 1;
    for (std::uint32_t L = 1; L < ssrPyrMips_; ++L) {
        const float dc2[4] = {
            static_cast<float>(pw >> (L - 1)), static_cast<float>(ph >> (L - 1)),
            static_cast<float>(pw >> L),       static_cast<float>(ph >> L)};
        cmd->writeBuffer(ssrDownCB_, dc2, sizeof(dc2));
        nvrhi::ComputeState cstate;
        cstate.setPipeline(ssrDownPSO_).addBindingSet(ssrDownSets_[L]);
        cmd->setComputeState(cstate);
        const std::uint32_t tw = pw >> L, th = ph >> L;
        if (tw == 0 || th == 0) break;
        cmd->dispatch((tw + 7u) / 8u, (th + 7u) / 8u, 1u);
    }
    cmd->setTextureState(ssrDistPyramid_, allSub, nvrhi::ResourceStates::ShaderResource);

    // ---- (3) 场景色均值链（hdr 当前态 = RenderTarget（matResolve 刚写完）
    // → SRV 读 mip0 → 写链 mip1..N；NVRHI set require 自动补 UAV barrier）。
    cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::ShaderResource);
    cmd->setTextureState(ssrSceneMip_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    for (std::uint32_t L = 1; L <= kSsrChainMips; ++L) {
        const std::uint32_t srcW = (L == 1) ? w : (w >> (L - 1));
        const std::uint32_t srcH = (L == 1) ? h : (h >> (L - 1));
        const std::uint32_t tw = w >> L, th = h >> L;
        if (tw == 0 || th == 0) break;
        const float dc2[4] = {static_cast<float>(srcW), static_cast<float>(srcH),
                              static_cast<float>(tw), static_cast<float>(th)};
        cmd->writeBuffer(ssrDownCB_, dc2, sizeof(dc2));
        nvrhi::ComputeState cstate;
        cstate.setPipeline(ssrMipPSO_).addBindingSet(ssrMipSets_[L]);
        cmd->setComputeState(cstate);
        cmd->dispatch((tw + 7u) / 8u, (th + 7u) / 8u, 1u);
    }
    cmd->setTextureState(ssrSceneMip_, allSub, nvrhi::ResourceStates::ShaderResource);

    // ---- (4) march（set 懒建：纹理句柄可能因 resize 重建）。
    if (!ssrSet_) {
        nvrhi::BindingSetDesc sd;
        addResolveSetItems(sd);
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(3, ssrConstantsCB_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(13, ssrDistPyramid_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(14, ssrSceneMip_))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(0, ssrColor_));
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(6, waterConstants_));   // M-WAT1 恒绑
        ssrSet_ = t0Device_->createBindingSet(sd, ssrLayout_);
        if (!ssrSet_) { outError = "createBindingSet failed for ssr march"; return false; }
    }
    cmd->setTextureState(ssrColor_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    {
        nvrhi::ComputeState cstate;
        cstate.setPipeline(ssrPSO_).addBindingSet(ssrSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
    }
    cmd->setTextureState(ssrColor_, allSub, nvrhi::ResourceStates::ShaderResource);

    // ---- (5) 合成叠加回 hdrSceneColor_（UAV 全替换先例；hdr 留 UAV 态，
    // presentTonemap 自己转回 SRV）。
    if (!ssrComposeSet_ || ssrComposeSetHdr_ != hdrSceneColor_) {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(5, ssrComposeCB_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(18, ssrColor_))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(3, hdrSceneColor_,
                      nvrhi::Format::UNKNOWN,
                      nvrhi::TextureSubresourceSet(0, 1, 0,
                          nvrhi::TextureSubresourceSet::AllArraySlices)));
        ssrComposeSet_ = t0Device_->createBindingSet(sd, ssrComposeLayout_);
        if (!ssrComposeSet_) { outError = "createBindingSet failed for ssr compose"; return false; }
        ssrComposeSetHdr_ = hdrSceneColor_;
    }
    cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    {
        nvrhi::ComputeState cstate;
        cstate.setPipeline(ssrComposePSO_).addBindingSet(ssrComposeSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
    }

    // ---- (6)+(7) M-WAT2（拍板 Q-WA7=A）：折射背景 copy + 水体全链合成。
    // 仅 waterEnable_ 进（--ssr alone 到此为止 = M-WAT0 bytes 零漂移）；此时
    // hdrSceneColor_ 水像素 = 黑占位（psMatResolve/csDirect 拍板 A 改写）。
    if (waterEnable_) {
        // (6) hdr → waterBg_：hdr 当前 UAV 态 → SRV 读；waterBg_ UAV 写。
        // compose 之后 hdr 已含普通材质 SSR 反射叠加（合成插点口径不变）。
        if (!waterCopySet_ || waterCopySetHdr_ != hdrSceneColor_) {
            nvrhi::BindingSetDesc sd;
            sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(5, ssrComposeCB_))
              .addItem(nvrhi::BindingSetItem::Texture_SRV(20, hdrSceneColor_))
              .addItem(nvrhi::BindingSetItem::Texture_UAV(4, waterBg_));
            waterCopySet_ = t0Device_->createBindingSet(sd, waterCopyLayout_);
            if (!waterCopySet_) { outError = "createBindingSet failed for water copy"; return false; }
            waterCopySetHdr_ = hdrSceneColor_;
        }
        cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::ShaderResource);
        cmd->setTextureState(waterBg_, allSub, nvrhi::ResourceStates::UnorderedAccess);
        {
            nvrhi::ComputeState cstate;
            cstate.setPipeline(waterCopyPSO_).addBindingSet(waterCopySet_);
            cmd->setComputeState(cstate);
            cmd->dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
        }
        cmd->setTextureState(waterBg_, allSub, nvrhi::ResourceStates::ShaderResource);

        // (7) csWaterComposite：反解 vis buffer 判水像素 → 折射/吸收/Fresnel/
        // SSR 反射/泡沫 → 整体替换写回 hdrSceneColor_（UAV）。
        if (!waterCompositeSet_ || waterCompositeSetBg_ != waterBg_) {
            nvrhi::BindingSetDesc sd;
            addResolveSetItems(sd);
            sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(3, ssrConstantsCB_))
              .addItem(nvrhi::BindingSetItem::ConstantBuffer(6, waterConstants_))
              .addItem(nvrhi::BindingSetItem::Texture_SRV(13, ssrDistPyramid_))
              .addItem(nvrhi::BindingSetItem::Texture_SRV(14, ssrSceneMip_))
              .addItem(nvrhi::BindingSetItem::Texture_SRV(18, ssrColor_))
              .addItem(nvrhi::BindingSetItem::Texture_SRV(19, waterBg_))
              .addItem(nvrhi::BindingSetItem::Texture_UAV(3, hdrSceneColor_,
                          nvrhi::Format::UNKNOWN,
                          nvrhi::TextureSubresourceSet(0, 1, 0,
                              nvrhi::TextureSubresourceSet::AllArraySlices)));
            waterCompositeSet_ = t0Device_->createBindingSet(sd, waterCompositeLayout_);
            if (!waterCompositeSet_) { outError = "createBindingSet failed for water composite"; return false; }
            waterCompositeSetBg_ = waterBg_;
        }
        cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::UnorderedAccess);
        {
            nvrhi::ComputeState cstate;
            cstate.setPipeline(waterCompositePSO_).addBindingSet(waterCompositeSet_);
            cmd->setComputeState(cstate);
            cmd->dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
        }
        // hdr 留 UAV 态（presentTonemap 自己转回 SRV，compose 同款收尾口径）。

        if (!waterCompositeLogged_) {
            nl::core::log::infoCh("scene", "water: composite ready (refract+absorb+fresnel+ssr+foam)");
            waterCompositeLogged_ = true;
        }
    }

    if (!ssrLogged_) {
        nl::core::log::infoCh("scene", "ssr: march chain ready ", w, "x", h,
                            " pyrMips=", ssrPyrMips_,
                            " chainMips=", kSsrChainMips + 1u,
                            " steps=16 band=0.25m");
        ssrLogged_ = true;
    }
    return true;
}


// M10.0：探针点可视化（tonemap 之后、swapchain 上）。PSO 对 swapchain 格式懒建
//（blitPSO_ 同款）；atlas/prevDelta 的 UAV→SRV 转换由 dots set require 自动插。
void Scene::drawProbeDots(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* framebuffer,
                          const nvrhi::Viewport& viewport, const FrameParams& params) {
    if (!probe_ || probeFailed_ || !framebuffer) return;
    if (!dotsPSO_) {
        const nvrhi::FramebufferInfo info = framebuffer->getFramebufferInfo();
        nvrhi::GraphicsPipelineDesc gpDesc;
        gpDesc.setPrimType(nvrhi::PrimitiveType::TriangleStrip)
              .setVertexShader(vsProbeDots_)
              .setFragmentShader(psProbeDots_)
              .addBindingLayout(dotsLayout_);
        gpDesc.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setCullMode(nvrhi::RasterCullMode::None);
        // overlay 语义：深度关（全探针可见，布点覆盖性证据优先于遮挡正确性）。
        gpDesc.renderState.depthStencilState
            .disableDepthTest()
            .disableDepthWrite()
            .disableStencil();
        dotsPSO_ = probeDevice_->createGraphicsPipeline(gpDesc, info);
        if (!dotsPSO_) {
            nl::core::log::deviceError("probe", "createGraphicsPipeline failed for dots");
            probeFailed_ = true;
            return;
        }
    }
    nvrhi::GraphicsState state;
    state.setPipeline(dotsPSO_)
         .setFramebuffer(framebuffer)
         .addBindingSet(dotsSet_[probeParity_]);
    state.viewport.addViewportAndScissorRect(viewport);
    cmd->setGraphicsState(state);
    // M14C1：adaptive 模式实例数 ×2（预留区段；非 adaptive CPU 只发均匀区
    // 实例，vsProbeDots 的 ×2 映射后半段永不命中 → 品红分支不可达，保形）。
    const std::uint32_t perLevel = probeBaseRes_ * probeBaseRes_ +
                                   (probeBaseRes_ >> 1) * (probeBaseRes_ >> 1) +
                                   (probeBaseRes_ >> 2) * (probeBaseRes_ >> 2) +
                                   (probeBaseRes_ >> 3) * (probeBaseRes_ >> 3);
    const std::uint32_t total = probeAdaptiveMode_ ? (perLevel * 2u) : perLevel;
    nvrhi::DrawArguments args;
    args.setVertexCount(4)          // triangle-strip quad
        .setInstanceCount(total);
    noteDraw();  // M-TR0 K1: draw-call counter
    cmd->draw(args);
    // atlas ping-pong 翻面：本帧 cur 变下一帧 prev（Q10-2）。
    probeParity_ ^= 1u;
}
void Scene::addResolveLayoutItems(nvrhi::BindingLayoutDesc& desc) const {
    desc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(2))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(40));
    for (std::uint32_t slot = 24; slot < 24 + kMaxVisMaterials; ++slot)
        desc.addItem(nvrhi::BindingLayoutItem::Texture_SRV(slot));  // t24..t31 基色
    for (std::uint32_t slot = 32; slot < 32 + kMaxVisMaterials; ++slot)
        desc.addItem(nvrhi::BindingLayoutItem::Texture_SRV(slot));  // t32..t39 MR
    desc.addItem(nvrhi::BindingLayoutItem::Sampler(0));
}

void Scene::addResolveSetItems(nvrhi::BindingSetDesc& desc) const {
    desc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_))
        .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, lightConstants_))
        .addItem(nvrhi::BindingSetItem::ConstantBuffer(2, matResolveConstants_))
        .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(0, visBuffer_))
        .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, vertexPool_))
        .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(2, localIndices_))
        .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(3, clusterMeta_))
        .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_));
    for (std::uint32_t i = 0; i < kMaxVisMaterials; ++i)
        desc.addItem(nvrhi::BindingSetItem::Texture_SRV(24 + i, matBaseColor_[i]));
    for (std::uint32_t i = 0; i < kMaxVisMaterials; ++i)
        desc.addItem(nvrhi::BindingSetItem::Texture_SRV(32 + i, matMR_[i]));
    desc.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(40, materialTable_));
}

// M-WAT1：WaterConstants（288B）每帧全量覆写（volatile CB 铁律）。波形参数 =
// kWaterWaves 静态表（确定性常量）；time = params.waterTime（viewer 固定步进
// 累积，GameClock::kStep 锚）。ω = √(g·k) 深水色散。--water 关不建不写本 CB。
// 调用点 = visbuf 帧序列 raster 之前（VS 位移消费必须先于首次绑定使用）。
void Scene::writeWaterConstants(nvrhi::ICommandList* cmd, const FrameParams& params) {
    // 恒写：DX12 下绑定了 volatile CB 不写 = 「before it was written」错误；
    // --water 关时内容无消费方（无水簇），time 走 params.waterTime 缺省 0。
    // M-WAT3：21 → 22 × float4（wcH 岸线软化/泡沫参数；wcE/wcF/wcG 承 M-WAT2）。
    float wc[88];   // 22 × float4
    for (int i = 0; i < 8; ++i) {
        const auto& w = kWaterWaves[i];
        const float k = 6.2831853f / w.lambda;
        const float omega = 3.1321f * sqrtf(k);   // √9.81 ≈ 3.1321（√(g·k)）
        wc[i * 8 + 0] = w.dir[0]; wc[i * 8 + 1] = w.dir[1];
        wc[i * 8 + 2] = w.amp;    wc[i * 8 + 3] = k;
        wc[i * 8 + 4] = omega;    wc[i * 8 + 5] = w.steep;
        wc[i * 8 + 6] = 0.0f;     wc[i * 8 + 7] = 0.0f;
    }
    wc[64] = params.waterTime;
    wc[65] = kWaterBaseColor[0]; wc[66] = kWaterBaseColor[1]; wc[67] = kWaterBaseColor[2];
    wc[68] = kWaterAmbient; wc[69] = kWaterSpecPow;
    wc[70] = kWaterSpecGain;
    float maxAmp = 0.0f;
    for (const auto& w : kWaterWaves) maxAmp += w.amp;
    wc[71] = maxAmp;
    // M-WAT2：wcE = (ior, refractStrength, foamThreshold, foamGain)
    wc[72] = kWaterIor;             wc[73] = kWaterRefractStrength;
    wc[74] = kWaterFoamThreshold;   wc[75] = kWaterFoamGain;
    // wcF = (absorb.rgb, thickMeters)
    wc[76] = kWaterAbsorb[0]; wc[77] = kWaterAbsorb[1]; wc[78] = kWaterAbsorb[2];
    wc[79] = kWaterThickMeters;
    // wcG = (noReflect, floorY, floorHalf, 0)——noReflect = --water-noreflect
    // 验收旗标（反射项归零）；floorY/Half = composite 池底解析折射平面参数。
    wc[80] = params.waterNoReflect ? 1.0f : 0.0f;
    wc[81] = kWaterFloorY; wc[82] = kWaterFloorHalf;
    wc[83] = params.waterNoRefract ? 1.0f : 0.0f;
    // wcH = (fadeDist, shoreFoamDist, shoreFoamGain, noShore)——M-WAT3 岸线
    // 软化/泡沫参数；noShore = --water-noshore 验收旗标（fade 归 1 = 关闭）。
    wc[84] = kWaterFadeDist;
    wc[85] = kWaterShoreFoamDist;
    wc[86] = kWaterShoreFoamGain;
    wc[87] = params.waterNoShore ? 1.0f : 0.0f;
    cmd->writeBuffer(waterConstants_, wc, sizeof(wc));
}

// ============================================================================
// M-ASG2：GTAO 环境遮蔽全链（--gtao，nanite deferred 链专用；口径详见
// gtao.slang 文件头）。结构：
//   ensureGtaoTargets   —— 法线 RT/深度拷贝/AO ping-pong/gtaoFb_（随视口懒建）
//   ensureGtaoPipelines —— 三 compute 的 shader/PSO/布局/CB（尺寸无关）
//   drawGtao            —— 深度瞬态拷贝 → AO → 降噪 → compose（tonemap 前）
// ============================================================================

// 懒建 GTAO 目标。依赖 hdrSceneColor_（draw 时 ensureRtTargets 之后调用）。
bool Scene::ensureGtaoTargets(nvrhi::IDevice* device, float viewportW, float viewportH,
                              std::string& outError) {
    const std::uint32_t w = static_cast<std::uint32_t>(viewportW + 0.5f);
    const std::uint32_t h = static_cast<std::uint32_t>(viewportH + 0.5f);
    if (w == 0 || h == 0) { outError = "gtao: zero viewport"; return false; }
    if (gtaoNormal_ && gtaoW_ == w && gtaoH_ == h) return true;   // 懒建判据按视口尺寸
    gtaoW_ = w;
    gtaoH_ = h;

    // 法线 RT（MRT2 输出）：RGBA16F，RT + SRV。每帧清零（全零 = 「无法线」
    // 标记——VIS_EMPTY discard 不写 + ECS forward 叠画无 MRT2 → 深度 3-tap
    // 回退）。创建态 = ShaderResource + keepInitialState（hdrSceneColor_ 同款：
    // 与帧首 beginTracking 声明的上一帧末态对齐，probeDepth_ 同源注释）。
    {
        nvrhi::TextureDesc d;
        d.width = w; d.height = h;
        d.format = nvrhi::Format::RGBA16_FLOAT;
        d.isRenderTarget = true;
        d.initialState = nvrhi::ResourceStates::ShaderResource;
        d.keepInitialState = true;
        d.debugName = "GtaoNormal";
        gtaoNormal_ = device->createTexture(d);
        if (!gtaoNormal_) { outError = "createTexture failed for gtao normal"; return false; }
    }
    // 深度拷贝（D32）：t0Depth_ 瞬态 CopySource copy 的目的地（probeDepth_
    // 同款格式口径）。纯 copy/SRV 链——非 RT 附件禁 setClearValue（D3D12
    // pOptimizedClearValue 约束，SSR 金字塔同款注释）。
    {
        nvrhi::TextureDesc d;
        d.width = w; d.height = h;
        d.format = nvrhi::Format::D32;
        d.isRenderTarget = true;
        d.initialState = nvrhi::ResourceStates::ShaderResource;
        d.keepInitialState = true;
        d.debugName = "GtaoDepth";
        gtaoDepth_ = device->createTexture(d);
        if (!gtaoDepth_) { outError = "createTexture failed for gtao depth"; return false; }
    }
    // AO ping-pong：R32_FLOAT 半分辨率（typed UAV load 核心保证格式）。
    for (int i = 0; i < 2; ++i) {
        nvrhi::TextureDesc d;
        d.width = (w + 1) / 2;
        d.height = (h + 1) / 2;
        d.format = nvrhi::Format::R32_FLOAT;
        d.isUAV = true;
        d.initialState = nvrhi::ResourceStates::ShaderResource;
        d.keepInitialState = true;
        d.debugName = (i == 0) ? "GtaoAoA" : "GtaoAoB";
        const nvrhi::TextureHandle t = device->createTexture(d);
        if (!t) { outError = "createTexture failed for gtao ao"; return false; }
        if (i == 0) gtaoAoA_ = t; else gtaoAoB_ = t;
    }
    // MRT2 fb：hdrSceneColor_ + gtaoNormal_（无深度——matResolve 无深度态既有
    // 口径，M-RD-RENDER 勘误）。hdr 句柄换新（视口 resize）→ fb 重建（句柄
    // 登记，waterCopySetHdr_ 同款纪律）。
    if (!gtaoFb_ || gtaoFbHdr_ != hdrSceneColor_) {
        nvrhi::FramebufferDesc fb;
        fb.addColorAttachment(hdrSceneColor_);
        fb.addColorAttachment(gtaoNormal_);
        gtaoFb_ = device->createFramebuffer(fb);
        if (!gtaoFb_) { outError = "createFramebuffer failed for gtao fb"; return false; }
        gtaoFbHdr_ = hdrSceneColor_;
    }
    // 纹理句柄已换新：绑定集全部失效重置（set 不可变对象，drawGtao 懒建重建）。
    gtaoSet_ = nullptr;
    gtaoDenoiseSet_ = nullptr;
    gtaoComposeSet_ = nullptr;
    return true;
}

// 懒建 GTAO 管线（三 compute shader/PSO/布局/CB；尺寸无关不随视口重建）。
bool Scene::ensureGtaoPipelines(nvrhi::IDevice* device, const char* shaderSuffix,
                                std::string& outError) {
    if (gtaoPSO_) return true;   // 已建判据（全组一起建/一起败）
    auto gtaoPath = [shaderSuffix](const char* artifact) {
        return nl::core::paths::shaderDir() + "/gtao." + artifact + "." + shaderSuffix;
    };
    auto loadGtao = [&](const char* artifact, nvrhi::ShaderHandle& out) -> bool {
        std::vector<std::uint8_t> blob;
        if (!readFileBytes(gtaoPath(artifact).c_str(), blob)) {
            outError = std::string("failed to load gtao shader ") + artifact +
                       " (" + shaderSuffix + ") from " + nl::core::paths::shaderDir();
            return false;
        }
        nvrhi::ShaderDesc desc;
        desc.setShaderType(nvrhi::ShaderType::Compute).setEntryName("main");
        out = device->createShader(desc, blob.data(), blob.size());
        if (!out) outError = std::string("createShader failed for gtao ") + artifact;
        return out != nullptr;
    };
    if (!loadGtao("csgtao", csGtao_) ||
        !loadGtao("csgtaodenoise", csGtaoDenoise_) ||
        !loadGtao("csgtaocompose", csGtaoCompose_))
        return false;

    // b0 GtaoConstants（volatile 224B：view 64 + invViewProj 64 + camera 16 +
    // size 16 + params 16 + right/up/axis 48。view 槽位保留但不再消费——
    // fp.view 在 pulling/ecs 路径未填（全零曾致 AO≡1.0，2026-11-25 实锤））。
    nvrhi::BufferDesc cbDesc;
    cbDesc.byteSize = 224;
    cbDesc.isConstantBuffer = true;
    cbDesc.isVolatile = true;
    cbDesc.maxVersions = 16;
    cbDesc.debugName = "GtaoConstants";
    gtaoCB_ = device->createBuffer(cbDesc);
    if (!gtaoCB_) { outError = "createBuffer failed for gtao constants"; return false; }

    // 布局：按入口实际消费列（SSR 先例——同文件资源寄存器独占，见 gtao.slang 头）。
    {
        nvrhi::BindingLayoutDesc d;
        d.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0));
        gtaoLayout_ = device->createBindingLayout(d);
        if (!gtaoLayout_) { outError = "createBindingLayout failed for gtao"; return false; }
    }
    {
        nvrhi::BindingLayoutDesc d;
        d.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0));
        gtaoDenoiseLayout_ = device->createBindingLayout(d);
        if (!gtaoDenoiseLayout_) { outError = "createBindingLayout failed for gtao denoise"; return false; }
    }
    {
        nvrhi::BindingLayoutDesc d;
        d.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(1));
        gtaoComposeLayout_ = device->createBindingLayout(d);
        if (!gtaoComposeLayout_) { outError = "createBindingLayout failed for gtao compose"; return false; }
    }
    {
        nvrhi::ComputePipelineDesc p;
        p.setComputeShader(csGtao_).addBindingLayout(gtaoLayout_);
        gtaoPSO_ = device->createComputePipeline(p);
        if (!gtaoPSO_) { outError = "createComputePipeline failed for gtao"; return false; }
    }
    {
        nvrhi::ComputePipelineDesc p;
        p.setComputeShader(csGtaoDenoise_).addBindingLayout(gtaoDenoiseLayout_);
        gtaoDenoisePSO_ = device->createComputePipeline(p);
        if (!gtaoDenoisePSO_) { outError = "createComputePipeline failed for gtao denoise"; return false; }
    }
    {
        nvrhi::ComputePipelineDesc p;
        p.setComputeShader(csGtaoCompose_).addBindingLayout(gtaoComposeLayout_);
        gtaoComposePSO_ = device->createComputePipeline(p);
        if (!gtaoComposePSO_) { outError = "createComputePipeline failed for gtao compose"; return false; }
    }
    return true;
}

// M-ASG2：GTAO 全链。调用前提：pulling_ 链（draw 侧已闸）+ 本帧 HDR/深度已
// 完成（ECS forward 叠画之后、presentTonemap 之前）。非 pulling 调用方不进。
bool Scene::drawGtao(nvrhi::ICommandList* cmd, const FrameParams& params,
                     const nvrhi::Viewport& viewport, std::string& outError) {
    const float vpW = viewport.maxX - viewport.minX;
    const float vpH = viewport.maxY - viewport.minY;
    if (!ensureGtaoTargets(t0Device_, vpW, vpH, outError) ||
        !ensureGtaoPipelines(t0Device_, shaderSuffix_.c_str(), outError))
        return false;

    const std::uint32_t w = gtaoW_, h = gtaoH_;
    const std::uint32_t hw = (w + 1) / 2, hh = (h + 1) / 2;
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);

    // ---- (0) 常量：invViewProj/camera/size/params + 数值推导切片基（世界空间）。
    // ⚠️ 不消费 params.view：该字段在 pulling/ecs 路径未填（main.cpp 只在
    // particles 模式填），全零阵曾致 pC=NaN → NaN 保护全 skip → AO≡1.0
    //（2026-11-25 procviz 全黑实锤）。切片基/proj00 全部由 invViewProj + eye
    // 数值差分推导，与 fp.view 无关。
    nl::math::Mat4 viewProj{}, invViewProj{};
    std::memcpy(viewProj.m, params.viewProj, sizeof(viewProj.m));
    invViewProj = nl::math::inverseMat4(viewProj);

    const float* ivp = invViewProj.m;   // 列主序：m[0..3]=第 0 列
    const auto unproj = [&ivp](float nx, float ny, float nz, float out[3]) {
        const float x = ivp[0]*nx + ivp[4]*ny + ivp[8]*nz + ivp[12];
        const float y = ivp[1]*nx + ivp[5]*ny + ivp[9]*nz + ivp[13];
        const float z = ivp[2]*nx + ivp[6]*ny + ivp[10]*nz + ivp[14];
        const float w = ivp[3]*nx + ivp[7]*ny + ivp[11]*nz + ivp[15];
        const float iw = (w != 0.0f) ? 1.0f / w : 0.0f;
        out[0] = x*iw; out[1] = y*iw; out[2] = z*iw;
    };
    float pNear[3], pFar[3], pL[3], pR[3], pTop[3], pBot[3];
    unproj(0.f, 0.f, 0.f, pNear);
    unproj(0.f, 0.f, 1.f, pFar);
    unproj(-1.f, 0.f, 0.5f, pL);
    unproj(1.f, 0.f, 0.5f, pR);
    unproj(0.f, 1.f, 0.5f, pTop);     // NDC y=+1 = 屏幕上
    unproj(0.f, -1.f, 0.5f, pBot);
    const auto sub3 = [](const float a[3], const float b[3], float o[3]) {
        o[0]=a[0]-b[0]; o[1]=a[1]-b[1]; o[2]=a[2]-b[2];
    };
    const auto nrm3 = [](float v[3]) {
        const float l = std::sqrt(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
        if (l > 1.0e-8f) { v[0]/=l; v[1]/=l; v[2]/=l; }
    };
    float axis[3], right[3], up[3], e0[3], e1[3];
    sub3(pFar, pNear, axis);  nrm3(axis);            // 视轴（指向远方）
    sub3(pR, pL, right);      nrm3(right);           // 屏幕 +x 世界方向
    sub3(pTop, pBot, e0);     nrm3(e0);              // 屏幕 -y（视空间 +y）世界方向
    up[0]=e0[0]; up[1]=e0[1]; up[2]=e0[2];           // up = 屏幕 -y（bevy 视空间 y 同构）

    // proj00 = 2*zv / |pR-pL|（ndc x=±1 同深度两点的视差精确式；
    // zv = 中点沿视轴到眼点距离。等价旧 proj = viewProj×inv(view) 的 P00，
    // 但不再依赖无效的 fp.view）。
    const float mid[3] = {0.5f*(pL[0]+pR[0]), 0.5f*(pL[1]+pR[1]), 0.5f*(pL[2]+pR[2])};
    sub3(mid, params.eye, e1);
    const float zvMid = e1[0]*axis[0] + e1[1]*axis[1] + e1[2]*axis[2];
    float dRL[3]; sub3(pR, pL, dRL);
    const float dRLlen = std::sqrt(dRL[0]*dRL[0] + dRL[1]*dRL[1] + dRL[2]*dRL[2]);
    const float proj00 = (dRLlen > 1.0e-6f && zvMid > 1.0e-4f)
                       ? 2.0f * zvMid / dRLlen : 1.0f;

    float dc[56] = {};
    std::memcpy(dc + 16, invViewProj.m, 64);
    dc[32] = params.eye[0]; dc[33] = params.eye[1]; dc[34] = params.eye[2];
    dc[36] = static_cast<float>(w);  dc[37] = static_cast<float>(h);
    dc[38] = static_cast<float>(hw); dc[39] = static_cast<float>(hh);
    dc[40] = params.gtaoRadius;   // params.x = radius（世界米；--gtao-radius，缺省 2.0）
    dc[41] = 1.0f;        // params.y = intensity
    // params.z = thickness：XeGTAO 口径 = radius 的 15%（delta 归一化空间单位）。
    // bevy ssao.wesl 同式但默认值适配近景（delta≈0.1~5m）；2600m 航拍 delta
    // 数十~2500m，绝对 0.15m 的方向扰动低于 fp32 精度 → fb.y==fb.x → span 恒 0。
    dc[42] = params.gtaoRadius * 0.15f;
    dc[43] = proj00;      // params.w = proj00（数值推导，见上）
    dc[44] = right[0]; dc[45] = right[1]; dc[46] = right[2];   // g_right
    dc[48] = up[0];    dc[49] = up[1];    dc[50] = up[2];      // g_up
    dc[52] = axis[0];  dc[53] = axis[1];  dc[54] = axis[2];    // g_axis
    cmd->writeBuffer(gtaoCB_, dc, sizeof(dc));

    // 绑定集懒建（纹理句柄换新/视口 resize 即重建；ensureGtaoTargets 已置空）。
    if (!gtaoSet_) {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, gtaoCB_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(0, gtaoDepth_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(1, gtaoNormal_))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(0, gtaoAoA_,
                      nvrhi::Format::R32_FLOAT));
        gtaoSet_ = t0Device_->createBindingSet(sd, gtaoLayout_);
        if (!gtaoSet_) { outError = "createBindingSet failed for gtao"; return false; }
    }
    if (!gtaoDenoiseSet_) {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, gtaoCB_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(0, gtaoDepth_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(2, gtaoAoA_,
                      nvrhi::Format::R32_FLOAT))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(0, gtaoAoB_,
                      nvrhi::Format::R32_FLOAT));
        gtaoDenoiseSet_ = t0Device_->createBindingSet(sd, gtaoDenoiseLayout_);
        if (!gtaoDenoiseSet_) { outError = "createBindingSet failed for gtao denoise"; return false; }
    }
    if (!gtaoComposeSet_) {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, gtaoCB_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(2, gtaoAoB_,
                      nvrhi::Format::R32_FLOAT))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(1, hdrSceneColor_,
                      nvrhi::Format::UNKNOWN,
                      nvrhi::TextureSubresourceSet(0, 1, 0,
                          nvrhi::TextureSubresourceSet::AllArraySlices)));
        gtaoComposeSet_ = t0Device_->createBindingSet(sd, gtaoComposeLayout_);
        if (!gtaoComposeSet_) { outError = "createBindingSet failed for gtao compose"; return false; }
    }

    // ---- (1) 深度瞬态拷贝（velocity prepass 先例：显式 CopySource 瞬态声明）。
    // 此刻 = ECS forward 叠画之后 → t0Depth_ 已含全场景深度。
    cmd->setTextureState(t0Depth_, allSub, nvrhi::ResourceStates::CopySource);
    cmd->setTextureState(gtaoDepth_, allSub, nvrhi::ResourceStates::CopyDest);
    cmd->copyTexture(gtaoDepth_, nvrhi::TextureSlice(), t0Depth_, nvrhi::TextureSlice());
    cmd->setTextureState(t0Depth_, allSub, nvrhi::ResourceStates::DepthWrite);
    cmd->setTextureState(gtaoDepth_, allSub, nvrhi::ResourceStates::ShaderResource);

    // ---- (2) 半分辨率 horizon AO（csGtao）。
    cmd->setTextureState(gtaoAoA_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    {
        nvrhi::ComputeState cstate;
        cstate.setPipeline(gtaoPSO_).addBindingSet(gtaoSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((hw + 7u) / 8u, (hh + 7u) / 8u, 1u);
    }
    cmd->setTextureState(gtaoAoA_, allSub, nvrhi::ResourceStates::ShaderResource);

    // ---- (3) 空间降噪（ping → pong，csGtaoDenoise）。
    cmd->setTextureState(gtaoAoB_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    {
        nvrhi::ComputeState cstate;
        cstate.setPipeline(gtaoDenoisePSO_).addBindingSet(gtaoDenoiseSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((hw + 7u) / 8u, (hh + 7u) / 8u, 1u);
    }
    cmd->setTextureState(gtaoAoB_, allSub, nvrhi::ResourceStates::ShaderResource);

    // ---- (4) compose：RMW 乘进 hdrSceneColor_（u1 全替换；hdr 留 UAV 态，
    // presentTonemap 自己转回 SRV——SSR compose 尾注同款）。
    cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    {
        nvrhi::ComputeState cstate;
        cstate.setPipeline(gtaoComposePSO_).addBindingSet(gtaoComposeSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
    }
    return true;
}

// M-GIV0：froxel 体积雾管线懒建（froxel.slang 三 compute 入口；GTAO 先例——
// 已建判据全组一起建/一起败；尺寸无关不随视口重建）。
bool Scene::ensureFroxePipelines(nvrhi::IDevice* device, const char* shaderSuffix,
                                 std::string& outError) {
    if (froxeFillPSO_) return true;
    auto froxePath = [shaderSuffix](const char* artifact) {
        return nl::core::paths::shaderDir() + "/froxel." + artifact + "." + shaderSuffix;
    };
    auto loadFroxe = [&](const char* artifact, nvrhi::ShaderHandle& out) -> bool {
        std::vector<std::uint8_t> blob;
        if (!readFileBytes(froxePath(artifact).c_str(), blob)) {
            outError = std::string("failed to load froxel shader ") + artifact +
                       " (" + shaderSuffix + ") from " + nl::core::paths::shaderDir();
            return false;
        }
        nvrhi::ShaderDesc desc;
        desc.setShaderType(nvrhi::ShaderType::Compute).setEntryName("main");
        out = device->createShader(desc, blob.data(), blob.size());
        if (!out) outError = std::string("createShader failed for froxel ") + artifact;
        return out != nullptr;
    };
    if (!loadFroxe("csfroxefill", csFroxeFill_) ||
        !loadFroxe("csfroxeintegrate", csFroxeInt_) ||
        !loadFroxe("csfroxeresolve", csFroxeResolve_) ||
        !loadFroxe("csfroxefillshadow", csFroxeFillShadow_))
        return false;

    // b0 FroxeConstants（volatile 192B：invViewProj 64 + eye/size/zParams/fog/
    // light/lightCol/ambient 各 16 + M-GIV1 g_shadow 16）。旧入口 blob 不引用
    // g_shadow → slang 消除后 cbuffer 仍 176B，192B 缓冲区共用无害。
    nvrhi::BufferDesc cbDesc;
    cbDesc.byteSize = 192;
    cbDesc.isConstantBuffer = true;
    cbDesc.isVolatile = true;
    cbDesc.maxVersions = 16;
    cbDesc.debugName = "FroxeConstants";
    froxeCB_ = device->createBuffer(cbDesc);
    if (!froxeCB_) { outError = "createBuffer failed for froxe constants"; return false; }

    // 布局：按入口实际消费列（SSR/GTAO 先例——同文件资源寄存器独占）。
    {
        nvrhi::BindingLayoutDesc d;
        d.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0));
        froxeFillLayout_ = device->createBindingLayout(d);
        if (!froxeFillLayout_) { outError = "createBindingLayout failed for froxe fill"; return false; }
    }
    {
        nvrhi::BindingLayoutDesc d;
        d.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(1));
        froxeIntLayout_ = device->createBindingLayout(d);
        if (!froxeIntLayout_) { outError = "createBindingLayout failed for froxe integrate"; return false; }
    }
    {
        nvrhi::BindingLayoutDesc d;
        d.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(2))
            .addItem(nvrhi::BindingLayoutItem::Sampler(0));
        froxeResolveLayout_ = device->createBindingLayout(d);
        if (!froxeResolveLayout_) { outError = "createBindingLayout failed for froxe resolve"; return false; }
    }
    {
        nvrhi::ComputePipelineDesc p;
        p.setComputeShader(csFroxeFill_).addBindingLayout(froxeFillLayout_);
        froxeFillPSO_ = device->createComputePipeline(p);
        if (!froxeFillPSO_) { outError = "createComputePipeline failed for froxe fill"; return false; }
    }
    // M-GIV1：阴影注入 fill（判定 4=A 独立 PSO+布局；b1=shadowConstants_ 直绑
    // psScene 同款 320B CB，t3=shadowMap_ R32F 数组；u0 同原 fill）。
    {
        nvrhi::BindingLayoutDesc d;
        d.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0));
        froxeFillShadowLayout_ = device->createBindingLayout(d);
        if (!froxeFillShadowLayout_) { outError = "createBindingLayout failed for froxe fill shadow"; return false; }
        nvrhi::ComputePipelineDesc p;
        p.setComputeShader(csFroxeFillShadow_).addBindingLayout(froxeFillShadowLayout_);
        froxeFillShadowPSO_ = device->createComputePipeline(p);
        if (!froxeFillShadowPSO_) { outError = "createComputePipeline failed for froxe fill shadow"; return false; }
    }
    {
        nvrhi::ComputePipelineDesc p;
        p.setComputeShader(csFroxeInt_).addBindingLayout(froxeIntLayout_);
        froxeIntPSO_ = device->createComputePipeline(p);
        if (!froxeIntPSO_) { outError = "createComputePipeline failed for froxe integrate"; return false; }
    }
    {
        nvrhi::ComputePipelineDesc p;
        p.setComputeShader(csFroxeResolve_).addBindingLayout(froxeResolveLayout_);
        froxeResolvePSO_ = device->createComputePipeline(p);
        if (!froxeResolvePSO_) { outError = "createComputePipeline failed for froxe resolve"; return false; }
    }
    return true;
}

// M-GIV0：froxel 目标懒建（判定 1=A：XY 每格 16px + Z=64；3D RGBA16F ×2，
// UAV+SRV；深度拷贝 D32——GTAO 同款瞬态 CopySource 口径）。网格随视口尺寸
// 懒建重建；句柄换新 → 绑定集全部失效重置。
bool Scene::ensureFroxeTargets(nvrhi::IDevice* device, float viewportW, float viewportH,
                               std::string& outError) {
    const std::uint32_t w = static_cast<std::uint32_t>(viewportW + 0.5f);
    const std::uint32_t h = static_cast<std::uint32_t>(viewportH + 0.5f);
    if (w == 0 || h == 0) { outError = "froxe: zero viewport"; return false; }
    if (froxeFill_ && froxeW_ == w && froxeH_ == h) return true;   // 懒建判据按视口尺寸
    froxeW_ = w;
    froxeH_ = h;
    froxeGW_ = (w + 15u) / 16u;   // 判定 1：XY 每格 16px（UE 对齐）
    froxeGH_ = (h + 15u) / 16u;
    // froxeGD_ = 64（判定 1；构造缺省，恒定不随视口变）。

    for (int i = 0; i < 2; ++i) {
        nvrhi::TextureDesc d;
        d.width = froxeGW_;
        d.height = froxeGH_;
        d.depth = froxeGD_;
        d.dimension = nvrhi::TextureDimension::Texture3D;
        d.format = nvrhi::Format::RGBA16_FLOAT;
        d.isUAV = true;
        d.initialState = nvrhi::ResourceStates::ShaderResource;
        d.keepInitialState = true;
        d.debugName = (i == 0) ? "FroxeFill" : "FroxeInt";
        const nvrhi::TextureHandle t = device->createTexture(d);
        if (!t) { outError = "createTexture failed for froxe 3d"; return false; }
        if (i == 0) froxeFill_ = t; else froxeInt_ = t;
    }
    {
        nvrhi::TextureDesc d;
        d.width = w; d.height = h;
        d.format = nvrhi::Format::D32;
        d.isRenderTarget = true;
        d.initialState = nvrhi::ResourceStates::ShaderResource;
        d.keepInitialState = true;
        d.debugName = "FroxeDepth";
        froxeDepth_ = device->createTexture(d);
        if (!froxeDepth_) { outError = "createTexture failed for froxe depth"; return false; }
    }
    // 纹理句柄已换新：绑定集全部失效重置（set 不可变对象，drawFroxe 懒建重建）。
    froxeFillSet_ = nullptr;
    froxeIntSet_ = nullptr;
    froxeResolveSet_ = nullptr;
    froxeFillShadowSet_ = nullptr;   // M-GIV1
    return true;
}

// M-GIV0：froxel 体积雾全链（params.froxeDensity > 0 才被调用；GTAO 之后、
// presentTonemap 之前）。判定 4=α：解析高度雾接线零改动，本链 resolve 只做
// col_out = col_in × T + S 的 RMW 串接（第二独立介质）。
bool Scene::drawFroxe(nvrhi::ICommandList* cmd, const FrameParams& params,
                      const nvrhi::Viewport& viewport, std::string& outError) {
    const float vpW = viewport.maxX - viewport.minX;
    const float vpH = viewport.maxY - viewport.minY;
    if (!ensureFroxeTargets(t0Device_, vpW, vpH, outError) ||
        !ensureFroxePipelines(t0Device_, shaderSuffix_.c_str(), outError))
        return false;

    const std::uint32_t w = froxeW_, h = froxeH_;
    const std::uint32_t gw = froxeGW_, gh = froxeGH_, gd = froxeGD_;
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);

    // ---- (0) 常量：invViewProj/eye/size/zParams/fog/light/lightCol/ambient。
    // ⚠️ 不消费 params.view（pulling/ecs 未填，GTAO 2026-11-25 实锤同源教训）；
    // 轴向/射线全部由 invViewProj 数值推导。
    nl::math::Mat4 viewProj{}, invViewProj{};
    std::memcpy(viewProj.m, params.viewProj, sizeof(viewProj.m));
    invViewProj = nl::math::inverseMat4(viewProj);

    const float nearZ = 1.0f;                    // froxel 近平面 1m（指数 Z 起点）
    const float farZ = std::max(params.froxeFar, 4.0f);
    float dc[48] = {};   // M-GIV1：176B→192B（+g_shadow 16B，dxc dumpbin 待验）
    std::memcpy(dc, invViewProj.m, 64);          // g_invViewProj
    dc[16] = params.eye[0]; dc[17] = params.eye[1]; dc[18] = params.eye[2];
    dc[20] = static_cast<float>(w);              // g_size.x = fullW
    dc[21] = static_cast<float>(h);              // g_size.y = fullH
    dc[22] = static_cast<float>(gw);             // g_size.z = GW
    dc[23] = static_cast<float>(gh);             // g_size.w = GH
    dc[24] = nearZ;                              // g_zParams.x = near
    dc[25] = farZ;                               // g_zParams.y = far
    dc[26] = std::log(farZ / nearZ);             // g_zParams.z = ln(far/near)
    dc[27] = static_cast<float>(gd);             // g_zParams.w = GD（切片数）
    dc[28] = std::max(params.froxeDensity, 0.0f);// g_fog.x = density（1/m）
    dc[29] = std::max(params.froxeHeight, 0.5f); // g_fog.y = height 衰减尺度
    dc[30] = 0.0f;                               // g_fog.z = baseY（地面 y=0 口径）
    dc[31] = params.froxePhase;                  // g_fog.w = HG g
    dc[32] = params.lightDir[0];                 // g_light.xyz = 指向光源（direct 同款）
    dc[33] = params.lightDir[1];
    dc[34] = params.lightDir[2];
    dc[35] = 2.5f * params.weatherSunIntensity;  // 基准强度 ×2.5（LightConstants 同源）
    dc[36] = params.weatherSunCol[0];            // g_lightCol.rgb = 灯色
    dc[37] = params.weatherSunCol[1];
    dc[38] = params.weatherSunCol[2];
    dc[39] = 1.0f;                               // g_lightCol.w = 环境系数
    dc[40] = params.weatherHorizon[0];           // g_ambient.rgb = 环境色（地平线同源）
    dc[41] = params.weatherHorizon[1];
    dc[42] = params.weatherHorizon[2];

    // ---- M-GIV1 判定 1=A：键方向灯 shadow 槽匹配。params.lightDir=指向光源；
    // sceneShadowDir_[s]=光照传播方向（init 时 = lights[i].dir = -lightDir 同源）
    // → dot(sceneShadowDir_[s], -lightDir)>0.99 选中，兜底槽 0。dc[44..47] =
    // g_shadow（x=开关 y=槽位）。b2/t7 同帧有效：Scene::draw 无条件写 b2（enabled=0
    // 也写零版），shadow pass 先于主 pass → 本时点数据新鲜。
    float shadowOn = 0.0f;
    float shadowSlot = 0.0f;
    if (params.froxeShadow > 0.5f && shadowCount_ > 0) {
        const float lx = -params.lightDir[0];
        const float ly = -params.lightDir[1];
        const float lz = -params.lightDir[2];
        const float lLen = std::sqrt(lx * lx + ly * ly + lz * lz);
        if (lLen > 1.0e-5f) {
            const float invL = 1.0f / lLen;
            for (std::uint32_t s = 0; s < shadowCount_ && s < kMaxShadowLights; ++s) {
                const float d = sceneShadowDir_[s][0] * lx * invL
                              + sceneShadowDir_[s][1] * ly * invL
                              + sceneShadowDir_[s][2] * lz * invL;
                if (d > 0.99f) { shadowSlot = static_cast<float>(s); break; }
            }
            shadowOn = 1.0f;   // 未命中也兜底槽 0（GIV1-OPTIONS §5 判定 1=A）
        }
    }
    dc[44] = shadowOn;
    dc[45] = shadowSlot;
    // M-GIV1：shadowOn 时键灯方向对齐到命中槽的场景灯（-传播方向 = 指向光源）。
    // --scene 模式 params.lightDir 是全局太阳，与 shadow 槽的场景键灯不同源——
    // 相位方向必须与阴影投影方向一致，否则光柱负空间与相位各向异性错位。
    if (dc[44] > 0.5f) {
        const std::uint32_t s = static_cast<std::uint32_t>(dc[45]);
        dc[32] = -sceneShadowDir_[s][0];
        dc[33] = -sceneShadowDir_[s][1];
        dc[34] = -sceneShadowDir_[s][2];
    }
    cmd->writeBuffer(froxeCB_, dc, sizeof(dc));

    // 绑定集懒建（纹理句柄换新/视口 resize 即重建；ensureFroxeTargets 已置空）。
    if (!froxeFillSet_) {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, froxeCB_))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(0, froxeFill_));
        froxeFillSet_ = t0Device_->createBindingSet(sd, froxeFillLayout_);
        if (!froxeFillSet_) { outError = "createBindingSet failed for froxe fill"; return false; }
    }
    if (!froxeIntSet_) {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, froxeCB_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(1, froxeFill_))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(1, froxeInt_));
        froxeIntSet_ = t0Device_->createBindingSet(sd, froxeIntLayout_);
        if (!froxeIntSet_) { outError = "createBindingSet failed for froxe integrate"; return false; }
    }
    if (!froxeResolveSet_) {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, froxeCB_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(0, froxeDepth_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(2, froxeInt_))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(2, hdrSceneColor_,
                      nvrhi::Format::UNKNOWN,
                      nvrhi::TextureSubresourceSet(0, 1, 0,
                          nvrhi::TextureSubresourceSet::AllArraySlices)))
          .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_));   // 线性（uvw 恒在界内）
        froxeResolveSet_ = t0Device_->createBindingSet(sd, froxeResolveLayout_);
        if (!froxeResolveSet_) { outError = "createBindingSet failed for froxe resolve"; return false; }
    }

    // ---- (1) 深度瞬态拷贝（GTAO 同款：CopySource 瞬态声明；此刻 = ECS 叠画
    // 之后 → 已含全场景深度）。
    cmd->setTextureState(t0Depth_, allSub, nvrhi::ResourceStates::CopySource);
    cmd->setTextureState(froxeDepth_, allSub, nvrhi::ResourceStates::CopyDest);
    cmd->copyTexture(froxeDepth_, nvrhi::TextureSlice(), t0Depth_, nvrhi::TextureSlice());
    cmd->setTextureState(t0Depth_, allSub, nvrhi::ResourceStates::DepthWrite);
    cmd->setTextureState(froxeDepth_, allSub, nvrhi::ResourceStates::ShaderResource);

    // ---- (2) 逐 froxel 散射注入（判定 4=A：--froxel-shadow 选 fill PSO——
    // 关 = 原 csFroxeFill（M-GIV0 口径，零状态扰动）；开 = csFroxeFillShadow
    // （b1 直绑 shadowConstants_，t3 采 shadowMap_；shadowMap_ 于 shadow pass
    // 末态已是 SRV，同命令列表内直接消费）。判定 3=A：不做逐灯 AABB 夹 Z。
    cmd->setTextureState(froxeFill_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    if (dc[44] > 0.5f) {
        if (!froxeFillShadowSet_) {
            nvrhi::BindingSetDesc sd;
            sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, froxeCB_))
              .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, shadowConstants_))
              .addItem(nvrhi::BindingSetItem::Texture_SRV(3, shadowMap_))
              .addItem(nvrhi::BindingSetItem::Texture_UAV(0, froxeFill_));
            froxeFillShadowSet_ = t0Device_->createBindingSet(sd, froxeFillShadowLayout_);
            if (!froxeFillShadowSet_) { outError = "createBindingSet failed for froxe fill shadow"; return false; }
        }
        nvrhi::ComputeState cstate;
        cstate.setPipeline(froxeFillShadowPSO_).addBindingSet(froxeFillShadowSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((gw + 3u) / 4u, (gh + 3u) / 4u, (gd + 3u) / 4u);
    } else {
        nvrhi::ComputeState cstate;
        cstate.setPipeline(froxeFillPSO_).addBindingSet(froxeFillSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((gw + 3u) / 4u, (gh + 3u) / 4u, (gd + 3u) / 4u);
    }
    cmd->setTextureState(froxeFill_, allSub, nvrhi::ResourceStates::ShaderResource);

    // ---- (3) Z 方向积分（csFroxeIntegrate，numthreads 4×4×1）。
    cmd->setTextureState(froxeInt_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    {
        nvrhi::ComputeState cstate;
        cstate.setPipeline(froxeIntPSO_).addBindingSet(froxeIntSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((gw + 3u) / 4u, (gh + 3u) / 4u, 1u);
    }
    cmd->setTextureState(froxeInt_, allSub, nvrhi::ResourceStates::ShaderResource);

    // ---- (4) resolve RMW 串接 hdrSceneColor_（u2 全替换；hdr 留 UAV 态，
    // presentTonemap 自己转回 SRV——GTAO compose 尾注同款）。
    cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::UnorderedAccess);
    {
        nvrhi::ComputeState cstate;
        cstate.setPipeline(froxeResolvePSO_).addBindingSet(froxeResolveSet_);
        cmd->setComputeState(cstate);
        cmd->dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
    }
    return true;
}

void Scene::writeResolveConstants(nvrhi::ICommandList* cmd, const FrameParams& params) {
    // 写 b1 光照常量 + b2 尺寸常量（每帧；原 pulling 分支逐字搬移，两链共享）。
    LightConstants lc{};
    lc.lightDirW[0] = params.lightDir[0];
    lc.lightDirW[1] = params.lightDir[1];
    lc.lightDirW[2] = params.lightDir[2];
    lc.lightColor[0] = params.weatherSunCol[0];   // M-WEA1：天气链灯色（缺省白保形）
    lc.lightColor[1] = params.weatherSunCol[1];
    lc.lightColor[2] = params.weatherSunCol[2];
    lc.lightColor[3] = 2.5f * params.weatherSunIntensity;   // 白光强度 2.5：无 IBL 只剩直射高光
    lc.cameraPos[0] = params.eye[0];
    lc.cameraPos[1] = params.eye[1];
    lc.cameraPos[2] = params.eye[2];
    std::memcpy(lc.baseColorFactor, pbrBaseColorFactor_, sizeof(lc.baseColorFactor));
    lc.mrFactor[0] = pbrMetallicFactor_;
    lc.mrFactor[1] = pbrRoughnessFactor_;
    lc.mrFactor[2] = params.options[0];     // --pbr-naive 对照开关
    cmd->writeBuffer(lightConstants_, &lc, sizeof(lc));

    // M-GAME-FACADE：mc[2]/mc[3] = 窗户距离淡出 LOD 区间（缺省 0/0 = 关保形）。
    const float mc[4] = {static_cast<float>(visW_), static_cast<float>(visH_),
                         params.facadeFadeStart, params.facadeFadeEnd};
    cmd->writeBuffer(matResolveConstants_, mc, sizeof(mc));

    // M-WEA2：b4 RasterFog（raster matResolve 直光雾）32B 全量覆写——与 compute
    // 直光路径 cc[16] 的雾两包同源同值；fogDensity=0（天气关）→ T≡1 保形。
    // ⚠️ 不复用 b3 DirectConstants：共享槽位表加 b3 撞 NVRHI volatile CB 上限
    //（6 个）+ compute layout b3 重复声明（2026-11-14 实测双错误）。
    // M-WEA3（Q-W3-1=A2）：rf[2] = 地面湿度（fogA.z 语义与 compute b3 同）。
    const float rf[8] = {params.weatherFogDensity, params.weatherFogHeight,
                         params.weatherWetness, 0.0f,
                         params.weatherHorizon[0], params.weatherHorizon[1], params.weatherHorizon[2], 0.0f};
    cmd->writeBuffer(rasterFogCB_, rf, sizeof(rf));
}
} // namespace nl::renderer::detail
