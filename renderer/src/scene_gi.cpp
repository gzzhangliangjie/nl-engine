// ============================================================================
// scene_gi.cpp — M-RF0（REFACTOR-PLAN，2026-12-01）：从 scene.cpp 按子系统拆
// 出。内容 = GI 域的 **非裁剪部分**——SSR 全链、GTAO、froxel 体积雾。
// （M-RF2 GI 刀：probe/城市 GI/ReSTir/世界缓存/filter 三层已切 scene_probe.cpp
// ——NL_WITH_GI 裁剪域；水体/resolve 常量与布局已搬 scene_shadow.cpp（主链/
// 参考链消费，不进裁剪面）。纯机械搬移，零行为变化；类不拆（成员声明仍在
// scene.hpp）。）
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
         .addItem(nvrhi::BindingLayoutItem::Texture_UAV(3))
         .addItem(nvrhi::BindingLayoutItem::Texture_UAV(4));   // M-AA1：velocity_（水像素逐物体 velocity）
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
                              nvrhi::TextureSubresourceSet::AllArraySlices)))
              .addItem(nvrhi::BindingSetItem::Texture_UAV(4, velocity_,
                          nvrhi::Format::UNKNOWN,
                          nvrhi::TextureSubresourceSet(0, 1, 0,
                              nvrhi::TextureSubresourceSet::AllArraySlices)));  // M-AA1：水像素逐物体 velocity
            waterCompositeSet_ = t0Device_->createBindingSet(sd, waterCompositeLayout_);
            if (!waterCompositeSet_) { outError = "createBindingSet failed for water composite"; return false; }
            waterCompositeSetBg_ = waterBg_;
        }
        cmd->setTextureState(hdrSceneColor_, allSub, nvrhi::ResourceStates::UnorderedAccess);
        cmd->setTextureState(velocity_, allSub, nvrhi::ResourceStates::UnorderedAccess);  // M-AA1：清零态 SRV → UAV 写
        {
            nvrhi::ComputeState cstate;
            cstate.setPipeline(waterCompositePSO_).addBindingSet(waterCompositeSet_);
            cmd->setComputeState(cstate);
            cmd->dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
        }
        // hdr 留 UAV 态（presentTonemap 自己转回 SRV，compose 同款收尾口径）；
        // velocity_ 回 SRV（csTaa 消费态，M-AA1）。
        cmd->setTextureState(velocity_, allSub, nvrhi::ResourceStates::ShaderResource);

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
    // M-EXT0：specularP 恒等值（224B CB 写全，本链不读但保下游消费端安全）。
    lc.specularP[0] = 1.0f; lc.specularP[1] = 1.0f;
    lc.specularP[2] = 1.0f; lc.specularP[3] = 1.0f;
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
