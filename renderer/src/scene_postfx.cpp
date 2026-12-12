// ============================================================================
// scene_postfx.cpp — M-RF0（REFACTOR-PLAN，2026-12-01）：从 scene.cpp 按子系
// 统拆出。内容 = 后处理/呈现链——RT present/blit、tonemap、bloom、god rays、
// beginHdrSceneTarget。纯机械搬移，零行为变化；类不拆（成员声明仍在
// scene.hpp）。
#include "scene.hpp"
#include "backend.hpp"       // readFileBytes（两后端共用的字节码读取）

#include "nl/core/log.hpp"
#include "nl/core/paths.hpp"
#include "nl/math/math.hpp" // M-AA0：inverseMat4（TAA CB curVP 求逆，M8.2/ssr 同款）

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace nl::renderer::detail {
bool Scene::initRtPresent(nvrhi::IDevice* device, const char* shaderSuffix,
                          std::string& outError) {
    rtDevice_ = device;
    auto rtPath = [shaderSuffix](const char* artifact) {
        return nl::core::paths::shaderDir() + "/rt." + artifact + "." + shaderSuffix;
    };
    auto loadPresent = [&](const char* artifact, nvrhi::ShaderType type,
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
    if (!loadPresent("vsrtpresent", nvrhi::ShaderType::Vertex, vsRtPresent_) ||
        !loadPresent("psrtpresent", nvrhi::ShaderType::Pixel, psRtPresent_) ||
        !loadPresent("psblittohdr", nvrhi::ShaderType::Pixel, psBlitToHdr_) ||
        !loadPresent("pstonemap", nvrhi::ShaderType::Pixel, psTonemap_))
        return false;
    shaderSuffix_ = shaderSuffix;   // T0：供 ensureRtTargets 懒建 blit/tonemap set

    // 呈现布局：t0 = rt 目标 SRV（psRtPresent 用 Texture2D.Load，无采样器）。
    nvrhi::BindingLayoutDesc pLayoutDesc;
    pLayoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0));
    rtPresentLayout_ = device->createBindingLayout(pLayoutDesc);
    if (!rtPresentLayout_) { outError = "createBindingLayout failed for rt present"; return false; }

    // T0：blit / tonemap 布局（每 pass 单一 BindingSet，§2.7；shift 沿用 §2.5 set 0）。
    // t0 = 只读 SRV（blit 绑 rtTarget_、tonemap 绑 hdrSceneColor_）。
    // M-NL0：tonemap 扩 t2（bloomA_ 复合 SRV）+ b2（BloomConstants）——M15.0 先例：
    // layout/set 无条件扩槽，旗标关 = 权重 0 复合恒等，缺省态 bytes 保形。
    nvrhi::BindingLayoutDesc t0LayoutDesc;
    t0LayoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0));
    blitLayout_ = device->createBindingLayout(t0LayoutDesc);
    nvrhi::BindingLayoutDesc tmLayoutDesc;
    tmLayoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(2))
        .addItem(nvrhi::BindingLayoutItem::Sampler(0));
    tonemapLayout_ = device->createBindingLayout(tmLayoutDesc);
    if (!blitLayout_ || !tonemapLayout_) {
        outError = "createBindingLayout failed for T0 blit/tonemap";
        return false;
    }
    return true;
}

bool Scene::presentRtTarget(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* framebuffer,
                            const nvrhi::Viewport& viewport, std::string& outError) {
    if (!rtDevice_ || !framebuffer || !rtTarget_ || !rtPresentSet_) {
        outError = "presentRtTarget: missing device/framebuffer/target/set";
        return false;
    }
    // T0：rtTarget_(RGBA32_FLOAT) → hdrSceneColor_(RGBA16_FLOAT) 直拷（blit），
    // 再 hdrSceneColor_ → swapchain 直通 tonemap。state 跟踪见 §2.15/§2.19。
    if (!blitRtToHdr(cmd, viewport, outError)) return false;
    if (!presentTonemap(cmd, framebuffer, viewport, outError)) return false;
    return true;
}

// T0：rtTarget_(RGBA32_FLOAT) → hdrSceneColor_(RGBA16_FLOAT) 直拷。
// hdrSceneColor_ 本帧首次作为 RenderTarget，先声明初始态（§2.19：ping-pong 不设
// permanent，逐帧 beginTracking 如实登记），再切到 RT 写点。
bool Scene::blitRtToHdr(nvrhi::ICommandList* cmd, const nvrhi::Viewport& viewport,
                        std::string& outError) {
    if (!hdrSceneColor_ || !blitSet_) { outError = "blitRtToHdr: missing hdr/set"; return false; }
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                             0, nvrhi::TextureSubresourceSet::AllArraySlices);
    // beginTracking 声明的是上一帧末态（tonemap 收尾切回 SRV），照 shadowMap
    // 先例（scene.cpp ~4690）：先如实登记，再 setTextureState 触发 SRV→RT barrier。
    cmd->beginTrackingTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::ShaderResource);
    cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::RenderTarget);
    if (!blitPSO_) {
        const nvrhi::FramebufferInfo info = hdrColorFb_->getFramebufferInfo();
        nvrhi::GraphicsPipelineDesc pDesc;
        pDesc.setPrimType(nvrhi::PrimitiveType::TriangleStrip)
             .setVertexShader(vsRtPresent_)
             .setFragmentShader(psBlitToHdr_)
             .addBindingLayout(blitLayout_);
        // hdrColorFb_ 无 depth attachment——显式关深度/模板（NVRHI 默认
        // depthTestEnable=true，与「framebuffer 无深度格式」冲突，validation 拒建）。
        pDesc.renderState.rasterState.setCullMode(nvrhi::RasterCullMode::None);
        pDesc.renderState.depthStencilState
            .disableDepthTest()
            .disableDepthWrite()
            .disableStencil();
        blitPSO_ = t0Device_->createGraphicsPipeline(pDesc, info);
        if (!blitPSO_) { outError = "createGraphicsPipeline failed for T0 blit"; return false; }
    }
    nvrhi::GraphicsState pstate;
    pstate.setPipeline(blitPSO_).setFramebuffer(hdrColorFb_).addBindingSet(blitSet_);
    pstate.viewport.addViewportAndScissorRect(viewport);
    cmd->setGraphicsState(pstate);
    nvrhi::DrawArguments vargs; vargs.setVertexCount(4);   // triangle-strip 覆盖四边形
    noteDraw();  // M-TR0 K1: draw-call counter
    cmd->draw(vargs);
    return true;
}

// T0：hdrSceneColor_ → swapchain 直通合成（最小 tonemap，无 gamma——gamma 已在
// producer 端烤进 scene color，见 rt.slang psTonemap 注释）。读前把 hdrSceneColor_
// 切回 ShaderResource（§2.15/§2.19 纹理状态登记）。
bool Scene::presentTonemap(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* framebuffer,
                           const nvrhi::Viewport& viewport, std::string& outError) {
    if (!hdrSceneColor_ || !tonemapSet_) { outError = "presentTonemap: missing hdr/set"; return false; }
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                             0, nvrhi::TextureSubresourceSet::AllArraySlices);
    cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::ShaderResource);
    // M-AA0：TAA resolve（tonemap 前、bloom/godrays 复合前——bloom 读的
    // hdrSceneColor_ 已是 TAA 后画面）。--taa 关 = 整块跳过（缺省关先例）。
    // M-AA1：深度拷贝改 ping-pong——[phase]=本帧，[1-phase]=上帧残留供 shader
    // disocclusion 拒绝比对（重投影期望 deviceZ vs 上帧实测）。
    if (taaEnable_ && taaPSO_ && taaOut_ && taaDepth_[0] && taaDepth_[1] && velocity_ && t0Depth_ && t0W_ > 0 && sampler_) {
        const int phase = taaFrame_ & 1;             // 本帧写 taaDepth_[phase]，读 [1-phase]
        // ---- 深度瞬态拷贝（gtaoDepth_ 同款口径：t0Depth_ 临时 CopySource，copy
        // 后立即切回 DepthWrite 永驻态——overlay 深度测试不受影响）。
        cmd->setTextureState(t0Depth_, allSub, nvrhi::ResourceStates::CopySource);
        cmd->setTextureState(taaDepth_[phase], allSub, nvrhi::ResourceStates::CopyDest);
        cmd->copyTexture(taaDepth_[phase], nvrhi::TextureSlice(), t0Depth_, nvrhi::TextureSlice());
        cmd->setTextureState(taaDepth_[phase], allSub, nvrhi::ResourceStates::ShaderResource);
        cmd->setTextureState(t0Depth_, allSub, nvrhi::ResourceStates::DepthWrite);

        // ---- volatile CB（208B）：curVP = 本帧 jittered mvp（taaCurVP_，viewer
        // --taa 注入后）；invCurVP 用于 deviceZ→world（gbReconstruct 同款）；prevVP
        // = 上一帧 jittered mvp（重投影对齐上帧渲染像素）；z = reset。
        {
            float tc[52] = {};
            std::memcpy(tc, taaCurVP_, 64);
            std::memcpy(tc + 16, taaPrevVP_, sizeof(taaPrevVP_));
            nl::math::Mat4 cur{};
            std::memcpy(cur.m, taaCurVP_, sizeof(cur.m));
            const nl::math::Mat4 inv = nl::math::inverseMat4(cur);
            std::memcpy(tc + 32, inv.m, sizeof(inv.m));
            tc[48] = static_cast<float>(t0W_);      // g_taaParams.x（3×mat4=192B 后）
            tc[49] = static_cast<float>(t0H_);      // g_taaParams.y
            tc[50] = taaReset_ ? 1.0f : 0.0f;       // g_taaParams.z
            tc[51] = 0.01f;                         // g_taaParams.w = disocclusion 相对容差（M-AA1）
            cmd->writeBuffer(taaCB_, tc, sizeof(tc));
        }

        // ---- binding sets（两相位 ping-pong；句柄稳定懒建）。
        if (!taaSets_[0] || !taaSets_[1]) {
            for (int i = 0; i < 2; ++i) {
                nvrhi::BindingSetDesc bs;
                bs.bindings = {
                    nvrhi::BindingSetItem::Texture_SRV(0, hdrSceneColor_),
                    nvrhi::BindingSetItem::Texture_SRV(1, taaDepth_[i]),        // 本帧场景深度
                    nvrhi::BindingSetItem::Texture_SRV(2, taaHistory_[i]),
                    nvrhi::BindingSetItem::Texture_SRV(3, taaDepth_[1 - i]),    // 上帧（disocclusion 拒绝，M-AA1）
                    nvrhi::BindingSetItem::Texture_SRV(4, velocity_),           // 逐物体 velocity（M-AA1：非零=物体速度，零=回落相机路径）
                    nvrhi::BindingSetItem::Texture_UAV(0, taaOut_),
                    nvrhi::BindingSetItem::Texture_UAV(1, taaHistory_[1 - i]),
                    nvrhi::BindingSetItem::Sampler(0, sampler_),
                    nvrhi::BindingSetItem::ConstantBuffer(0, taaCB_),  // volatile CB：工厂按 isVolatile 自动分派（nvrhi.h:2335）
                };
                taaSets_[i] = t0Device_->createBindingSet(bs, taaLayout_);
                if (!taaSets_[i]) { outError = "createBindingSet failed for taa"; return false; }
            }
        }

        // phase 已在块首（M-AA1 深度 ping-pong 同相位）：read = H[phase]
        // ping-pong history 不设 keepInitialState（M12.0 实锤）——逐帧如实声明
        // 上帧末态 SRV；write 切 UAV。
        cmd->beginTrackingTextureState(taaHistory_[phase], allSub,
                                       nvrhi::ResourceStates::ShaderResource);
        cmd->beginTrackingTextureState(taaHistory_[1 - phase], allSub,
                                       nvrhi::ResourceStates::ShaderResource);
        cmd->setTextureState(taaHistory_[1 - phase], allSub,
                             nvrhi::ResourceStates::UnorderedAccess);
        cmd->setTextureState(taaOut_, allSub, nvrhi::ResourceStates::UnorderedAccess);

        nvrhi::ComputeState tstate;
        tstate.setPipeline(taaPSO_).addBindingSet(taaSets_[phase]);
        cmd->setComputeState(tstate);
        noteDraw();
        cmd->dispatch((t0W_ + 7u) / 8u, (t0H_ + 7u) / 8u, 1);

        // ---- copy 回 hdrSceneColor_（SRV 永驻态资源临时切 CopyDest，copy 后回
        // SRV 继续 bloom/tonemap）；taaOut_/history write 回 SRV 帧末态。
        cmd->setTextureState(taaOut_, allSub, nvrhi::ResourceStates::CopySource);
        cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::CopyDest);
        cmd->copyTexture(hdrSceneColor_, nvrhi::TextureSlice(), taaOut_, nvrhi::TextureSlice());
        cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::ShaderResource);
        cmd->setTextureState(taaOut_, allSub, nvrhi::ResourceStates::ShaderResource);
        cmd->setTextureState(taaHistory_[1 - phase], allSub,
                             nvrhi::ResourceStates::ShaderResource);

        // ---- 帧末推进：保存 jittered mvp 供下帧重投影；相位 +1；RESET 只首帧。
        std::memcpy(taaPrevVP_, taaCurVP_, sizeof(taaPrevVP_));
        taaPrevValid_ = true;
        ++taaFrame_;
        taaReset_ = false;
    }
    // M-NL0/M-NL1：tonemap set 无条件绑 BloomConstants（b2）——volatile CB 必须
    // 在绑定前每帧全量写（未写先绑 = NVRHI validation error，M-NL0 教训）。
    // M-TM0：48B = {threshold, bloomWeight, 1/halfW, 1/halfH} + {godraysWeight,0,0,0}
    // + {toneMapMode, exposure, 0, 0}（整帧唯一一次映射，producer 只写线性）。
    {
        const float halfW = (t0W_ > 0) ? 1.0f / static_cast<float>((t0W_ + 1u) / 2u) : 0.0f;
        const float halfH = (t0H_ > 0) ? 1.0f / static_cast<float>((t0H_ + 1u) / 2u) : 0.0f;
        const float bc[12] = {
            bloomThreshold_, bloomEnable_ ? bloomWeight_ : 0.0f,
            bloomEnable_ ? halfW : 0.0f, bloomEnable_ ? halfH : 0.0f,
            (godraysEnable_ && godLightVisible_) ? godraysWeight_ : 0.0f,
            0.0f, 0.0f, 0.0f,
            static_cast<float>(toneMapMode_), exposure_,
            0.0f, 0.0f};
        cmd->writeBuffer(bloomConstants_, bc, sizeof(bc));
    }
    // M-NL0：bloom 链（extract→blurH→blurV ping-pong），旗标关 = 整体跳过
    //（hdr 已是 SRV 态，直通路径与改动前逐指令一致）。失败不拦路：回落无 bloom。
    if (bloomEnable_) {
        std::string bloomErr;
        if (!applyBloom(cmd, viewport, bloomErr))
            nl::core::log::deviceError("bloom", bloomErr);
    }
    // M-NL1：godrays 链（遮挡预渲 → radial blur），旗标开 + 当帧光源可见才进；
    // 失败不拦路（log 后回落；accum 残帧 × 权重，1 帧陈旧可接受）。
    if (godraysEnable_ && godLightVisible_) {
        std::string grErr;
        if (!applyGodRays(cmd, grErr))
            nl::core::log::deviceError("godrays", grErr);
    }
    if (!tonemapPSO_) {
        const nvrhi::FramebufferInfo info = framebuffer->getFramebufferInfo();
        nvrhi::GraphicsPipelineDesc pDesc;
        pDesc.setPrimType(nvrhi::PrimitiveType::TriangleStrip)
             .setVertexShader(vsRtPresent_)
             .setFragmentShader(psTonemap_)
             .addBindingLayout(tonemapLayout_);
        pDesc.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setFillMode(nvrhi::RasterFillMode::Solid)
            .setCullMode(nvrhi::RasterCullMode::None);
        // 同 blit：全屏拷贝显式关深度/模板（不依赖 swapchain fb 恰好带 depth）。
        pDesc.renderState.depthStencilState
            .disableDepthTest()
            .disableDepthWrite()
            .disableStencil();
        // t0Device_（ensurePipelines 存，全模式有值）：raster 主路径也走 tonemap，
        // rtDevice_ 只在 rt 系 init 赋值——raster 下为 null，虚调用即段错误。
        tonemapPSO_ = t0Device_->createGraphicsPipeline(pDesc, info);
        if (!tonemapPSO_) { outError = "createGraphicsPipeline failed for T0 tonemap"; return false; }
    }
    nvrhi::GraphicsState pstate;
    pstate.setPipeline(tonemapPSO_).setFramebuffer(framebuffer).addBindingSet(tonemapSet_);
    pstate.viewport.addViewportAndScissorRect(viewport);
    cmd->setGraphicsState(pstate);
    nvrhi::DrawArguments vargs; vargs.setVertexCount(4);   // triangle-strip 覆盖四边形
    noteDraw();  // M-TR0 K1: draw-call counter
    cmd->draw(vargs);
    return true;
}

// M-NL0：bloom 链（--bloom）。前提：hdrSceneColor_ 已处于 SRV（presentTonemap
// 开头已转）；旗标关时本函数整体不进（零状态变化 + 复合恒等，bytes 保形）。
// 状态序（§2.15/§2.19，A/B 不设 permanent，每帧 beginTracking 声明上帧末态 SRV，
// 创建态 SRV+keepInitialState 与之对齐避首帧 ECL 错位——hdr 同款纪律）：
//   A: SRV → RT(extract 写) → SRV(blurH 读) → RT(blurV 写) → SRV(复合读，收尾)
//   B: SRV → RT(blurH 写) → SRV(blurV 读)
// 半分辨率 pass 的 viewport = 半尺寸（fb 匹配，否则光栅化错位）；uv 仍 [0,1] 归一。
bool Scene::applyBloom(nvrhi::ICommandList* cmd, const nvrhi::Viewport& viewport,
                       std::string& outError) {
    if (!bloomA_ || !bloomB_ || !bloomFbA_ || !bloomFbB_ || !bloomConstants_ ||
        !bloomSetHdr_ || !bloomSetA_ || !bloomSetB_ || !bloomLayout_) {
        outError = "applyBloom: resources not ready";
        return false;
    }
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                             0, nvrhi::TextureSubresourceSet::AllArraySlices);
    const std::uint32_t halfW = (t0W_ + 1u) / 2u;
    const std::uint32_t halfH = (t0H_ + 1u) / 2u;
    nvrhi::Viewport halfVp;
    halfVp.minX = 0.f; halfVp.minY = 0.f;
    halfVp.maxX = static_cast<float>(halfW);
    halfVp.maxY = static_cast<float>(halfH);
    halfVp.minZ = 0.f; halfVp.maxZ = 1.f;
    // volatile CB（b2 g_bloom）改由 presentTonemap 统一全量写（32B 含 g_gr）——
    // 本函数只画（M-NL1：单一写点防 volatile 多版本半写）。

    cmd->beginTrackingTextureState(bloomA_, allSub, nvrhi::ResourceStates::ShaderResource);
    cmd->beginTrackingTextureState(bloomB_, allSub, nvrhi::ResourceStates::ShaderResource);
    // 三 PSO 懒建（t0Device_，blit 同款全屏拷贝 renderState：关深度/模板 + None cull）。
    if (!bloomExtractPSO_) {
        nvrhi::GraphicsPipelineDesc pDesc;
        pDesc.setPrimType(nvrhi::PrimitiveType::TriangleStrip)
             .setVertexShader(vsRtPresent_)
             .setFragmentShader(psBloomExtract_)
             .addBindingLayout(bloomExtractLayout_);
        pDesc.renderState.rasterState.setCullMode(nvrhi::RasterCullMode::None);
        pDesc.renderState.depthStencilState
            .disableDepthTest()
            .disableDepthWrite()
            .disableStencil();
        bloomExtractPSO_ = t0Device_->createGraphicsPipeline(pDesc, bloomFbA_->getFramebufferInfo());
        if (!bloomExtractPSO_) { outError = "createGraphicsPipeline failed for bloom extract"; return false; }
    }
    if (!bloomBlurHPSO_) {
        nvrhi::GraphicsPipelineDesc pDesc;
        pDesc.setPrimType(nvrhi::PrimitiveType::TriangleStrip)
             .setVertexShader(vsRtPresent_)
             .setFragmentShader(psBloomBlurH_)
             .addBindingLayout(bloomLayout_);
        pDesc.renderState.rasterState.setCullMode(nvrhi::RasterCullMode::None);
        pDesc.renderState.depthStencilState
            .disableDepthTest()
            .disableDepthWrite()
            .disableStencil();
        bloomBlurHPSO_ = t0Device_->createGraphicsPipeline(pDesc, bloomFbB_->getFramebufferInfo());
        if (!bloomBlurHPSO_) { outError = "createGraphicsPipeline failed for bloom blurH"; return false; }
    }
    if (!bloomBlurVPSO_) {
        nvrhi::GraphicsPipelineDesc pDesc;
        pDesc.setPrimType(nvrhi::PrimitiveType::TriangleStrip)
             .setVertexShader(vsRtPresent_)
             .setFragmentShader(psBloomBlurV_)
             .addBindingLayout(bloomLayout_);
        pDesc.renderState.rasterState.setCullMode(nvrhi::RasterCullMode::None);
        pDesc.renderState.depthStencilState
            .disableDepthTest()
            .disableDepthWrite()
            .disableStencil();
        bloomBlurVPSO_ = t0Device_->createGraphicsPipeline(pDesc, bloomFbA_->getFramebufferInfo());
        if (!bloomBlurVPSO_) { outError = "createGraphicsPipeline failed for bloom blurV"; return false; }
    }
    // extract：hdr(t0 SRV) → A(RT)
    cmd->setTextureState(bloomA_, allSub, nvrhi::ResourceStates::RenderTarget);
    {
        nvrhi::GraphicsState pstate;
        pstate.setPipeline(bloomExtractPSO_).setFramebuffer(bloomFbA_)
              .addBindingSet(bloomSetHdr_);
        pstate.viewport.addViewportAndScissorRect(halfVp);
        cmd->setGraphicsState(pstate);
        nvrhi::DrawArguments vargs; vargs.setVertexCount(4);
        noteDraw();
        cmd->draw(vargs);
    }
    // blurH：A(SRV) → B(RT)
    cmd->setTextureState(bloomA_, allSub, nvrhi::ResourceStates::ShaderResource);
    cmd->setTextureState(bloomB_, allSub, nvrhi::ResourceStates::RenderTarget);
    {
        nvrhi::GraphicsState pstate;
        pstate.setPipeline(bloomBlurHPSO_).setFramebuffer(bloomFbB_)
              .addBindingSet(bloomSetA_);
        pstate.viewport.addViewportAndScissorRect(halfVp);
        cmd->setGraphicsState(pstate);
        nvrhi::DrawArguments vargs; vargs.setVertexCount(4);
        noteDraw();
        cmd->draw(vargs);
    }
    // blurV：B(SRV) → A(RT)
    cmd->setTextureState(bloomB_, allSub, nvrhi::ResourceStates::ShaderResource);
    cmd->setTextureState(bloomA_, allSub, nvrhi::ResourceStates::RenderTarget);
    {
        nvrhi::GraphicsState pstate;
        pstate.setPipeline(bloomBlurVPSO_).setFramebuffer(bloomFbA_)
              .addBindingSet(bloomSetB_);
        pstate.viewport.addViewportAndScissorRect(halfVp);
        cmd->setGraphicsState(pstate);
        nvrhi::DrawArguments vargs; vargs.setVertexCount(4);
        noteDraw();
        cmd->draw(vargs);
    }
    // 收尾：A → SRV（tonemap t2 复合读 + 下帧 beginTracking 声明对齐）；B 保持 SRV。
    cmd->setTextureState(bloomA_, allSub, nvrhi::ResourceStates::ShaderResource);
    return true;
}

// M-NL1：godrays 三段链（--godrays + 当帧最强点光源可见才被调用）。前提：
// hdrSceneColor_ 已 SRV（presentTonemap 开头）；occl/quad 写 godMask_+godDepth_，
// radial 写 godAccum_（tonemap t3 复合读）。状态序（§2.15/§2.19，不设 permanent，
// 帧首 beginTracking 声明上帧末态；创建态 SRV/DepthWrite+keepInitialState 对齐）：
//   mask:  SRV → RT(quad 白 + occl 黑) → SRV(radial 读，收尾)
//   depth: DepthRead → DepthWrite(clear + quad/occl) → DepthRead(收尾)
//   accum: SRV → RT(radial 写) → SRV(tonemap 复合读，收尾)
// 半分辨率 viewport 与 fb 匹配（applyBloom 同款）。几何 pass 复用 shadowLightCB_
//（b0 = 当帧相机 mvp——阴影 pass 已写完，重写安全；volatile 每写一版，版本数
// = shadowCount_+2 ≤ 16）与 batch.shadowSet（t5 实例）——零新 batch set。
bool Scene::applyGodRays(nvrhi::ICommandList* cmd, std::string& outError) {
    if (!godMask_ || !godAccum_ || !godDepth_ || !godMaskFb_ || !godAccumFb_ ||
        !godCB_ || !godQuadSet_ || !godRadialSet_ || !godQuadLayout_ || !godRadialLayout_ ||
        !vsShadow_ || !shadowInputLayout_ || !shadowBindingLayout_ || !shadowLightCB_ ||
        !psGodraysBlack_ || !vsGodraysQuad_ || !psGodraysQuad_ ||
        !vsGodraysFull_ || !psGodraysRadial_) {
        outError = "applyGodRays: resources not ready";
        return false;
    }
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                             0, nvrhi::TextureSubresourceSet::AllArraySlices);
    const std::uint32_t halfW = (t0W_ + 1u) / 2u;
    const std::uint32_t halfH = (t0H_ + 1u) / 2u;
    nvrhi::Viewport halfVp;
    halfVp.minX = 0.f; halfVp.minY = 0.f;
    halfVp.maxX = static_cast<float>(halfW);
    halfVp.maxY = static_cast<float>(halfH);
    halfVp.minZ = 0.f; halfVp.maxZ = 1.f;

    // volatile CB（GodraysConstants 64B，godrays.slang b0）：
    //   A = {weight(记账，复合端生效), density 0.9, decay 0.96, exposure 0.1}
    //   B = {lightUv.xy, radNdcX, radNdcY}
    //   C = {color.rgb, lightNdcX}   D = {lightNdcY, lightNdcZ, 0, 0}
    //（density 是采样路径长度系数：<1 时 32 步穿不到发射体 → 无光束
    //（侧视实测教训）；0.9 = 采样覆盖 90% 路径成束。exposure 三轮收敛。）
    const float gr[16] = {
        godraysWeight_, 0.9f, 0.96f, 0.1f,
        godLightUv_[0], godLightUv_[1], godLightRadNdc_[0], godLightRadNdc_[1],
        godLightColor_[0], godLightColor_[1], godLightColor_[2], godLightNdc_[0],
        godLightNdc_[1], godLightNdc_[2], 0.0f, 0.0f};
    cmd->writeBuffer(godCB_, gr, sizeof(gr));

    // ---- 三 PSO 懒建（布局与 shader 静态引用严格对齐——M15.0 铁律）：
    //   godQuadPSO_   = vsGodraysQuad/psGodraysQuad，{b0}，深度 Always+写深
    //   godOcclPSO_   = vsShadow_/psGodraysBlack_，{b0,t5}，深度 LessOrEqual+不写深
    //   godRadialPSO_ = vsGodraysFull/psGodraysRadial，{b0,t0,s0}，关深度
    if (!godQuadPSO_) {
        nvrhi::GraphicsPipelineDesc pDesc;
        pDesc.setPrimType(nvrhi::PrimitiveType::TriangleStrip)
             .setVertexShader(vsGodraysQuad_)
             .setFragmentShader(psGodraysQuad_)
             .addBindingLayout(godQuadLayout_);   // 无 input layout（SV_VertexID 生成，blit 同款）
        pDesc.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setCullMode(nvrhi::RasterCullMode::None);
        pDesc.renderState.depthStencilState
            .enableDepthTest()
            .enableDepthWrite()
            .setDepthFunc(nvrhi::ComparisonFunc::Always)
            .disableStencil();
        godQuadPSO_ = t0Device_->createGraphicsPipeline(pDesc, godMaskFb_->getFramebufferInfo());
        if (!godQuadPSO_) { outError = "createGraphicsPipeline failed for godrays quad"; return false; }
    }
    if (!godOcclPSO_) {
        nvrhi::GraphicsPipelineDesc pDesc;
        pDesc.setPrimType(nvrhi::PrimitiveType::TriangleList)
             .setInputLayout(shadowInputLayout_)
             .setVertexShader(vsShadow_)
             .setFragmentShader(psGodraysBlack_)
             .addBindingLayout(shadowBindingLayout_);
        pDesc.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setFillMode(nvrhi::RasterFillMode::Solid)
            .setCullMode(nvrhi::RasterCullMode::None);
        pDesc.renderState.depthStencilState
            .enableDepthTest()
            .disableDepthWrite()
            .setDepthFunc(nvrhi::ComparisonFunc::LessOrEqual)
            .disableStencil();
        godOcclPSO_ = t0Device_->createGraphicsPipeline(pDesc, godMaskFb_->getFramebufferInfo());
        if (!godOcclPSO_) { outError = "createGraphicsPipeline failed for godrays occl"; return false; }
    }
    if (!godRadialPSO_) {
        nvrhi::GraphicsPipelineDesc pDesc;
        pDesc.setPrimType(nvrhi::PrimitiveType::TriangleStrip)
             .setVertexShader(vsGodraysFull_)
             .setFragmentShader(psGodraysRadial_)
             .addBindingLayout(godRadialLayout_);
        pDesc.renderState.rasterState.setCullMode(nvrhi::RasterCullMode::None);
        pDesc.renderState.depthStencilState
            .disableDepthTest()
            .disableDepthWrite()
            .disableStencil();
        godRadialPSO_ = t0Device_->createGraphicsPipeline(pDesc, godAccumFb_->getFramebufferInfo());
        if (!godRadialPSO_) { outError = "createGraphicsPipeline failed for godrays radial"; return false; }
    }

    // ---- pass 1：遮挡预渲（mask 清黑 → 光源 quad 渲白 → 几何渲染黑）。
    cmd->beginTrackingTextureState(godMask_, allSub, nvrhi::ResourceStates::ShaderResource);
    // godDepth_：keepInitialState=DepthWrite 永驻态（t0Depth_ 同款——声明恒为
    // DepthWrite、末态不改；每帧本 pass 先行 clear 1.0）。
    cmd->beginTrackingTextureState(godDepth_, allSub, nvrhi::ResourceStates::DepthWrite);
    cmd->clearTextureFloat(godMask_, allSub, nvrhi::Color(0.f, 0.f, 0.f, 0.f));
    cmd->clearDepthStencilTexture(godDepth_, allSub, true, 1.0f, false, 0);
    cmd->setTextureState(godMask_, allSub, nvrhi::ResourceStates::RenderTarget);
    cmd->setTextureState(godDepth_, allSub, nvrhi::ResourceStates::DepthWrite);
    // 光源 quad（白，深度 = 光源 NDC z，Always + 写深——后续几何用 LESS 区分前后）。
    {
        nvrhi::GraphicsState pstate;
        pstate.setPipeline(godQuadPSO_).setFramebuffer(godMaskFb_)
              .addBindingSet(godQuadSet_);
        pstate.viewport.addViewportAndScissorRect(halfVp);
        cmd->setGraphicsState(pstate);
        nvrhi::DrawArguments vargs; vargs.setVertexCount(4);
        noteDraw();
        cmd->draw(vargs);
    }
    // 场景几何渲染黑（vsShadow + 黑 PS；深度测试 LessOrEqual——光源前的遮挡体
    // 覆盖白 quad，光源后的几何测试失败不遮——GPU Gems 3 正确性关键）。
    // b0 = 当帧相机 mvp（shadowLightCB_ 重写；阴影 pass 本帧已写完）。
    {
        SceneConstants ocb{};
        std::memcpy(ocb.mvp, godViewProj_, sizeof(ocb.mvp));
        cmd->writeBuffer(shadowLightCB_, &ocb, sizeof(ocb));
    }
    for (const SceneMeshBatch& b : sceneBatches_) {
        if (b.alphaBlend) continue;   // G8：网面整片深度会画出实心阴影板，不进遮挡
        nvrhi::GraphicsState state;
        state.setPipeline(godOcclPSO_)
             .setFramebuffer(godMaskFb_)
             .addBindingSet(b.shadowSet)
             .addVertexBuffer(nvrhi::VertexBufferBinding()
                 .setBuffer(b.vb).setSlot(0).setOffset(0))
             .setIndexBuffer(nvrhi::IndexBufferBinding()
                 .setBuffer(b.ib).setFormat(nvrhi::Format::R32_UINT).setOffset(0));
        state.viewport.addViewportAndScissorRect(halfVp);
        cmd->setGraphicsState(state);
        nvrhi::DrawArguments args;
        args.setVertexCount(b.indexCount)
            .setInstanceCount(b.instanceCount);
        noteDraw();
        cmd->drawIndexed(args);
    }
    // ---- pass 2：radial blur（mask SRV → accum RT）。
    cmd->setTextureState(godMask_, allSub, nvrhi::ResourceStates::ShaderResource);
    cmd->beginTrackingTextureState(godAccum_, allSub, nvrhi::ResourceStates::ShaderResource);
    cmd->setTextureState(godAccum_, allSub, nvrhi::ResourceStates::RenderTarget);
    {
        nvrhi::GraphicsState pstate;
        pstate.setPipeline(godRadialPSO_).setFramebuffer(godAccumFb_)
              .addBindingSet(godRadialSet_);
        pstate.viewport.addViewportAndScissorRect(halfVp);
        cmd->setGraphicsState(pstate);
        nvrhi::DrawArguments vargs; vargs.setVertexCount(4);
        noteDraw();
        cmd->draw(vargs);
    }
    // 收尾：mask/accum → SRV（radial 读 + tonemap t3 复合读 + 下帧声明对齐）；
    // depth 保持 DepthWrite 永驻态（下帧声明对齐，t0Depth_ 同款）。
    cmd->setTextureState(godMask_, allSub, nvrhi::ResourceStates::ShaderResource);
    cmd->setTextureState(godAccum_, allSub, nvrhi::ResourceStates::ShaderResource);
    return true;
}

// T0 T2：场景主 pass 渲到 hdrSceneColor_ 前的清屏段——颜色 = params.clearColor
//（与后端 swapchain 清屏同源，renderer.cpp 已核实）。深度不清：t0Depth_ 是 backend
// depth_ 的共享句柄（keepInitialState=DepthWrite 永驻态，后端每帧 recordFrame 先行
// 清 1.0），场景 pass 直接写入即可；scene 再 clear/tracking 会与后端的永驻态登记
// 冲突且重复清屏。hdr 颜色不设 permanent，逐帧 beginTracking（§2.15/§2.19）。
bool Scene::beginHdrSceneTarget(nvrhi::ICommandList* cmd, const float clearColor[4],
                                std::string& outError) {
    if (!hdrSceneColor_ || !t0Depth_ || !hdrSceneFb_) {
        outError = "beginHdrSceneTarget: hdr target not ready";
        return false;
    }
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    // 声明上一帧末态（hdr = tonemap 收尾的 SRV），clear/setTextureState 照 shadowMap
    // 先例顺序触发 SRV→RT barrier。
    cmd->beginTrackingTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::ShaderResource);
    cmd->clearTextureFloat(hdrSceneColor_, allSub,
                           nvrhi::Color(clearColor[0], clearColor[1], clearColor[2], clearColor[3]));
    cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::RenderTarget);
    return true;
}
} // namespace nl::renderer::detail
