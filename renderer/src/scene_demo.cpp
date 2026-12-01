// ============================================================================
// scene_demo.cpp — M-RF0（REFACTOR-PLAN，2026-12-01）：从 scene.cpp 按子系统拆
// 出。内容 = 演示杂项链——reference（离线参考累积）/ compare（对拍）/ mirror
//（后视镜 RTT）/ pip（画中画）四子系统的 init/draw/present/shutdown 全套。纯
// 机械搬移，零行为变化；类不拆（成员声明仍在 scene.hpp）。
#include "scene.hpp"
#include "backend.hpp"       // readFileBytes（两后端共用的字节码读取）

#include "nl/core/log.hpp"
#include "nl/core/paths.hpp" // shaderDir（发版双层解析）
#include "nl/core/ktx2.hpp"  // loadCompareImage：KTX2 基准图（M-RG1）

#ifdef _MSC_VER
#  pragma warning(push, 0)
#endif
#include <stb_image.h>   // loadCompareImage：compare 基准图解码（声明复用 nl_core 展开）
#ifdef _MSC_VER
#  pragma warning(pop)
#endif

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace nl::renderer::detail {
bool Scene::initReference(nvrhi::IDevice* device, const char* shaderSuffix,
                          const char* vsEntry, const char* psEntry,
                          const char* nmeshFile, std::string& outError) {
    if (!initVisbuf(device, shaderSuffix, vsEntry, psEntry, nmeshFile,
                    /*pulling=*/true, outError)) return false;
    reference_ = true;

    if (!initRtPresent(device, shaderSuffix, outError)) return false;

    // csReference（direct.csref）：与 csDirect 同文件、同资源槽位族，仅入口不同。
    const std::string csPath = nl::core::paths::shaderDir() + "/direct.csref." + shaderSuffix;
    std::vector<std::uint8_t> blob;
    if (!readFileBytes(csPath.c_str(), blob)) {
        outError = "failed to load direct.csref (" + std::string(shaderSuffix) +
                   ") from " + nl::core::paths::shaderDir();
        return false;
    }
    nvrhi::ShaderDesc desc;
    desc.setShaderType(nvrhi::ShaderType::Compute).setEntryName("main");
    csReference_ = device->createShader(desc, blob.data(), blob.size());
    if (!csReference_) { outError = "createShader failed for direct.csref"; return false; }

    // M10.3（Q14-1）：direct.csrefgi —— GI 参考入口。同文件同槽位族，绑定面与
    // csReference 完全一致（差异全在 RefConstants 32B 扩容段），管线同 layout。
    {
        const std::string giPath = nl::core::paths::shaderDir() + "/direct.csrefgi." + shaderSuffix;
        std::vector<std::uint8_t> giBlob;
        if (!readFileBytes(giPath.c_str(), giBlob)) {
            outError = "failed to load direct.csrefgi (" + std::string(shaderSuffix) +
                       ") from " + nl::core::paths::shaderDir();
            return false;
        }
        csReferenceGI_ = device->createShader(desc, giBlob.data(), giBlob.size());
        if (!csReferenceGI_) { outError = "createShader failed for direct.csrefgi"; return false; }
    }

    // b3 DirectConstants（64B）：清屏色 + shadow 参数 + M-WEA2 雾 2×float4（每帧覆写）。
    {
        nvrhi::BufferDesc dcDesc;
        dcDesc.byteSize = 64;
        dcDesc.isConstantBuffer = true;
        dcDesc.isVolatile = true;
        dcDesc.maxVersions = 16;
        dcDesc.debugName = "DirectConstants";
        directConstants_ = device->createBuffer(dcDesc);
        if (!directConstants_) { outError = "createBuffer failed for direct constants"; return false; }
    }

    // b4 RefConstants（16B）：samplesPerFrame / samplesStart / samplesDone / pad。
    // ⚠️ M10.3 实锤：这个 CB 跨 compute(b4)/graphics(b1) 两 set 绑定，扩到 32B
    // 双后端 device removed（0x887a0005 / Vulkan 12s/帧后 removed，二分 C 实锤
    // 回 16B 即绿）——GI 参考参数改走独立 16B b5（compute-only，同
    // DirectConstants 32B compute-only 一直安全先例）。
    {
        nvrhi::BufferDesc rcDesc;
        rcDesc.byteSize = 16;
        rcDesc.isConstantBuffer = true;
        rcDesc.isVolatile = true;
        rcDesc.maxVersions = 16;
        rcDesc.debugName = "RefConstants";
        refConstants_ = device->createBuffer(rcDesc);
        if (!refConstants_) { outError = "createBuffer failed for ref constants"; return false; }
    }
    // b5 GIConstants（M10.3 Q14-1 → M-WEA1 48B）：g_refGI + 天穹 zenith/horizon
    //（Q-WE5 已拍板：b5 compute-only 扩容安全；b4 跨阶段禁扩 M10.3 实锤）。
    {
        nvrhi::BufferDesc giDesc;
        giDesc.byteSize = 64;   // M-WEA2：48→64B（+1×float4 高度雾，Q-W2-2）
        giDesc.isConstantBuffer = true;
        giDesc.isVolatile = true;
        giDesc.maxVersions = 16;
        giDesc.debugName = "RefGIConstants";
        refGICB_ = device->createBuffer(giDesc);
        if (!refGICB_) { outError = "createBuffer failed for ref GI constants"; return false; }
    }

    // §2.7 单一 BindingSet：resolve 槽位表 + b3 清屏色 + b4 累积参数 + u0 输出 + t13 TLAS。
    nvrhi::BindingLayoutDesc cDesc;
    addResolveLayoutItems(cDesc);
    cDesc.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(3))
         .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(4))
         .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(5))   // M10.3 GI 常量
         .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0))
         .addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(13));
    refComputeLayout_ = device->createBindingLayout(cDesc);
    if (!refComputeLayout_) {
        outError = "createBindingLayout failed for reference compute"; return false;
    }
    {
        nvrhi::ComputePipelineDesc cpDesc;
        cpDesc.setComputeShader(csReference_).addBindingLayout(refComputeLayout_);
        refPSO_ = device->createComputePipeline(cpDesc);
    }
    if (!refPSO_) { outError = "createComputePipeline failed for reference"; return false; }
    {
        nvrhi::ComputePipelineDesc giDesc;
        giDesc.setComputeShader(csReferenceGI_).addBindingLayout(refComputeLayout_);
        refGIPSO_ = device->createComputePipeline(giDesc);
    }
    if (!refGIPSO_) { outError = "createComputePipeline failed for reference-gi"; return false; }

    // M-PTR0（--pathtrace）：direct.csrefpt —— 路径追踪参考实现。绑定面与
    // csReferenceGI 完全一致（同 layout，差异全在入口逻辑），同管线族第三成员。
    {
        const std::string ptPath = nl::core::paths::shaderDir() + "/direct.csrefpt." + shaderSuffix;
        std::vector<std::uint8_t> ptBlob;
        if (!readFileBytes(ptPath.c_str(), ptBlob)) {
            outError = "failed to load direct.csrefpt (" + std::string(shaderSuffix) +
                       ") from " + nl::core::paths::shaderDir();
            return false;
        }
        csPathTrace_ = device->createShader(desc, ptBlob.data(), ptBlob.size());
        if (!csPathTrace_) { outError = "createShader failed for direct.csrefpt"; return false; }
        nvrhi::ComputePipelineDesc ptDesc;
        ptDesc.setComputeShader(csPathTrace_).addBindingLayout(refComputeLayout_);
        refPTPSO_ = device->createComputePipeline(ptDesc);
    }
    if (!refPTPSO_) { outError = "createComputePipeline failed for pathtrace"; return false; }

    // psRefPresent（rt.psrefpresent）：÷samplesDone 再 gamma 的全屏呈现（复用 vsRtPresent_）。
    auto rtPath = [shaderSuffix](const char* artifact) {
        return nl::core::paths::shaderDir() + "/rt." + artifact + "." + shaderSuffix;
    };
    auto loadRefPresent = [&](const char* artifact, nvrhi::ShaderType type,
                              nvrhi::ShaderHandle& out) -> bool {
        std::vector<std::uint8_t> pb;
        if (!readFileBytes(rtPath(artifact).c_str(), pb)) {
            outError = std::string("failed to load rt shader ") + artifact +
                       " (" + shaderSuffix + ") from " + nl::core::paths::shaderDir();
            return false;
        }
        nvrhi::ShaderDesc pdesc;
        pdesc.setShaderType(type).setEntryName("main");
        out = device->createShader(pdesc, pb.data(), pb.size());
        if (!out) outError = std::string("createShader failed for rt ") + artifact;
        return out != nullptr;
    };
    if (!loadRefPresent("psrefpresent", nvrhi::ShaderType::Pixel, psRefPresent_)) return false;

    // 呈现布局：t1 = rt 目标 SRV（避开 rt.slang 的 t0 TLAS），b1 = RefConstants。
    nvrhi::BindingLayoutDesc pLayoutDesc;
    pLayoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1));
    refPresentLayout_ = device->createBindingLayout(pLayoutDesc);
    if (!refPresentLayout_) { outError = "createBindingLayout failed for ref present"; return false; }

    nl::core::log::infoCh("scene", "reference scene ready (progressive multi-frame direct-light",
                        tlasReady_ ? ", shadow rays via TLAS)" :
                                        ", shadow rays disabled: no TLAS)",
                        " | shader=", shaderSuffix,
                        " | spp/frame=", samplesPerFrame_);
    return true;
}

// M9.2：compute 8x8 dispatch（每帧 samplesPerFrame 条抖动阴影射线）累积进线性 sum
// buffer → presentRefTarget ÷总数 再 gamma。与 drawShadow 同列表顺序（clear vis →
// raster → 本函数），barrier 由 NVRHI 状态跟踪插入。
void Scene::drawReference(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* framebuffer,
                          const nvrhi::Viewport& viewport, const FrameParams& params) {
    if (!rtDevice_ || !framebuffer || !refPSO_ || refFailed_) return;

    // TLAS 未就绪 → 无阴影射线，参考图退化为无硬阴影直光（与 shadow 同口径降级）。
    if (!tlasReady_) {
        if (!refNoTlasLogged_) {
            nl::core::log::infoCh("scene", "reference: TLAS not ready (no RT support or no fallback "
                                "geometry) -- shadow rays disabled");
            refNoTlasLogged_ = true;
        }
        return;
    }

    std::string err;
    const float vpW = viewport.maxX - viewport.minX;
    const float vpH = viewport.maxY - viewport.minY;
    if (!ensureRtTargets(rtDevice_, vpW, vpH, err)) {
        nl::core::log::deviceError("reference", err);
        refFailed_ = true;
        return;
    }
    if (rtW_ != visW_ || rtH_ != visH_) {
        nl::core::log::deviceError("reference", "rt target size != vis buffer size");
        refFailed_ = true;
        return;
    }

    // 尺寸版本闸：resize 时 rtTarget_ 换新 → set 重建；samplesDone_ 归零（首帧覆盖残值）。
    if (!refComputeSet_ || refW_ != rtW_ || refH_ != rtH_) {
        nvrhi::BindingSetDesc sd;
        addResolveSetItems(sd);
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(3, directConstants_))
          .addItem(nvrhi::BindingSetItem::ConstantBuffer(4, refConstants_))
          .addItem(nvrhi::BindingSetItem::ConstantBuffer(5, refGICB_))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(0, rtTarget_,
                                                      nvrhi::Format::RGBA32_FLOAT))
          .addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(13, tlas_));
        refComputeSet_ = rtDevice_->createBindingSet(sd, refComputeLayout_);
        if (!refComputeSet_) {
            nl::core::log::deviceError("reference", "createBindingSet failed for ref compute set");
            refFailed_ = true;
            return;
        }
        refW_ = rtW_;
        refH_ = rtH_;
        samplesDone_ = 0;   // 新尺寸：重新累积
    }

    writeResolveConstants(cmd, params);
    writeWaterConstants(cmd, params);   // M-WAT1：b7 恒写（volatile CB 写前用禁）
    // M-WEA2：[8..15] 雾 fogA=(density/height/wetness/0) + fogB=(地平线色 rgb/0)——
    // 天气关缺省 density=0/wetness=0 → T≡1 + 湿化恒等 → 逐像素 bytes 保形（Q-WE5 闸门）。
    // M-WEA3（Q-W3-1=A2）：fogA.z = 地面湿度（湿材质直光侧消费）。
    const float cc[16] = {params.clearColor[0], params.clearColor[1],
                          params.clearColor[2], params.clearColor[3],
                          0.01f, 50.0f, 0.0f, 0.0f,
                          params.weatherFogDensity, params.weatherFogHeight,
                          params.weatherWetness, 0.0f,
                          params.weatherHorizon[0], params.weatherHorizon[1], params.weatherHorizon[2], 0.0f};
    cmd->writeBuffer(directConstants_, cc, sizeof(cc));

    // RefConstants：本帧起点 = 已累积总数（保证每帧抖动不同）；结束 = 起点 + spp。
    // M10.3 32B：[4] = GI 参考参数（Q14-1 拍板统一暖灰 + ambient，probe_gather
    // gcb[24..26] / probe_trace tcb[8..10] 同源硬编码；csref 入口只读前 16B 不受影响）。
    const std::uint32_t start = samplesDone_;
    const std::uint32_t done  = start + samplesPerFrame_;
    const std::uint32_t rc[4] = {samplesPerFrame_, start, done, 0u};
    cmd->writeBuffer(refConstants_, rc, sizeof(rc));
    // b5 GI 常量（M10.3 Q14-1）：像素侧 albedo（统一暖灰，probe_gather gcb[24..26] /
    // probe_trace tcb[8..10] 同源硬编码）+ ambient（probe trace g_traceHitMat.a 同源）。
    // M-WEA1：[4..11] 天穹 zenith/horizon（FrameParams 字段读，缺省 M10.1 保形）。
    const float gi[16] = {0.45f, 0.39f, 0.30f, params.lightDir[3],
                          params.weatherZenith[0], params.weatherZenith[1], params.weatherZenith[2], 0.0f,
                          params.weatherHorizon[0], params.weatherHorizon[1], params.weatherHorizon[2], 0.0f,
                          params.weatherFogDensity, params.weatherFogHeight, 0.0f, 0.0f};
    cmd->writeBuffer(refGICB_, gi, sizeof(gi));

    // M-PERF1：csRefGI pass 计时（reference / reference-gi 累积 dispatch 段）。
    const bool ptRef = passTimers_.begin(cmd, PassTimers::kPassRefGI);
    nvrhi::ComputeState cstate;
    // M-PTR0：pathTrace 优先于 referenceGI（三态：pt / gi / 直光参考）。
    cstate.setPipeline(params.pathTrace ? refPTPSO_
                                        : (params.referenceGI ? refGIPSO_ : refPSO_))
              .addBindingSet(refComputeSet_);
    cmd->setComputeState(cstate);
    cmd->dispatch((rtW_ + 7) / 8, (rtH_ + 7) / 8, 1);
    if (ptRef) passTimers_.end(cmd, PassTimers::kPassRefGI);

    if (!presentRefTarget(cmd, framebuffer, viewport, err)) {
        nl::core::log::deviceError("reference", err);
        refFailed_ = true;
    }

    samplesDone_ = done;
    refFramesTarget_ = (params.refFrames > 0) ? static_cast<std::uint32_t>(params.refFrames) : 0;
    const float totalTarget = static_cast<float>(refFramesTarget_) * static_cast<float>(samplesPerFrame_);
    refProgress_ = (totalTarget > 0.0f) ? (static_cast<float>(samplesDone_) / totalTarget) : 0.0f;
    // 进度日志（截图模式 HUD 关，靠日志看累积进度；每 8 帧一次避免刷屏）。
    if (refFramesTarget_ > 0 && (samplesDone_ % (samplesPerFrame_ * 8) == 0 ||
                                 samplesDone_ >= totalTarget)) {
        // M-PTR0：pathTrace 前缀（进度日志是机器断言锚之一）。
        nl::core::log::infoCh("scene", params.pathTrace ? "pathtrace: "
                                          : (params.referenceGI ? "reference-gi: " : "reference: "),
                            samplesDone_, " / ", static_cast<std::uint32_t>(totalTarget),
                            " spp (", static_cast<int>(refProgress_ * 100.0f), "%)");
    }
}

bool Scene::presentRefTarget(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* framebuffer,
                             const nvrhi::Viewport& viewport, std::string& outError) {
    if (!rtDevice_ || !framebuffer || !rtTarget_ || !refPresentSet_) {
        outError = "presentRefTarget: missing device/framebuffer/target/set";
        return false;
    }
    if (!refPresentPSO_) {
        const nvrhi::FramebufferInfo info = framebuffer->getFramebufferInfo();
        nvrhi::GraphicsPipelineDesc pDesc;
        pDesc.setPrimType(nvrhi::PrimitiveType::TriangleStrip)
             .setVertexShader(vsRtPresent_)
             .setFragmentShader(psRefPresent_)
             .addBindingLayout(refPresentLayout_);
        pDesc.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setFillMode(nvrhi::RasterFillMode::Solid)
            .setCullMode(nvrhi::RasterCullMode::None);
        refPresentPSO_ = rtDevice_->createGraphicsPipeline(pDesc, info);
        if (!refPresentPSO_) {
            outError = "createGraphicsPipeline failed for ref present";
            return false;
        }
    }
    nvrhi::GraphicsState pstate;
    pstate.setPipeline(refPresentPSO_)
          .setFramebuffer(framebuffer)
          .addBindingSet(refPresentSet_);
    pstate.viewport.addViewportAndScissorRect(viewport);
    cmd->setGraphicsState(pstate);
    nvrhi::DrawArguments vargs;
    vargs.setVertexCount(4);   // triangle-strip 覆盖四边形
    noteDraw();  // M-TR0 K1: draw-call counter
    cmd->draw(vargs);
    return true;
}

// ============================================================================
// M10.3（Q14-2）：--compare <png> 右半参考图贴片。stb_image 解码 → RGBA8 纹理；
// drawCompareImage 懒建 shader/PSO/set（vsRtPresent_ 不依赖 initRtPresent——
// probe 链也可用），画在 presentTonemap / presentRefTarget 之后、HUD 之前。
// 右半呈现 = viewport/scissor 裁剪（PSO 显式关深度/模板——NVRHI 默认开深度，
// 不关会被 depth_ 残留深度吞掉 quad；shader 无 discard）。加载失败 / 未加载
// = 全 live 不受影响。
// ============================================================================
bool Scene::loadCompareImage(const char* path, std::string& outError) {
    if (!path || !*path) { outError = "compare: empty path"; return false; }
    comparePath_ = path;   // M-EFF1.2：热重载匹配用
    int w = 0, h = 0, comp = 0;
    stbi_uc* pixels = stbi_load(path, &w, &h, &comp, 4);   // 强制 RGBA8
    if (!pixels) {
        outError = std::string("compare: stbi_load failed for ") + path;
        return false;
    }
    // M-TOOL0 修复（2026-11-27）：device 惰性化后（normal 模式首帧才有
    // probeDevice_/rtDevice_）→ load 段一律不建纹，只存 CPU 侧 desc；纹理
    // 统一推迟到首帧 drawCompareImage 懒建（与 PSO 懒建同纪律）。任何调用
    // 时机（init 前后/热重载）语义一致，像素行为不变。
    const std::size_t bytes = static_cast<std::size_t>(w) * h * 4u;
    compareFormat_ = nvrhi::Format::RGBA8_UNORM;
    comparePixels_.assign(pixels, pixels + bytes);
    stbi_image_free(pixels);
    comparePendingUpload_ = true;
    compareTexPendingCreate_ = true;
    compareW_ = static_cast<std::uint32_t>(w);
    compareH_ = static_cast<std::uint32_t>(h);
    compareRowPitch_ = static_cast<std::size_t>(w) * 4u;
    nl::core::log::infoCh("scene", "compare: loaded ", path, " (", w, "x", h, ")");
    return true;
}

// M-RG1：--ktx2 <file>。解析 KTX2（vkFormat 145/146 BC7；M-TOOL2 扩
// cubemap faceCount=6 + Zstd 超压缩——zstd 在 parse 内已解压，这里拿到的
// 恒为 BC7 原始块），建 BC7_UNORM[_SRGB] 纹理，块字节原样 writeTexture——
// GPU 硬件解 BC7，运行时零解码。2D 复用 compare 通道的 shader/PSO/set
//（采样同一张 SRV）；cubemap 逐面 set + 右半屏 3×2 网格（见 drawCompareImage）。
// 只上传 level 0（多级 mip 的逐级上传挂账）。失败原因进 outError。
bool Scene::loadKtx2Image(const char* path, std::string& outError) {
    nl::core::ktx2::Image img;
    if (!nl::core::ktx2::loadFile(path, img, outError)) return false;
    // M-TOOL0 修复（2026-11-27）：同 loadCompareImage——device 惰性化后 load
    // 段一律不建纹，只存 CPU 侧 desc；纹理首帧 drawCompareImage 懒建。
    compareFormat_ = img.srgb ? nvrhi::Format::BC7_UNORM_SRGB : nvrhi::Format::BC7_UNORM;
    compareIsCube_ = (img.faceCount == 6);

    // 单 level 足够验证端到端；多级 mip 的 case 当前 test card 不用，拒绝在
    // 解析层未做（>1 级仍可载），这里只上传 level 0，后续 M-RG1.x 扩逐级。
    comparePixels_ = std::move(img.levels[0]);
    comparePendingUpload_ = true;
    compareTexPendingCreate_ = true;
    compareW_ = img.width;
    compareH_ = img.height;
    compareRowPitch_ = static_cast<std::size_t>((img.width + 3u) / 4u) * 16u;
    nl::core::log::infoCh("scene", "ktx2: loaded ", path, " (", img.width, "x", img.height,
                          ", ", img.srgb ? "BC7_SRGB" : "BC7_UNORM",
                          compareIsCube_ ? ", cubemap 6 faces" : ", 2D", ")");
    return true;
}

void Scene::drawCompareImage(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* framebuffer,
                             const nvrhi::Viewport& viewport) {
    // probe 链只设 probeDevice_（rtDevice_ 是 rt/shadow/reference 链成员）——
    // 两条链都要能画 compare 贴片。
    nvrhi::IDevice* dev = probeDevice_ ? probeDevice_ : rtDevice_;
    // M-TOOL2：normal 模式不走 initScene → 账本在此兜底登记（幂等）。
    ensureHotLedger();
    // M-TOOL0 修复：load 段 deferred 后纹理在此懒建（首帧 device 已就绪）。
    if (compareTexPendingCreate_ && dev) {
        compareTexPendingCreate_ = false;
        if (compareIsCube_) {
            // M-TOOL2：每面一张独立 2D 纹理。不用 isCubeMap——DX12 TEXTURECUBE
            // SRV 无逐面选择能力、Vulkan view type 只随 texture dimension
            //（NVRHI 不按子资源调 view type），逐面采样必须 2D 纹理。
            for (std::uint32_t f = 0; f < 6; ++f) {
                nvrhi::TextureDesc td;
                td.width  = compareW_;
                td.height = compareH_;
                td.format = compareFormat_;
                td.initialState = nvrhi::ResourceStates::CopyDest;
                td.keepInitialState = true;
                td.debugName = "CompareRefCubeFace";
                compareCubeTex_[f] = dev->createTexture(td);
                if (!compareCubeTex_[f]) {
                    nl::core::log::deviceError("compare", "deferred createTexture failed (cube)");
                    compareFailed_ = true;
                    comparePixels_.clear();
                    comparePixels_.shrink_to_fit();
                    comparePendingUpload_ = false;
                    return;
                }
            }
        } else {
            nvrhi::TextureDesc td;
            td.width  = compareW_;
            td.height = compareH_;
            td.format = compareFormat_;
            // 建纹同列表后续 upload：initialState=CopyDest（0x87d 第一坑同款纪律：
            // 上传与状态转换不跨列表）。
            td.initialState = nvrhi::ResourceStates::CopyDest;
            td.keepInitialState = true;
            td.debugName = "CompareRefImage";
            compareTex_ = dev->createTexture(td);
            if (!compareTex_) {
                nl::core::log::deviceError("compare", "deferred createTexture failed");
                compareFailed_ = true;
                comparePixels_.clear();
                comparePixels_.shrink_to_fit();
                comparePendingUpload_ = false;
                return;
            }
        }
    }
    if (!dev || !framebuffer || compareFailed_) return;
    if (compareIsCube_ ? !compareCubeTex_[0] : !compareTex_) return;
    // 首帧像素上传 + SRV 状态转换（同列表——M-PT2 同款纪律）。
    if (comparePendingUpload_) {
        if (compareIsCube_) {
            // M-TOOL2：level0 数据 6 面顺排（BC7 rowPitch = ceil(w/4)*16，每面
            // rows = ceil(h/4)），逐面独立纹理上传。
            const std::size_t rows = (static_cast<std::size_t>(compareH_) + 3u) / 4u;
            const std::size_t faceBytes = compareRowPitch_ * rows;
            for (std::uint32_t f = 0; f < 6; ++f) {
                cmd->beginTrackingTextureState(compareCubeTex_[f], nvrhi::AllSubresources,
                                               nvrhi::ResourceStates::CopyDest);
                cmd->writeTexture(compareCubeTex_[f], 0, 0,
                                  comparePixels_.data() + f * faceBytes,
                                  compareRowPitch_);
                cmd->setTextureState(compareCubeTex_[f], nvrhi::AllSubresources,
                                     nvrhi::ResourceStates::ShaderResource);
            }
        } else {
            cmd->beginTrackingTextureState(compareTex_, nvrhi::AllSubresources,
                                           nvrhi::ResourceStates::CopyDest);
            cmd->writeTexture(compareTex_, 0, 0, comparePixels_.data(),
                              compareRowPitch_ ? compareRowPitch_ : static_cast<std::size_t>(compareW_) * 4u);
            cmd->setTextureState(compareTex_, nvrhi::AllSubresources,
                                 nvrhi::ResourceStates::ShaderResource);
        }
        comparePixels_.clear();
        comparePixels_.shrink_to_fit();
        comparePendingUpload_ = false;
    }
    // 懒建：shader + sampler + layout + set + PSO（一次性）。vsRtPresent_ 复用
    //（probe 链未建时懒加载到同一成员——与 initRtPresent 同一产物 rt.vsrtpresent）。
    // M-TOOL2：cube 模式 set 面 = 6 个逐面子资源 set；2D 维持单 set。
    const bool cubeSetsMissing =
        compareIsCube_ ? (!compareCubeSets_[0] || !compareCubeSets_[5]) : false;
    if (!psCompare_ || !compareLayout_ || cubeSetsMissing ||
        (!compareIsCube_ && !compareSet_)) {
        if (!psCompare_) {
            std::vector<std::uint8_t> pb, vb;
            const std::string psPath = nl::core::paths::shaderDir() + "/rt.pscompare." +
                                       shaderSuffix_;
            const std::string vsPath = nl::core::paths::shaderDir() + "/rt.vsrtpresent." +
                                       shaderSuffix_;
            if (!readFileBytes(psPath.c_str(), pb) || !readFileBytes(vsPath.c_str(), vb)) {
                nl::core::log::deviceError("compare", "failed to load rt.pscompare/vsrtpresent");
                compareFailed_ = true;
                return;
            }
            nvrhi::ShaderDesc sdesc;
            sdesc.setShaderType(nvrhi::ShaderType::Pixel).setEntryName("main");
            psCompare_ = dev->createShader(sdesc, pb.data(), pb.size());
            sdesc.setShaderType(nvrhi::ShaderType::Vertex);
            vsRtPresent_ = dev->createShader(sdesc, vb.data(), vb.size());
            if (!psCompare_ || !vsRtPresent_) {
                nl::core::log::deviceError("compare", "createShader failed");
                compareFailed_ = true;
                return;
            }
            nvrhi::SamplerDesc samDesc;
            samDesc.setAllFilters(true)   // Linear min/mag/mip
                   .setAllAddressModes(nvrhi::SamplerAddressMode::Clamp);
            compareSampler_ = dev->createSampler(samDesc);
            if (!compareSampler_) {
                nl::core::log::deviceError("compare", "createSampler failed");
                compareFailed_ = true;
                return;
            }
            nvrhi::BindingLayoutDesc cd;
            cd.setVisibility(nvrhi::ShaderType::All)
              .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
              .addItem(nvrhi::BindingLayoutItem::Sampler(0));
            compareLayout_ = dev->createBindingLayout(cd);
            if (!compareLayout_) {
                nl::core::log::deviceError("compare", "createBindingLayout failed");
                compareFailed_ = true;
                return;
            }
            if (compareIsCube_) {
                // M-TOOL2：逐面 set——每面一张独立 2D 纹理（全子资源），采样器共用。
                // 缺哪面补哪面（热更置空后逐面懒建重建）。
                for (std::uint32_t f = 0; f < 6; ++f) {
                    if (compareCubeSets_[f]) continue;
                    nvrhi::BindingSetDesc csd;
                    csd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, compareCubeTex_[f]))
                       .addItem(nvrhi::BindingSetItem::Sampler(0, compareSampler_));
                    compareCubeSets_[f] = dev->createBindingSet(csd, compareLayout_);
                    if (!compareCubeSets_[f]) {
                        nl::core::log::deviceError("compare", "createBindingSet failed (cube face)");
                        compareFailed_ = true;
                        return;
                    }
                }
            } else {
                nvrhi::BindingSetDesc csd;
                csd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, compareTex_))
                   .addItem(nvrhi::BindingSetItem::Sampler(0, compareSampler_));
                compareSet_ = dev->createBindingSet(csd, compareLayout_);
                if (!compareSet_) {
                    nl::core::log::deviceError("compare", "createBindingSet failed");
                    compareFailed_ = true;
                    return;
                }
            }
        }
        if (!comparePSO_) {
            const nvrhi::FramebufferInfo info = framebuffer->getFramebufferInfo();
            nvrhi::GraphicsPipelineDesc pd;
            pd.setPrimType(nvrhi::PrimitiveType::TriangleStrip)
              .setVertexShader(vsRtPresent_)
              .setFragmentShader(psCompare_)
              .addBindingLayout(compareLayout_);
            pd.renderState.rasterState
                .setFrontCounterClockwise(true)
                .setFillMode(nvrhi::RasterFillMode::Solid)
                .setCullMode(nvrhi::RasterCullMode::None);
            // 参考图是叠在最终画面上的 overlay——显式关深度/模板（NVRHI 默认
            // depthTestEnable=true，与 blit/refpresent 前例同款纪律）。
            pd.renderState.depthStencilState
                .disableDepthTest()
                .disableDepthWrite()
                .disableStencil();
            comparePSO_ = dev->createGraphicsPipeline(pd, info);
            if (!comparePSO_) {
                nl::core::log::deviceError("compare", "createGraphicsPipeline failed");
                compareFailed_ = true;
                return;
            }
        }
    }
    nvrhi::GraphicsState pstate;
    pstate.setPipeline(comparePSO_)
          .setFramebuffer(framebuffer)
          .addBindingSet(compareSet_);
    // viewport/scissor 裁到右半屏：quad 仍是全屏 strip，但只光栅化右半——
    // shader 无 discard、uv 直接 [0,1] 映射参考图全幅（见 rt.slang psCompare）。
    const float halfMinX = (viewport.minX + viewport.maxX) * 0.5f;
    // M-TOOL2：cubemap = 右半屏 3×2 网格逐面呈现（每面一次 draw，viewport 裁剪；
    // 单面纵横比随格子拉伸——显示语义，不影响采样正确性）。
    if (compareIsCube_) {
        const float halfW = viewport.maxX - halfMinX;
        const float halfH = viewport.maxY - viewport.minY;
        const float cw = halfW / 3.0f, ch = halfH / 2.0f;
        for (std::uint32_t f = 0; f < 6; ++f) {
            nvrhi::GraphicsState gstate;
            gstate.setPipeline(comparePSO_)
                  .setFramebuffer(framebuffer)
                  .addBindingSet(compareCubeSets_[f]);
            const std::uint32_t col = f % 3u, row = f / 3u;
            const nvrhi::Viewport cell(
                halfMinX + static_cast<float>(col) * cw,
                halfMinX + static_cast<float>(col + 1u) * cw,
                viewport.minY + static_cast<float>(row) * ch,
                viewport.minY + static_cast<float>(row + 1u) * ch,
                0.0f, 1.0f);
            gstate.viewport.addViewportAndScissorRect(cell);
            cmd->setGraphicsState(gstate);
            nvrhi::DrawArguments vargs;
            vargs.setVertexCount(4);
            noteDraw();  // M-TR0 K1: draw-call counter
            cmd->draw(vargs);
        }
        return;
    }
    const nvrhi::Viewport halfViewport(halfMinX, viewport.maxX,
                                       viewport.minY, viewport.maxY, 0.0f, 1.0f);
    pstate.viewport.addViewportAndScissorRect(halfViewport);
    cmd->setGraphicsState(pstate);
    nvrhi::DrawArguments vargs;
    vargs.setVertexCount(4);
    noteDraw();  // M-TR0 K1: draw-call counter
    cmd->draw(vargs);
}

// ============================================================================
// M-RT0（S8.3）：后视镜 render-to-texture（--mirror，缺省整组不建）
//   分工：drawMirror 复用 sceneBatches_ + pipelineSceneBack_ 把背面视角画进独立
//   半分辨率 RT；presentMirror 用 rt.psmirror 把 RT 贴到屏幕右下角。
//   格式勘误（Q3 默认 RGBA8 → 实做 RGBA32F）：scene PSO 锁 RGBA32F+D32，换格式
//   要重建整套 PSO/set；同格式零新管线、半分辨率仍省 3/4 像素。
//   状态纪律：mirrorTex_ 不设 permanent，逐帧 beginTracking(RenderTarget→SRV)，
//   与 hdrSceneColor_ 同款（§2.15/§2.19）；深度自带、不碰后端永驻 depth_。
// ============================================================================
void Scene::drawMirror(nvrhi::ICommandList* cmd, const FrameParams& params,
                       float viewportW, float viewportH, std::string& outError) {
    if (!params.mirrorEnable || !sceneMode_ || sceneBatches_.empty() || !pipelineSceneBack_)
        return;
    nvrhi::IDevice* dev = t0Device_ ? t0Device_ : rtDevice_;
    if (!dev) return;
    if (mirrorFailed_) return;

    const std::uint32_t w = std::max(1u, static_cast<std::uint32_t>(viewportW * 0.5f + 0.5f));
    const std::uint32_t h = std::max(1u, static_cast<std::uint32_t>(viewportH * 0.5f + 0.5f));
    if (mirrorTex_ && mirrorFb_ && mirrorW_ == w && mirrorH_ == h) {
        // 复用；资源随视口 resize 懒重建（同 ensureRtTargets 口径）。
    } else {
        // 先释放旧句柄（device 存活期，S15 UAF 纪律）；逆序：fb → tex → depth。
        mirrorFb_ = nullptr;
        mirrorTex_ = nullptr;
        mirrorDepth_ = nullptr;
        mirrorW_ = w; mirrorH_ = h; mirrorTexSRV_ = false;

        nvrhi::TextureDesc td;
        td.width = w; td.height = h;
        td.format = nvrhi::Format::RGBA32_FLOAT;   // 与 scene PSO hdrInfo 同格式（复用 pipelineSceneBack_）
        td.isRenderTarget = true;
        td.initialState = nvrhi::ResourceStates::ShaderResource;
        td.keepInitialState = true;
        td.setClearValue(nvrhi::Color(0.f, 0.f, 0.f, 1.f));
        td.debugName = "MirrorColor";
        mirrorTex_ = dev->createTexture(td);
        nvrhi::TextureDesc dd;
        dd.width = w; dd.height = h;
        dd.format = nvrhi::Format::D32;
        dd.isRenderTarget = true;
        dd.initialState = nvrhi::ResourceStates::DepthWrite;
        dd.keepInitialState = true;
        dd.setClearValue(nvrhi::Color(1.0f));
        dd.debugName = "MirrorDepth";
        mirrorDepth_ = dev->createTexture(dd);
        if (!mirrorTex_ || !mirrorDepth_) {
            nl::core::log::deviceError("mirror", "createTexture failed for mirror RT");
            mirrorFailed_ = true; return;
        }
        nvrhi::FramebufferDesc fbd;
        fbd.addColorAttachment(mirrorTex_);
        fbd.setDepthAttachment(mirrorDepth_);
        mirrorFb_ = dev->createFramebuffer(fbd);
        if (!mirrorFb_) {
            nl::core::log::deviceError("mirror", "createFramebuffer failed");
            mirrorFailed_ = true; return;
        }
    }

    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    // 状态范式严格照抄 beginHdrSceneTarget（双后端零错误验证过）：资源
    // initialState=SRV+keepInitialState → 每帧列表开头恒 SRV，故 beginTracking
    // 恒声明 SRV（不可用 mirrorTexSRV_ 条件值——首帧 false 会声明 RT 与真实
    // 布局错位，DX12 ClearRenderTargetView 报 barrier access deviceErrors=2）。
    cmd->beginTrackingTextureState(mirrorTex_, allSub, nvrhi::ResourceStates::ShaderResource);
    cmd->clearTextureFloat(mirrorTex_, allSub, nvrhi::Color(0.f, 0.f, 0.f, 1.f));
    cmd->clearDepthStencilTexture(mirrorDepth_, nvrhi::TextureSubresourceSet(),
                                  true, 1.0f, false, 0);
    cmd->setTextureState(mirrorTex_, allSub, nvrhi::ResourceStates::RenderTarget);

    // mirrorMvp 写进同一 constants_（主 pass 已完成，本帧不再画主场景，无冲突）。
    // b2 阴影常量 / sceneLights 状态已由主 pass 登记，复用即可。
    SceneConstants cb{};
    std::memcpy(cb.mvp, params.mirrorMvp, sizeof(cb.mvp));
    const float identity[16] = { 1.f,0.f,0.f,0.f, 0.f,1.f,0.f,0.f,
                                 0.f,0.f,1.f,0.f, 0.f,0.f,0.f,1.f };
    std::memcpy(cb.model, identity, sizeof(cb.model));
    std::memcpy(cb.lightDir, params.lightDir, sizeof(cb.lightDir));
    cmd->writeBuffer(constants_, &cb, sizeof(cb));

    // 逐 batch 绘制（与 sceneMode 主 pass 完全同款，只换 fb + viewport + mvp）。
    const nvrhi::Viewport mView(static_cast<float>(w), static_cast<float>(h));
    for (const SceneMeshBatch& b : sceneBatches_) {
        if (b.alphaBlend) continue;   // G8：mirror 只有不透明管线（pipelineSceneBack_），
                                      // 网面会被画成实心板——与主 pass 跳过口径一致
        nvrhi::GraphicsState bs;
        bs.setPipeline(pipelineSceneBack_)
          .setFramebuffer(mirrorFb_)
          .addBindingSet(b.set)
          .addVertexBuffer(nvrhi::VertexBufferBinding()
              .setBuffer(b.vb).setSlot(0).setOffset(0))
          .setIndexBuffer(nvrhi::IndexBufferBinding()
              .setBuffer(b.ib).setFormat(nvrhi::Format::R32_UINT).setOffset(0));
        bs.viewport.addViewportAndScissorRect(mView);
        cmd->setGraphicsState(bs);
        nvrhi::DrawArguments args;
        args.setVertexCount(b.indexCount).setInstanceCount(b.instanceCount);
        noteDraw();
        cmd->drawIndexed(args);
    }
    mirrorTexSRV_ = false;   // 本列表末态 = RenderTarget（presentMirror 会切回 SRV）
    static bool mirrorLogged = false;
    if (!mirrorLogged) {
        mirrorLogged = true;
        nl::core::log::infoCh("mirror", "mirror pass ready: ", w, "x", h,
                              " batches=", sceneBatches_.size());
    }
}

void Scene::presentMirror(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* framebuffer,
                          const nvrhi::Viewport& fullViewport) {
    // 调用守卫在 backend（仅 frame.mirrorEnable 时调）；本函数只查资源就绪。
    if (!mirrorTex_ || !mirrorFb_ || !framebuffer || mirrorFailed_) return;
    nvrhi::IDevice* dev = t0Device_ ? t0Device_ : rtDevice_;
    if (!dev) return;
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    // mirrorTex_ 末态：drawMirror 收尾是 RenderTarget → 切 SRV 供 blit 采样。
    cmd->setTextureState(mirrorTex_, allSub, nvrhi::ResourceStates::ShaderResource);
    mirrorTexSRV_ = true;

    if (!psMirror_ || !vsRtPresent_) {
        // vsRtPresent_ 通常由 T0 ensurePipelines 加载；t0 回落直渲时可能为空，
        // 这里照 compare 懒建范式补齐（两后端共用同一 ps/vs 字节码）。
        std::vector<std::uint8_t> pb, vb;
        const std::string psPath = nl::core::paths::shaderDir() + "/rt.psmirror." + shaderSuffix_;
        if (!readFileBytes(psPath.c_str(), pb)) {
            nl::core::log::deviceError("mirror", "failed to load rt.psmirror");
            mirrorFailed_ = true; return;
        }
        nvrhi::ShaderDesc sd;
        sd.setShaderType(nvrhi::ShaderType::Pixel).setEntryName("main");
        if (!psMirror_) psMirror_ = dev->createShader(sd, pb.data(), pb.size());
        if (!vsRtPresent_) {
            const std::string vsPath = nl::core::paths::shaderDir() + "/rt.vsrtpresent." + shaderSuffix_;
            if (readFileBytes(vsPath.c_str(), vb)) {
                sd.setShaderType(nvrhi::ShaderType::Vertex);
                vsRtPresent_ = dev->createShader(sd, vb.data(), vb.size());
            }
        }
        if (!psMirror_ || !vsRtPresent_) {
            nl::core::log::deviceError("mirror", "createShader failed"); mirrorFailed_ = true; return;
        }
    }
    if (!mirrorSampler_) {
        nvrhi::SamplerDesc samDesc;
        samDesc.setAllFilters(true).setAllAddressModes(nvrhi::SamplerAddressMode::Clamp);
        mirrorSampler_ = dev->createSampler(samDesc);
        if (!mirrorSampler_) { mirrorFailed_ = true; return; }
    }
    if (!mirrorPresentLayout_) {
        nvrhi::BindingLayoutDesc ld;
        ld.setVisibility(nvrhi::ShaderType::All)
          .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
          .addItem(nvrhi::BindingLayoutItem::Sampler(0));
        mirrorPresentLayout_ = dev->createBindingLayout(ld);
        if (!mirrorPresentLayout_) { mirrorFailed_ = true; return; }
    }
    if (!mirrorPresentSet_) {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, mirrorTex_))
          .addItem(nvrhi::BindingSetItem::Sampler(0, mirrorSampler_));
        mirrorPresentSet_ = dev->createBindingSet(sd, mirrorPresentLayout_);
        if (!mirrorPresentSet_) {
            // mirrorTex_ 换了句柄（resize 重建）→ set 要跟着重建：先清再建。
            mirrorPresentSet_ = nullptr;
            sd = nvrhi::BindingSetDesc();
            sd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, mirrorTex_))
              .addItem(nvrhi::BindingSetItem::Sampler(0, mirrorSampler_));
            mirrorPresentSet_ = dev->createBindingSet(sd, mirrorPresentLayout_);
            if (!mirrorPresentSet_) { mirrorFailed_ = true; return; }
        }
    }
    if (!mirrorPresentPSO_) {
        const nvrhi::FramebufferInfo info = framebuffer->getFramebufferInfo();
        nvrhi::GraphicsPipelineDesc pd;
        pd.setPrimType(nvrhi::PrimitiveType::TriangleStrip)
          .setVertexShader(vsRtPresent_)
          .setFragmentShader(psMirror_)
          .addBindingLayout(mirrorPresentLayout_);
        pd.renderState.rasterState
          .setFrontCounterClockwise(true)
          .setFillMode(nvrhi::RasterFillMode::Solid)
          .setCullMode(nvrhi::RasterCullMode::None);
        pd.renderState.depthStencilState.disableDepthTest().disableDepthWrite().disableStencil();
        mirrorPresentPSO_ = dev->createGraphicsPipeline(pd, info);
        if (!mirrorPresentPSO_) { mirrorFailed_ = true; return; }
    }
    nvrhi::GraphicsState gs;
    gs.setPipeline(mirrorPresentPSO_).setFramebuffer(framebuffer).addBindingSet(mirrorPresentSet_);
    // 右下角贴片 = 视口的 1/4 宽 × 1/4 高，留 2% 边距。
    // NVRHI Viewport 的 y 向下增大（minY=屏幕顶），故底边 = maxY 一侧——
    // 第一版误用 minY 锚把贴片放到了右上角（截图实测发现，此处勘误）。
    const float w = fullViewport.maxX - fullViewport.minX;
    const float h = fullViewport.maxY - fullViewport.minY;
    const float mw = w * 0.25f, mh = h * 0.25f;
    const float mx0 = fullViewport.maxX - mw - w * 0.02f;
    const float my0 = fullViewport.maxY - mh - h * 0.02f;
    const nvrhi::Viewport corner(mx0, mx0 + mw, my0, my0 + mh, 0.0f, 1.0f);
    gs.viewport.addViewportAndScissorRect(corner);
    cmd->setGraphicsState(gs);
    nvrhi::DrawArguments vargs; vargs.setVertexCount(4);
    noteDraw();
    cmd->draw(vargs);
}

void Scene::shutdownMirror() {
    // device 存活期释放（S15 UAF）；逆序：present set → PSO → shader → layout/sampler → fb → tex/depth。
    mirrorPresentSet_ = nullptr;
    mirrorPresentPSO_ = nullptr;
    psMirror_ = nullptr;
    mirrorPresentLayout_ = nullptr;
    mirrorSampler_ = nullptr;
    mirrorFb_ = nullptr;
    mirrorTex_ = nullptr;
    mirrorDepth_ = nullptr;
    mirrorW_ = 0; mirrorH_ = 0;
    mirrorTexSRV_ = false;
    mirrorFailed_ = false;
}

// ============================================================================
// M-GAME2（固定机位画中画，--pip）：mirror 平行第二槽位。
//   drawPip 复用 sceneBatches_ + pipelineSceneBack_ 把固定机位视角画进独立
//   半分辨率 RT（RGBA32F+D32 同 mirror 格式勘误结论）；presentPip 用 rt.psmirror
//   （共用）把 RT 贴到屏幕右上角。每 4 帧重画一次 RT（pipFrameTick_ 计数）：
//   skip 帧仍做 beginTrackingTextureState 保持状态跟踪口径一致（常驻 frameCmd_
//   跨帧 tracking，漏声明会让 presentPip 采样态不确定），只是不 clear 不重画，
//   RT 保留上一次内容。状态纪律与 mirror 完全同款（不设 permanent）。
// ============================================================================
void Scene::drawPip(nvrhi::ICommandList* cmd, const FrameParams& params,
                    float viewportW, float viewportH, std::string& outError) {
    if (!params.pipEnable || !sceneMode_ || sceneBatches_.empty() || !pipelineSceneBack_)
        return;
    nvrhi::IDevice* dev = t0Device_ ? t0Device_ : rtDevice_;
    if (!dev) return;
    if (pipFailed_) return;

    // RT 懒建/换尺寸重建（mirror 同款）：主视口半分辨率，cap 1 防 0 尺寸。
    const int w = std::max(1, static_cast<int>(viewportW) / 2);
    const int h = std::max(1, static_cast<int>(viewportH) / 2);
    if (pipTex_ && pipFb_ && pipW_ == w && pipH_ == h) {
        // 已就绪
    } else {
        pipFb_ = nullptr;   // 先放掉 fb 引用（S15：set/PSO 逆序，见 shutdownPip）
        pipPresentSet_ = nullptr;
        pipPresentPSO_ = nullptr;
        pipTex_ = nullptr;
        pipDepth_ = nullptr;
        pipW_ = w; pipH_ = h; pipTexSRV_ = false;
        nvrhi::TextureDesc td;
        td.width = w; td.height = h;
        td.format = nvrhi::Format::RGBA32_FLOAT;   // 与 scene PSO hdrInfo 同格式（复用 pipelineSceneBack_）
        td.isRenderTarget = true;
        td.initialState = nvrhi::ResourceStates::ShaderResource;
        td.keepInitialState = true;
        td.setClearValue(nvrhi::Color(0.f, 0.f, 0.f, 1.f));
        td.debugName = "PipColor";
        pipTex_ = dev->createTexture(td);
        nvrhi::TextureDesc dd;
        dd.width = w; dd.height = h;
        dd.format = nvrhi::Format::D32;
        dd.isRenderTarget = true;
        dd.initialState = nvrhi::ResourceStates::DepthWrite;
        dd.keepInitialState = true;
        dd.setClearValue(nvrhi::Color(1.0f));
        dd.debugName = "PipDepth";
        pipDepth_ = dev->createTexture(dd);
        if (!pipTex_ || !pipDepth_) {
            nl::core::log::deviceError("pip", "createTexture failed for pip RT");
            pipFailed_ = true; return;
        }
        nvrhi::FramebufferDesc fbd;
        fbd.addColorAttachment(pipTex_);
        fbd.setDepthAttachment(pipDepth_);
        pipFb_ = dev->createFramebuffer(fbd);
        if (!pipFb_) {
            nl::core::log::deviceError("pip", "createFramebuffer failed");
            pipFailed_ = true; return;
        }
    }

    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    // 每 4 帧重画一次：skip 帧 = RT 保留旧内容，只声明 SRV 末态供 presentPip 采样。
    const bool refresh = (pipFrameTick_++ % 4) == 0;
    cmd->beginTrackingTextureState(pipTex_, allSub, nvrhi::ResourceStates::ShaderResource);
    if (!refresh) {
        pipTexSRV_ = true;
        return;
    }
    cmd->clearTextureFloat(pipTex_, allSub, nvrhi::Color(0.f, 0.f, 0.f, 1.f));
    cmd->clearDepthStencilTexture(pipDepth_, nvrhi::TextureSubresourceSet(),
                                  true, 1.0f, false, 0);
    cmd->setTextureState(pipTex_, allSub, nvrhi::ResourceStates::RenderTarget);

    // pipMvp 写进同一 constants_（主 pass/mirror 已完成，本帧不再画它们，无冲突）。
    SceneConstants cb{};
    std::memcpy(cb.mvp, params.pipMvp, sizeof(cb.mvp));
    const float identity[16] = { 1.f,0.f,0.f,0.f, 0.f,1.f,0.f,0.f,
                                 0.f,0.f,1.f,0.f, 0.f,0.f,0.f,1.f };
    std::memcpy(cb.model, identity, sizeof(cb.model));
    std::memcpy(cb.lightDir, params.lightDir, sizeof(cb.lightDir));
    cmd->writeBuffer(constants_, &cb, sizeof(cb));

    // 逐 batch 绘制（与 mirror 完全同款，只换 fb + viewport + mvp）。
    const nvrhi::Viewport pView(static_cast<float>(w), static_cast<float>(h));
    for (const SceneMeshBatch& b : sceneBatches_) {
        if (b.alphaBlend) continue;   // G8：pip 同 mirror——不透明管线会把网面画成实心板
        nvrhi::GraphicsState bs;
        bs.setPipeline(pipelineSceneBack_)
          .setFramebuffer(pipFb_)
          .addBindingSet(b.set)
          .addVertexBuffer(nvrhi::VertexBufferBinding()
              .setBuffer(b.vb).setSlot(0).setOffset(0))
          .setIndexBuffer(nvrhi::IndexBufferBinding()
              .setBuffer(b.ib).setFormat(nvrhi::Format::R32_UINT).setOffset(0));
        bs.viewport.addViewportAndScissorRect(pView);
        cmd->setGraphicsState(bs);
        nvrhi::DrawArguments args;
        args.setVertexCount(b.indexCount).setInstanceCount(b.instanceCount);
        noteDraw();
        cmd->drawIndexed(args);
    }
    pipTexSRV_ = false;   // 本列表末态 = RenderTarget（presentPip 会切回 SRV）
    static bool pipLogged = false;
    if (!pipLogged) {
        pipLogged = true;
        nl::core::log::infoCh("pip", "pip pass ready: ", w, "x", h,
                              " batches=", sceneBatches_.size());
    }
}

void Scene::presentPip(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* framebuffer,
                       const nvrhi::Viewport& fullViewport) {
    // 调用守卫在 backend（仅 frame.pipEnable 时调）；本函数只查资源就绪。
    if (!pipTex_ || !pipFb_ || !framebuffer || pipFailed_) return;
    nvrhi::IDevice* dev = t0Device_ ? t0Device_ : rtDevice_;
    if (!dev) return;
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    // pipTex_ 末态：drawPip 收尾是 RenderTarget（或 refresh-skip 帧已是 SRV）
    // → 统一切 SRV 供 blit 采样。refresh-skip 帧重复 setTextureState 同态无害。
    cmd->setTextureState(pipTex_, allSub, nvrhi::ResourceStates::ShaderResource);
    pipTexSRV_ = true;

    // shader/sampler 懒建与 presentMirror 同款（pip 可独立于 mirror 启用；
    // 两者都开时首个 present 槽完成懒建，另一槽直接复用已就绪资源）。
    if (!psMirror_ || !vsRtPresent_) {
        std::vector<std::uint8_t> pb, vb;
        const std::string psPath = nl::core::paths::shaderDir() + "/rt.psmirror." + shaderSuffix_;
        if (!readFileBytes(psPath.c_str(), pb)) {
            nl::core::log::deviceError("pip", "failed to load rt.psmirror");
            pipFailed_ = true; return;
        }
        nvrhi::ShaderDesc sd;
        sd.setShaderType(nvrhi::ShaderType::Pixel).setEntryName("main");
        if (!psMirror_) psMirror_ = dev->createShader(sd, pb.data(), pb.size());
        if (!vsRtPresent_) {
            const std::string vsPath = nl::core::paths::shaderDir() + "/rt.vsrtpresent." + shaderSuffix_;
            if (readFileBytes(vsPath.c_str(), vb)) {
                sd.setShaderType(nvrhi::ShaderType::Vertex);
                vsRtPresent_ = dev->createShader(sd, vb.data(), vb.size());
            }
        }
        if (!psMirror_ || !vsRtPresent_) {
            nl::core::log::deviceError("pip", "createShader failed"); pipFailed_ = true; return;
        }
    }
    if (!mirrorSampler_) {
        nvrhi::SamplerDesc samDesc;
        samDesc.setAllFilters(true).setAllAddressModes(nvrhi::SamplerAddressMode::Clamp);
        mirrorSampler_ = dev->createSampler(samDesc);
        if (!mirrorSampler_) { pipFailed_ = true; return; }
    }
    if (!mirrorPresentLayout_) {
        nvrhi::BindingLayoutDesc ld;
        ld.setVisibility(nvrhi::ShaderType::All)
          .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
          .addItem(nvrhi::BindingLayoutItem::Sampler(0));
        mirrorPresentLayout_ = dev->createBindingLayout(ld);
        if (!mirrorPresentLayout_) { pipFailed_ = true; return; }
    }
    if (!pipPresentSet_) {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, pipTex_))
          .addItem(nvrhi::BindingSetItem::Sampler(0, mirrorSampler_));
        pipPresentSet_ = dev->createBindingSet(sd, mirrorPresentLayout_);
        if (!pipPresentSet_) {
            // pipTex_ 换了句柄（resize 重建）→ set 要跟着重建：先清再建。
            pipPresentSet_ = nullptr;
            sd = nvrhi::BindingSetDesc();
            sd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, pipTex_))
              .addItem(nvrhi::BindingSetItem::Sampler(0, mirrorSampler_));
            pipPresentSet_ = dev->createBindingSet(sd, mirrorPresentLayout_);
            if (!pipPresentSet_) { pipFailed_ = true; return; }
        }
    }
    if (!pipPresentPSO_) {
        const nvrhi::FramebufferInfo info = framebuffer->getFramebufferInfo();
        nvrhi::GraphicsPipelineDesc pd;
        pd.setPrimType(nvrhi::PrimitiveType::TriangleStrip)
          .setVertexShader(vsRtPresent_)
          .setFragmentShader(psMirror_)
          .addBindingLayout(mirrorPresentLayout_);
        pd.renderState.rasterState
          .setFrontCounterClockwise(true)
          .setFillMode(nvrhi::RasterFillMode::Solid)
          .setCullMode(nvrhi::RasterCullMode::None);
        pd.renderState.depthStencilState.disableDepthTest().disableDepthWrite().disableStencil();
        pipPresentPSO_ = dev->createGraphicsPipeline(pd, info);
        if (!pipPresentPSO_) { pipFailed_ = true; return; }
    }
    nvrhi::GraphicsState gs;
    gs.setPipeline(pipPresentPSO_).setFramebuffer(framebuffer).addBindingSet(pipPresentSet_);
    // 右上角贴片 = 视口 1/4 × 1/4，留 2% 边距（mirror 占右下，PiP 放右上避让）。
    // NVRHI Viewport 的 y 向下增大（minY=屏幕顶），故顶边 = minY 一侧。
    const float w = fullViewport.maxX - fullViewport.minX;
    const float h = fullViewport.maxY - fullViewport.minY;
    const float mw = w * 0.25f, mh = h * 0.25f;
    const float mx0 = fullViewport.maxX - mw - w * 0.02f;
    const float my0 = fullViewport.minY + h * 0.02f;
    const nvrhi::Viewport corner(mx0, mx0 + mw, my0, my0 + mh, 0.0f, 1.0f);
    gs.viewport.addViewportAndScissorRect(corner);
    cmd->setGraphicsState(gs);
    nvrhi::DrawArguments vargs; vargs.setVertexCount(4);
    noteDraw();
    cmd->draw(vargs);
}

void Scene::shutdownPip() {
    // device 存活期释放（S15 UAF）；只清 PiP 私有资源——psMirror_/vsRtPresent_/
    // mirrorSampler_/mirrorPresentLayout_ 归 shutdownMirror 管（共用，谁后析构
    // 都一样：NVRHI handle 引用计数，PSO 持有自己的 shader 引用）。
    pipPresentSet_ = nullptr;
    pipPresentPSO_ = nullptr;
    pipFb_ = nullptr;
    pipTex_ = nullptr;
    pipDepth_ = nullptr;
    pipW_ = 0; pipH_ = 0;
    pipTexSRV_ = false;
    pipFailed_ = false;
    pipFrameTick_ = 0;
}
} // namespace nl::renderer::detail
