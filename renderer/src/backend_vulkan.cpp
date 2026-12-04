#include "backend.hpp"
#include "scene.hpp"
#include "hud.hpp"
#include "rmlui_backend.hpp"
#include "sprite2d.hpp"     // M-SP0：世界空间 2D 精灵批渲染 pass
#include "gpu_timer.hpp"
#include "nl/renderer/render_graph.hpp"  // M-RG0：声明式 pass 编排（薄图，barrier 仍归 NVRHI）

#if defined(NL_BACKEND_VULKAN)

#include "nl/core/log.hpp"
#include "nl/core/meshlet_io.hpp"   // M3.2：探测第二粗层 dagGroups 组数
#include "nl/core/paths.hpp"  // 发版打包：路径双层解析（B1 拍板 2026-11-15）

#include <nvrhi/nvrhi.h>
#include <nvrhi/vulkan.h>   // 拉入 vulkan.h（C 原型），提供全部 PFN_vk* 函数指针类型
#include <vulkan/vulkan.h>

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace nl::renderer::detail {
namespace {

constexpr uint32_t kBufferCount = 2;

std::string vkResultStr(VkResult r) {
    std::ostringstream os;
    os << "VkResult " << static_cast<int>(r);
    return os.str();
}

// 从 loader 动态解析一个 Vulkan 函数指针。
template <class F>
F loadProc(PFN_vkGetInstanceProcAddr getProc, VkInstance inst, const char* name) {
    return reinterpret_cast<F>(getProc(inst, name));
}

// NVRHI 的消息回调接进 core 日志；错误信息独立计数，验收要求为 0。
// Vulkan 侧没有 Khronos VVL（本机不装厂商 SDK），NVRHI 自身的状态校验仍走这里。
class NvrhiMessageCallback final : public nvrhi::IMessageCallback {
public:
    void message(nvrhi::MessageSeverity severity, const char* messageText) override {
        const char* text = messageText ? messageText : "<null>";
        switch (severity) {
        case nvrhi::MessageSeverity::Error:
        case nvrhi::MessageSeverity::Fatal:
            nl::core::log::deviceError("NVRHI", text);
            break;
        case nvrhi::MessageSeverity::Warning:
            nl::core::log::warnCh("renderer", "NVRHI: ", text);
            break;
        default:
            nl::core::log::debugCh("renderer", "NVRHI: ", text);
            break;
        }
    }
};

// 命名约定（本文件内一律这么区分，避免 vkDev_ / vkDevice_ 那种看串的坑）：
//   vulkan*_  → 原生 Vulkan 句柄 / 对象（VkDevice、VkInstance、VkSwapchainKHR …）
//   nvrhi*_   → NVRHI 抽象层对象（nvrhi::vulkan::IDevice*、TextureHandle …）
//   vk*_      → 从 loader 运行时解析的 Vulkan 函数指针（本机无 vulkan-1.lib，禁止静态链接）
class VkBackend final : public Backend {
public:
    ~VkBackend() override { shutdown(); }

    bool init(void* nativeWindow, Extent extent, bool enableDebugLayer,
              const char* modelFile, bool clusterMode, bool cullMode,
              bool frustumCull, bool dagMode, bool skinMode, bool hizMode,
              bool sceneMode, bool visbufMode, bool pullingMode, bool rtMode,
              bool shadowMode, bool referenceMode, bool probeMode, bool clusterBlas,
              bool waterEnable, bool restirMode, bool probeAdaptiveMode,
              bool rmluiMode,
              std::string& outError) override {
        // M13.0：--cluster-blas 传入 Scene（initDag 链消费；缺省关零扰动）。
        scene_.setClusterBlas(clusterBlas);
        scene_.setWaterEnable(waterEnable);   // M-WAT1：--water（仅 pulling 链消费）
        if (!nativeWindow || extent.width == 0 || extent.height == 0) {
            outError = "invalid window handle or extent";
            return false;
        }
        hwnd_ = static_cast<HWND>(nativeWindow);
        extent_ = extent;

        // Vulkan loader（vulkan-1.dll）由显卡驱动自带，本机没有 vulkan-1.lib 导入库，
        // 故所有 Vulkan 函数都在运行时从 loader 解析。调试层：Khronos VVL 需要厂商 SDK，
        // 本架构不装，故 Vulkan 调试能力 = NVRHI 自身校验层。
        info_.debugLayer = enableDebugLayer
            // ASCII only: M0.5 的 ImGui 默认字体没有中文字形，HUD 直接显示这个字段。
            ? "NVRHI validation (Vulkan, no VVL, zero vendor SDK)"
            : "NVRHI validation only";
        info_.debugLayerActive = enableDebugLayer;

        if (!createInstance(outError)) return false;
        if (!createSurface(outError)) return false;
        if (!pickPhysicalDevice(outError)) return false;
        if (!createDevice(outError)) return false;

        reportFeatures();

        if (!createSwapchain(outError)) return false;
        if (!createTargets(outError)) return false;
        // M4.0：vertex pulling 走 initCull。Vulkan 侧 SPIR-V 入口恒为 "main"（加载期
        // setEntryName 即 SPIR-V pName，见 docs/SHADER-CONVENTIONS.md §2.4）。
        // M-E1b.0：sceneMode 不在此初始化 Scene（与 DX12 对称）；场景资源由
        // loadEcsScene 建立后才可绘制。
        // M7.0：visbuf 优先于所有既有场景（吃 .nmesh，但走独立 vis 管线）。
        bool sceneOk = false;
        if (sceneMode) {
            // M-E1b.0：ECS 场景不在此初始化 Scene（swapchain/depth/framebuffer/
            // present 照常）；场景资源由 loadEcsScene 建立后才可绘制。
            // M-RD-RENDER（并链）：sceneMode+pulling 组合 = 混合渲染，与 DX12
            // 后端对称（game --nanite-city 专用）。
            sceneOk = true;
            if (pullingMode)
                sceneOk = scene_.initVisbuf(nvrhiDevice_, "spv", "main", "main",
                                            modelFile, /*pulling=*/true, outError,
                                            waterEnable);
        }
        // M9.2：reference 走 initVisbuf(pulling) 资产链 + 共用 rtTarget_ 呈现，
        // 必须排在 visbufMode 之前（同一条链，但要多建 csReference compute 管线）。
#if NL_WITH_DEMO
        else if (referenceMode)
            sceneOk = scene_.initReference(nvrhiDevice_, "spv", "main", "main", modelFile,
                                           outError);
#else
        else if (referenceMode) {
            outError = "demo extras trimmed (NL_WITH_DEMO=0): --mode reference unavailable";
            sceneOk = false;
        }
#endif
        // M10.0：probe-place 走 initVisbuf(pulling) 资产链 + velocity prepass +
        // cascade 布点，排在 visbufMode 之前（同一条链，多建 probe 管线）。
        // M14B1：restir 走同一条 initProbe 链，随后置 restirMode_（place/trace
        // 短路，gather 槽换 ReSTIR 两 pass）。
        // M14C1（S14-C）：probe-adaptive 走同一条 initProbe 链，随后置
        // probeAdaptiveMode_（Mark/Spawn 两 pass + 均匀网格减半 + atlas 预留区）。
        // 2026-11-14 Vulkan teardown 崩溃根修（5/5 C0000005，dmp 定位
        // ComputePipeline destroy → nvoglv64）：置位必须先于 initProbe——
        // 非 adaptive 模式（probe/filter/restir）不再创建 Mark/Spawn 的
        // shader/layout/PSO/mask buffer/binding set，只按模式建用得上的资源。
#if NL_WITH_GI
        else if (probeAdaptiveMode) {
            scene_.setProbeAdaptiveMode(true);
            sceneOk = scene_.initProbe(nvrhiDevice_, "spv", "main", "main", modelFile,
                                       outError);
        }
        else if (restirMode) {
            sceneOk = scene_.initProbe(nvrhiDevice_, "spv", "main", "main", modelFile,
                                       outError);
            if (sceneOk) scene_.setRestirMode(true);
        }
        else if (probeMode)
            sceneOk = scene_.initProbe(nvrhiDevice_, "spv", "main", "main", modelFile,
                                       outError);
#else
        else if (probeAdaptiveMode || restirMode || probeMode) {
            outError = "GI extras trimmed (NL_WITH_GI=0): probe/restir modes unavailable";
            sceneOk = false;
        }
#endif
        // M9.0：shadow 走 initVisbuf(pulling) 资产链 + 共用 rtTarget_ 呈现，
        // 必须排在 visbufMode 之前（同一条链，但要多建 compute 直光管线）。
        else if (shadowMode)
            sceneOk = scene_.initShadow(nvrhiDevice_, "spv", "main", "main", modelFile,
                                        outError);
        else if (visbufMode)      // M7.0：优先级最高，走独立 vis buffer 三段式
            sceneOk = scene_.initVisbuf(nvrhiDevice_, "spv", "main", "main", modelFile,
                                        pullingMode, outError,
                                        pullingMode && waterEnable);   // M-WAT1
        else if (skinMode)
            sceneOk = scene_.initSkin(nvrhiDevice_, "spv", "main", "main", modelFile, outError);
        else if (hizMode)
            sceneOk = scene_.initHiz(nvrhiDevice_, "spv", "main", "main", modelFile, outError);
        // M8.2：rt 模式走 initDag 资产链（BLAS/TLAS 挂在 initDag → initBlas →
        // initTlas 上），渲染只做 RayQuery compute + 调试图呈现。
        else if (rtMode)
            sceneOk = scene_.initRt(nvrhiDevice_, "spv", "main", "main", modelFile, outError);
        else if (dagMode)
            sceneOk = scene_.initDag(nvrhiDevice_, "spv", "main", "main", modelFile, outError);
        else if (clusterMode)
            sceneOk = scene_.initCluster(nvrhiDevice_, "spv", "main", "main", modelFile, outError);
        else if (cullMode)
            sceneOk = scene_.initCull(nvrhiDevice_, "spv", "main", "main", modelFile, frustumCull, outError);
        else
            sceneOk = scene_.init(nvrhiDevice_, "spv", "main", "main", modelFile, outError);
        ;
        if (!sceneOk) return false;
        // M-TOOL0：compare 贴片链 device 注入（同 backend_dx12 注释）。
        scene_.setCompareDevice(nvrhiDevice_);
        if (!hud_.init(nvrhiDevice_, "spv", "main", "main", outError)) return false;
        // M-UI0：RmlUi 层（--rmlui-demo 才建 context / 字体 / demo 文档；缺省关 =
        // 零开销零扰动，rmlLoadDocument 走空实现回失败码）。
        if (rmluiMode && !rmlui_.init(nvrhiDevice_, "spv", "main", "main", outError))
            return false;
        info_.modelName = scene_.modelName();
        info_.skinRadius = scene_.skinRadius();
        info_.triangleCount = scene_.triangleCount();
        info_.visibleClusters = scene_.visibleClusters();     // M4.1：-1 = 暂无数据
        info_.totalClusters = scene_.clusterCount();
        info_.visibleTriangles = scene_.visibleTriangles();   // M5.2：-1 = 暂无数据
        // M5.0：屏幕误差投影球数据（cluster/dag 路径有效，normal 恒 0）。
        for (int i = 0; i < 4; ++i) info_.assetSphere[i] = scene_.assetSphere()[i];
        for (int i = 0; i < 3; ++i) {
            info_.assetBoundsMin[i] = scene_.assetBounds()[i];
            info_.assetBoundsMax[i] = scene_.assetBounds()[3 + i];
        }
        // M2.3：分层资产探测（与 DX12 同一份公共函数，规则不会漂移）。cull 模式不依赖分层资产。
        if (clusterMode) {
            lodStem_ = meshletStem(modelFile);
            lodLevelCount_ = probeLodLevelCount(lodStem_);
            info_.lodLevelCount = lodLevelCount_;
            info_.lodLevel = scene_.lodLevel();
            info_.lodMaxError = scene_.lodMaxError();
            nl::core::log::infoCh("renderer", "lod layers: ", lodLevelCount_, " | stem: ", lodStem_);
            // M3.2：可下钻组数 = 第二粗层 dagGroups（与 DX12 同一条探测逻辑）。
            if (lodLevelCount_ >= 2) {
                const std::string childFile = lodMeshFileName(lodStem_, lodLevelCount_ - 2);
                nl::core::NMeshData probe;
                std::string probeError;
                if (nl::core::loadNMesh((std::string(nl::core::paths::meshletDir() + "/") + childFile).c_str(),
                                        probe, probeError) &&
                    probe.lodMeta.dagPresent) {
                    dagGroupCount_ = static_cast<int>(probe.lodMeta.dagGroups.size());
                }
            }
            info_.dagGroupCount = dagGroupCount_;
        }

        nl::core::log::infoCh("renderer", "device ready: ", info_.adapterName,
                            " | ", info_.debugLayer,
                            " | swapchain ", extent_.width, "x", extent_.height);
        return true;
    }

    // M-ASG0：toon ramp LUT 路径转发（init 前调用，Scene 只存字符串）。
    void setToonRampFile(const char* path) override {
        scene_.setToonRampFile(path ? path : "");
    }
    // M-IBL0：--env 环境光（create 后调用——scene 已 init，直接建 env 链；
    // 失败记日志降级直光路径，不阻塞 viewer）。
    void setEnvFile(const char* path) override {
        if (!path || !*path) return;
        std::string envErr;
        if (!scene_.initEnvironment(nvrhiDevice_, path, envErr))
            nl::core::log::deviceError("env", envErr);
    }
    void dumpEnvDebug() override { scene_.dumpEnvDebug(nvrhiDevice_); }
    void setTonemap(int mode, float exposure) override { scene_.setTonemap(mode, exposure); }
    void setEnvBackgroundVisible(bool visible) override { scene_.setEnvBackgroundVisible(visible); }
    void setWaterEnable(bool on) override { scene_.setWaterEnable(on); }
    void setEnvRotation(float degrees) override { scene_.setEnvRotation(degrees); }
    // 真拆多资产（2026-11-23）：列表转发（init 前调用，Scene 只存资产规格）。
    void setNaniteAssets(const NaniteAssetDesc* assets, std::uint32_t count) override {
        scene_.setNaniteAssets(assets, count);
    }
    void resize(Extent extent) override {
        if (extent.width == 0 || extent.height == 0) return;
        if (extent.width == extent_.width && extent.height == extent_.height) return;
        if (!nvrhiDevice_ || !vulkanSwapchain_) return;

        // 顺序照 Donut / DX12：先等所有在途工作结束，再清 NVRHI 引用，
        // 最后才销毁旧 swapchain 重建。反序会让 backbuffer 在途引用未释放。
        nvrhiDevice_->waitForIdle();
        nvrhiDevice_->runGarbageCollection();
        scene_.invalidatePipelines();
        hud_.invalidatePipeline();
        sprite2d_.invalidatePipeline();   // M-SP0：framebuffer 重建后管线需重键
        for (auto& fb : framebuffers_) fb = nullptr;
        depth_ = nullptr;
        rhiTargets_.clear();
        nativeTargets_.clear();

        extent_ = extent;
        if (!recreateSwapchain()) {
            nl::core::log::deviceError("Vulkan", "resize: recreateSwapchain failed");
            return;
        }
        std::string unused;
        createTargets(unused);
        nl::core::log::infoCh("renderer", "resize -> ", extent_.width, "x", extent_.height);
    }

    // M2.3：切 LOD 层——只重传 VB/IB，pipeline / binding 不动；失败保持原层。
    bool setLodLevel(int level, std::string& outError) override {
        if (lodLevelCount_ <= 0) {
            outError = "no layered .nmesh assets (run: nanite-tools lod <base>.nmesh -o <dir>/<stem>)";
            return false;
        }
        if (level < 0 || level >= lodLevelCount_) {
            outError = "lod level " + std::to_string(level) + " out of range 0.." +
                       std::to_string(lodLevelCount_ - 1);
            return false;
        }
        const std::string file = lodMeshFileName(lodStem_, level);
        if (!scene_.setClusterLevel(nvrhiDevice_, file.c_str(), outError)) return false;
        info_.modelName = scene_.modelName();
        info_.skinRadius = scene_.skinRadius();
        info_.triangleCount = scene_.triangleCount();
        info_.lodLevel = scene_.lodLevel();
        info_.lodMaxError = scene_.lodMaxError();
        info_.dagGroup = scene_.dagGroup();
        info_.dagGroupError = scene_.dagGroupError();
        for (int i = 0; i < 4; ++i) info_.assetSphere[i] = scene_.assetSphere()[i];
        for (int i = 0; i < 3; ++i) {
            info_.assetBoundsMin[i] = scene_.assetBounds()[i];
            info_.assetBoundsMax[i] = scene_.assetBounds()[3 + i];
        }
        nl::core::log::infoCh("renderer", "lod -> ", file, " | triangles=", info_.triangleCount,
                            " maxError=", info_.lodMaxError);
        return true;
    }

    // M3.2：dag-top 组原子下钻（与 DX12 同语义）。
    bool setDagCut(int group, std::string& outError) override {
        if (lodLevelCount_ <= 0) {
            outError = "no layered .nmesh assets (run: nanite-tools lod <base>.nmesh -o <dir>/<stem>)";
            return false;
        }
        const int top = lodLevelCount_ - 1;
        if (group < 0) {
            const bool ok = setLodLevel(top, outError);
            if (ok) info_.dagGroup = -1;
            return ok;
        }
        if (lodLevelCount_ < 2) {
            outError = "dag drill needs >= 2 layers, got " + std::to_string(lodLevelCount_);
            return false;
        }
        if (group >= dagGroupCount_) {
            outError = "dag drill group " + std::to_string(group) + " out of range 0.." +
                       std::to_string(dagGroupCount_ - 1);
            return false;
        }
        const std::string topFile = lodMeshFileName(lodStem_, top);
        const std::string childFile = lodMeshFileName(lodStem_, top - 1);
        if (!scene_.setDagCut(nvrhiDevice_, topFile.c_str(), childFile.c_str(), group, outError)) {
            return false;
        }
        info_.modelName = scene_.modelName();
        info_.skinRadius = scene_.skinRadius();
        info_.triangleCount = scene_.triangleCount();
        info_.lodLevel = scene_.lodLevel();
        info_.lodMaxError = scene_.lodMaxError();
        info_.dagGroup = scene_.dagGroup();
        info_.dagGroupError = scene_.dagGroupError();
        // M5.0：下钻后球数据两套都换（viewer 按 dagGroup 选组球 / 资产球）。
        for (int i = 0; i < 4; ++i) info_.assetSphere[i] = scene_.assetSphere()[i];
        for (int i = 0; i < 3; ++i) {
            info_.assetBoundsMin[i] = scene_.assetBounds()[i];
            info_.assetBoundsMax[i] = scene_.assetBounds()[3 + i];
        }
        for (int i = 0; i < 4; ++i) info_.dagGroupSphere[i] = scene_.dagGroupSphere()[i];
        return true;
    }

    // M-E1b.0：ECS 场景加载（sceneMode=true 的 init 之后由 Renderer 转发调用）。
    // Vulkan：SPIR-V 入口恒为 "main"（加载期 setEntryName 即 SPIR-V pName，§2.4）。
    bool loadEcsScene(const SceneObjectDesc* objects, std::uint32_t objectCount,
                      const SceneLightDesc* lights, std::uint32_t lightCount,
                      float ambient, const char* sceneName,
                      std::string& outError) override {
        if (!scene_.initScene(nvrhiDevice_, "spv", "main", "main", objects, objectCount,
                              lights, lightCount, ambient, sceneName, outError)) return false;
        info_.modelName = scene_.modelName();
        info_.triangleCount = scene_.triangleCount();
        info_.instanceCount = scene_.instanceCount();
        for (int i = 0; i < 4; ++i) info_.assetSphere[i] = scene_.assetSphere()[i];
        for (int i = 0; i < 3; ++i) {
            info_.assetBoundsMin[i] = scene_.assetBounds()[i];
            info_.assetBoundsMax[i] = scene_.assetBounds()[3 + i];
        }
        return true;
    }

    // M-E1b.5 渲染用例：转发 scene_.updateObjects（每帧实例数据刷新）。
    bool updateEcsObjects(const SceneObjectDesc* objects, std::uint32_t objectCount,
                          std::string& outError) override {
        return scene_.updateObjects(nvrhiDevice_, objects, objectCount, outError);
    }

    // M-E7（Q-E7-1 拍板 A）：转发 scene_.updateLights（灯缓冲按需更新）。
    bool updateEcsLights(const SceneLightDesc* lights, std::uint32_t lightCount,
                         float ambient, std::string& outError) override {
        return scene_.updateLights(nvrhiDevice_, lights, lightCount, ambient, outError);
    }

    // M-ASG1 §1：转发 scene_.setObjectAttrs / setPrimShadingModes（per-object 属性）。
    bool setEcsObjectAttrs(const std::vector<std::uint32_t>& attrs, std::string& outError) override {
        return scene_.setObjectAttrs(nvrhiDevice_, attrs, outError);
    }
    void setPrimShadingModes(const std::vector<std::uint32_t>& modes) override {
        scene_.setPrimShadingModes(modes);
    }

    // M-PT1：.nfx v1 加载端（转发 scene_.loadParticlesNfx；运行时零 Effekseer）。
    bool loadParticlesNfx(const char* path, std::string& outError) override {
        return scene_.loadParticlesNfx(path, outError);
    }

    // M-TOOL1：编辑器粒子调参 RPC 三件套（转发 scene_；NFX1 JSON 文本口径）。
    bool particlesSetParamsJson(const char* jsonText, std::string& outError) override {
        return scene_.particlesSetParamsJson(jsonText, outError);
    }
    bool particlesGetStateJson(std::string& outJson, std::string& outError) override {
        (void)outError;   // 序列化恒成功（params_ 为值语义，无失败路径）
        outJson = scene_.particlesStateJson();
        return true;
    }
    bool particlesSaveNfx(const char* path, std::string& outError) override {
        return scene_.particlesSaveNfx(path, outError);
    }

    // M10.3：--compare 参考图加载（转发 scene_.loadCompareImage）。
    bool loadCompareImage(const char* path, std::string& outError) override {
#if NL_WITH_DEMO
        return scene_.loadCompareImage(path, outError);
#else
        (void)path;
        outError = "demo extras trimmed (NL_WITH_DEMO=0)";
        return false;
#endif
    }
    // M-RG1：--ktx2 参考图加载（转发 scene_.loadKtx2Image）。
    bool loadKtx2Image(const char* path, std::string& outError) override {
#if NL_WITH_DEMO
        return scene_.loadKtx2Image(path, outError);
#else
        (void)path;
        outError = "demo extras trimmed (NL_WITH_DEMO=0)";
        return false;
#endif
    }

    // M-EFF1：shader 热重载（转发 scene_.hotReloadShader，失败保旧）。
    bool hotReloadShader(const char* fileStem, std::string& outError) override {
        return scene_.hotReloadShader(nvrhiDevice_, fileStem, outError);
    }

    bool hotReloadTexture(const char* path, std::string& outError) override {
        return scene_.hotReloadTexture(nvrhiDevice_, path, outError);
    }

    bool renderFrame(ClearColor color, const FrameParams& frame,
                     const char* screenshotPath, HudFrame* hud, RmlUiFrame* rml,
                     Sprite2DFrame* sprite2d,
                     std::string& outError) override {
        if (!nvrhiDevice_ || !vulkanSwapchain_) { outError = "renderer not initialized"; return false; }

        const VkResult acq = vkAcquireNextImageKHR_(vulkanDevice_, vulkanSwapchain_, ~0ULL,
                                                    vulkanImageAvailableSem_, VK_NULL_HANDLE, &vulkanImageIndex_);
        if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
            if (!recreateSwapchain()) { outError = "acquire: swapchain out of date, recreate failed"; return false; }
            std::string unused; createTargets(unused);
            return true; // 下一帧再画
        }
        if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
            outError = std::string("vkAcquireNextImageKHR failed: ") + vkResultStr(acq);
            return false;
        }

        // M8.2 t0（S8-PLAN）：renderFrame 三段拆分——beginFrame / recordFrame /
        // endFrame，与 DX12 同型；acquire 与 OUT_OF_DATE 重建路径留在编排层（早退
        // 语义）。纯搬移零逻辑变化；逻辑 tick / 插值 alpha 消费留在 viewer game
        // loop（renderFrame 调用之前），beginFrame 不吞逻辑 tick（M-GL3 口径）。
        beginFrame(hud, rml, sprite2d);
        nvrhi::StagingTextureHandle staging =
            recordFrame(color, frame, screenshotPath, hud, rml, sprite2d);
        return endFrame(staging, screenshotPath, outError);
    }

    // ---- M-UI0：UiSink 落点转发（backend 未启用时恒失败码——rmlLoadDocument 回 0）----
    int  rmlLoadDocument(const char* path) override {
        return rmlui_.loadDocument(path);
    }
    bool rmlCloseDocument(int handle) override { return rmlui_.closeDocument(handle); }
    bool rmlShowDocument(int handle, bool show) override {
        return rmlui_.showDocument(handle, show);
    }
    bool rmlElementSetText(int handle, const char* elId, const char* text) override {
        return rmlui_.elementSetText(handle, elId, text);
    }
    bool rmlLoadFontFace(const char* path) override {
        return rmlui_.loadFontFace(path);
    }
    bool rmlElementGetText(int handle, const char* elId, const char** outText) override {
        return rmlui_.elementGetText(handle, elId, outText);
    }
    // M-SP1-d：sprite atlas 共享进 RmlUi + atlas 纹理取用（转发 pass 成员）。
    bool rmlRegisterExternalTexture(std::uintptr_t key, nvrhi::ITexture* tex) override {
        return rmlui_.registerExternalTexture(key, tex);
    }
    nvrhi::ITexture* spriteAtlasTexture(std::uint32_t textureId) override {
        return sprite2d_.atlasTexture(textureId);
    }

private:
    // ---- M8.2 t0 段一：beginFrame = 回读消费只能发生在这里 ----
    // imageAvailable semaphore 等待、pipeline ensure、全部 timer poll/回读消费、
    // hud build（console/audio/inputDebug 三窗口，M-I2）、info_ 写回。
    void beginFrame(HudFrame* hud, RmlUiFrame* rml, Sprite2DFrame* sprite2d) {
        // ---- frame in flight 同步安全网 ----
        // acquire 信号 imageAvailableSem；NVRHI 在下一次 submit 时等它。
        // 删掉这段等待 = 往仍被 present 占用的 image 里画 → 同步报错（S0-PLAN 校验点）。
        nvrhiDevice_->queueWaitForSemaphore(nvrhi::CommandQueue::Graphics, vulkanImageAvailableSem_, 0);

        ensurePipeline(vulkanImageIndex_);
        // HUD 全链路都不带 hud 参数时完全不碰：M0.4 及更早的回放基线保持不变。
        // M6.2：GPU timer 段**移出 HUD 块**无条件 ensure+poll——真实整帧 GPU 时间
        // 的机器出口（DeviceInfo.lastGpuMs，--no-hud 也要能出帧时间）；timer query
        // 不写任何像素目标，画面基线不受影响（M6.2 收口跑回归验证 bytes 不变）。
        if (gpuTimer_.ensure(nvrhiDevice_)) {
            float gpuMs = 0.0f;
            if (gpuTimer_.poll(gpuMs)) gpuLastMs_ = gpuMs;
            if (hud && hud->displayWidth > 0.0f) {
                // 截图回归模式：viewer 已填固定 GPU 样本，不写回真实计时，保基线 MD5 稳定。
                if (!hud->deterministic) hud->gpuMs = gpuLastMs_;
                hud->gpuTimingAvailable = true;
            }
        }
        // M-PERF1：per-pass 计时轮询（移出 HUD 块——--no-hud 也要出日志锚；
        // hud 可空，写回必须落在 hud_.build() 之前）。
        scene_.pollPassTimers(nvrhiDevice_, hud);
        if (hud && hud->displayWidth > 0.0f) {
            if (!framebuffers_.empty() && framebuffers_[0]) {
                std::string err;
                if (!hud_.ensurePipeline(nvrhiDevice_, framebuffers_[0]->getFramebufferInfo(), err))
                    nl::core::log::deviceError("Vulkan", err);
            }
            // M4.2：cull pass 计时同理，必须在 hud_.build() 之前写回标志。
            scene_.pollCullTimer(nvrhiDevice_, hud);
            // M8.0：BLAS 构建耗时（init 一次性；resolve 后恒定值）。
            scene_.pollBlasTimer(nvrhiDevice_, hud);
            // M8.1：TLAS 每帧 rebuild 耗时（每帧 begin/end，非确定性模式显示最近值）。
            scene_.pollTlasTimer(nvrhiDevice_, hud);
            // M15.1：VSM 页池占用面板填充（--vsm-panel 才 show，与 pollCullTimer
            // 同位；show=false 时零开销，既有基线零触碰）。
            scene_.pollVsmHud(hud);
            hud_.build(*hud);
        }
        // M4.1：开命令列表前消费两帧前的剔除计数回读（mapBuffer 零等待窗口）。
        scene_.pollCullStats(nvrhiDevice_);
        // M13.1：可见簇列表回读（--cluster-blas 才有数据；同窗口纪律）。
        scene_.pollClusterVisible(nvrhiDevice_);
        // M8.1：TLAS 探针 readback（--tlas-probe 才有数据；同样开列表前消费）。
        scene_.pollTlasProbe(nvrhiDevice_);
#if NL_WITH_GI
        scene_.pollPlaceReadback(nvrhiDevice_);   // M14C1 诊断：place atlas 回读轮询
        scene_.pollCacheEvidence(nvrhiDevice_);   // M-GIV2a：缓存新链执行证据回读
#endif // NL_WITH_GI
        info_.visibleClusters = scene_.visibleClusters();
        info_.visibleTriangles = scene_.visibleTriangles();   // M5.2
        info_.hizMipCount = scene_.hizMipCount();             // M6.0：hiz 模式非零
        info_.hizTopFar = scene_.hizTopFar();                 // M6.1：金字塔最高 mip（最远表面）
        info_.hizOccluded = scene_.hizOccluded();             // M6.2：被 Hi-Z 剔除簇节点数
        info_.lastGpuMs = gpuLastMs_;                         // M6.2：真实整帧 GPU 时间（机器出口）
        info_.instanceCount = scene_.instanceCount();         // M-E1b.0：ECS 场景实例数
        info_.particleAlive = scene_.particlesAlive();        // M-PT0：活粒子数（关闭恒 0）
        // M-UI0：RmlUi CPU 侧（输入喂数 + 热重载 + Update/Render 收集 draw items）。
        // 开命令列表前消费纪律同 hud build——几何上传列表在 recordFrame 之前执行完。
        if (rml && rml->enabled) rmlui_.build(*rml);
        // M-SP0：世界空间 2D 精灵的 CPU 侧构建 + 惰性建资源/管线。只在本帧
        // 显式 enabled 时触碰——缺省路径连 GPU 资源都不创建，历史基线零扰动。
        if (sprite2d && sprite2d->enabled) {
            if (!sprite2dInited_) {
                std::string spErr;
                if (!sprite2d_.init(nvrhiDevice_, "spv", spErr)) {
                    nl::core::log::deviceError("Vulkan", "sprite2d init: " + spErr);
                } else {
                    sprite2dInited_ = true;
                }
            }
            if (sprite2dInited_ && !framebuffers_.empty() && framebuffers_[0]) {
                std::string spErr;
                if (!sprite2d_.ensurePipeline(nvrhiDevice_,
                        framebuffers_[0]->getFramebufferInfo(), spErr)) {
                    nl::core::log::deviceError("Vulkan", "sprite2d pipeline: " + spErr);
                }
            }
            sprite2d_.build(sprite2d->sprites, sprite2d->spriteCount,
                            sprite2d->atlases, sprite2d->atlasCount,
                            sprite2d->displayWidth, sprite2d->displayHeight,
                            sprite2d->cameraX, sprite2d->cameraY,
                            sprite2d->pixelsPerUnit);
        }
    }

    // ---- M8.2 t0 段二：recordFrame = 帧列表生命周期唯一落点 ----
    // 唯一 open/close/execute 落点。Vulkan 帧列表 = 每帧新建局部句柄（NVRHI Vulkan
    // 语义；见 createDevice 注释；改常驻反而段错误——两后端列表复用语义不对称，
    // 各自留在自己 recordFrame 内，结构统一、语义各自落档）。返回截图 staging。
    nvrhi::StagingTextureHandle recordFrame(ClearColor color, const FrameParams& frame,
                                            const char* screenshotPath, HudFrame* hud,
                                            RmlUiFrame* rml, Sprite2DFrame* sprite2d) {
        nvrhi::CommandListHandle cmd = nvrhiDevice_->createCommandList();
        cmd->open();
        scene_.resetDrawCalls();   // M-TR0 K1：帧开始清零，之后所有 scene draw 累加
        // M0.6：timer query 包住整帧 GPU 命令；begin 失败则本帧不计时、不报错。
        bool gpuTiming = false;
        nvrhi::StagingTextureHandle staging;

        // ---- M-RG0：声明式 pass 图（Vulkan 各自注册，次序与 DX12 不统一）----
        // Vulkan 既有次序：compare → mirror → pip → RmlUi → sprite → HUD（与
        // DX12 的 compare → RmlUi → mirror 相反，是历史基线，逐字节保住）。
        RenderGraph graph;
        std::string graphErr;
        const auto viewport = nvrhi::Viewport(float(extent_.width), float(extent_.height));
        const auto fullView = viewport;

        graph.addPass({"timer.begin", {}, {}, {}, [&] { gpuTiming = gpuTimer_.begin(cmd); }}, graphErr);
        graph.addPass({"tlas.build", {}, {"tlas"}, {}, [&] { scene_.buildTlasFrame(cmd, frame); }}, graphErr);
        graph.addPass({"rt.clear", {}, {"colorRT", "depth"}, {}, [&] {
            cmd->clearTextureFloat(rhiTargets_[vulkanImageIndex_], nvrhi::TextureSubresourceSet(),
                                   nvrhi::Color(color.r, color.g, color.b, color.a));
            if (depth_) {
                cmd->clearDepthStencilTexture(depth_, nvrhi::TextureSubresourceSet(),
                                              true, 1.0f, false, 0);
            }
        }}, graphErr);
        graph.addPass({"scene.draw", {"tlas", "colorRT", "depth"},
                       {"colorRT", "depth"}, {"rt.clear"}, [&] {
            if (vulkanImageIndex_ < framebuffers_.size() && framebuffers_[vulkanImageIndex_]
                && scene_.ready() && depth_) {
                scene_.draw(cmd, framebuffers_[vulkanImageIndex_], viewport, frame);
            }
        }}, graphErr);
        graph.addPass({"scene.debugLines", {"colorRT", "depth"}, {"colorRT"}, {"scene.draw"}, [&] {
            if (vulkanImageIndex_ < framebuffers_.size() && framebuffers_[vulkanImageIndex_]
                && depth_) {
                scene_.drawDebugLines(cmd, framebuffers_[vulkanImageIndex_], viewport, frame);
            }
        }}, graphErr);
        graph.addPass({"scene.particles", {"colorRT", "depth"}, {"colorRT"}, {"scene.debugLines"}, [&] {
            if (vulkanImageIndex_ < framebuffers_.size() && framebuffers_[vulkanImageIndex_] && depth_) {
                scene_.drawParticles(cmd, framebuffers_[vulkanImageIndex_], viewport, frame);
            }
        }}, graphErr);
#if NL_WITH_DEMO
        graph.addPass({"scene.compare", {"colorRT"}, {"colorRT"}, {"scene.particles"}, [&] {
            if (vulkanImageIndex_ < framebuffers_.size() && framebuffers_[vulkanImageIndex_]) {
                scene_.drawCompareImage(cmd, framebuffers_[vulkanImageIndex_], viewport);
            }
        }}, graphErr);
        graph.addPass({"mirror.present", {"colorRT"}, {"colorRT"}, {"scene.compare"}, [&] {
            if (frame.mirrorEnable && scene_.mirrorReady()) {
                scene_.presentMirror(cmd, framebuffers_[vulkanImageIndex_], fullView);
            }
        }}, graphErr);
        graph.addPass({"pip.present", {"colorRT"}, {"colorRT"}, {"mirror.present"}, [&] {
            if (frame.pipEnable && scene_.pipReady()) {
                scene_.presentPip(cmd, framebuffers_[vulkanImageIndex_], fullView);
            }
        }}, graphErr);
#endif // NL_WITH_DEMO（OFF：链改挂 scene.particles，拓扑等价降级——M-RF2 DE 刀）
        graph.addPass({"ui.rml", {"colorRT"}, {"colorRT"},
#if NL_WITH_DEMO
                       {"pip.present"}
#else
                       {"scene.particles"}
#endif
                       , [&] {
            if (rml && rml->enabled && vulkanImageIndex_ < framebuffers_.size()
                && framebuffers_[vulkanImageIndex_]) {
                std::string rmlErr;
                if (rmlui_.ensurePipeline(nvrhiDevice_,
                        framebuffers_[vulkanImageIndex_]->getFramebufferInfo(), rmlErr)) {
                    rmlui_.draw(cmd, framebuffers_[vulkanImageIndex_], viewport);
                } else {
                    nl::core::log::errorCh("renderer", "RmlUi pipeline: ", rmlErr);
                }
            }
        }}, graphErr);
        graph.addPass({"sprite2d.draw", {"colorRT"}, {"colorRT"}, {"ui.rml"}, [&] {
            if (sprite2d && sprite2d->enabled && sprite2dInited_ &&
                vulkanImageIndex_ < framebuffers_.size() &&
                framebuffers_[vulkanImageIndex_]) {
                sprite2d_.draw(cmd, framebuffers_[vulkanImageIndex_], viewport);
            }
        }}, graphErr);
        graph.addPass({"hud.draw", {"colorRT"}, {"colorRT"}, {"sprite2d.draw"}, [&] {
            if (hud && vulkanImageIndex_ < framebuffers_.size() && framebuffers_[vulkanImageIndex_]) {
                hud_.draw(cmd, framebuffers_[vulkanImageIndex_], viewport);
            }
        }}, graphErr);
        graph.addPass({"screenshot.copy", {"colorRT"}, {"staging"}, {"hud.draw"}, [&] {
            if (screenshotPath) {
                const auto stagingDesc = nvrhi::TextureDesc()
                    .setWidth(extent_.width)
                    .setHeight(extent_.height)
                    .setFormat(vulkanSwapFormat_)
                    .setDebugName("ScreenshotReadback");
                staging = nvrhiDevice_->createStagingTexture(stagingDesc, nvrhi::CpuAccessMode::Read);
                if (staging) {
                    cmd->copyTexture(staging, nvrhi::TextureSlice(),
                                     rhiTargets_[vulkanImageIndex_], nvrhi::TextureSlice());
                }
            }
        }}, graphErr);
        graph.addPass({"timer.end", {}, {}, {"screenshot.copy"}, [&] {
            if (gpuTiming) gpuTimer_.end(cmd);
        }}, graphErr);

        if (!graph.compile(graphErr) || !graphErr.empty()) {
            nl::core::log::errorCh("renderer", "render graph: ", graphErr);
        }
        graph.cacheNames();
        graph.execute();
        info_.drawCalls = scene_.drawCalls();   // M-TR0 K1：本帧所有 scene draw 已记录

        cmd->close();
        nvrhiDevice_->executeCommandList(cmd);
        return staging;
    }

    // ---- M8.2 t0 段三：endFrame = 截图 staging 回读 + semaphore 触发 + present ----
    bool endFrame(nvrhi::StagingTextureHandle staging, const char* screenshotPath,
                  std::string& outError) {
        bool ok = true;
        if (screenshotPath) {
            if (!staging) {
                outError = "staging texture for screenshot could not be created";
                ok = false;
            } else {
                std::size_t rowPitch = 0;
                void* pixels = nvrhiDevice_->mapStagingTexture(
                    staging, nvrhi::TextureSlice(), nvrhi::CpuAccessMode::Read, &rowPitch);
                if (!pixels) {
                    outError = "mapStagingTexture returned null";
                    ok = false;
                } else {
                    ok = writeReadback(pixels, static_cast<std::uint32_t>(rowPitch), screenshotPath);
                    if (!ok) outError = std::string("writePngRGBA8 failed: ") + screenshotPath;
                    nvrhiDevice_->unmapStagingTexture(staging);
                }
            }
        }

        // NVRHI 缓冲了 semaphore 信号；用一次空 submit 真正触发 renderFinishedSem 信号。
        nvrhiDevice_->queueSignalSemaphore(nvrhi::CommandQueue::Graphics, vulkanRenderFinishedSem_, 0);
        nvrhiDevice_->executeCommandLists(nullptr, 0);

        VkPresentInfoKHR presentInfo{};
        presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        presentInfo.waitSemaphoreCount = 1;
        presentInfo.pWaitSemaphores = &vulkanRenderFinishedSem_;
        presentInfo.swapchainCount = 1;
        presentInfo.pSwapchains = &vulkanSwapchain_;
        presentInfo.pImageIndices = &vulkanImageIndex_;
        const VkResult pres = vkQueuePresentKHR_(vulkanPresentQueue_, &presentInfo);
        if (pres == VK_ERROR_OUT_OF_DATE_KHR) {
            // swapchain 已失效（resize / 窗口状态变化等）。重建后下一帧重试，不计入错误。
            // 这与 acquire 阶段的 OUT_OF_DATE 处理一致，是标准 Vulkan 实践。
            recreateSwapchain();
            std::string unused; createTargets(unused);
            return true;
        }
        if (pres != VK_SUCCESS && pres != VK_SUBOPTIMAL_KHR) {
            outError = std::string("vkQueuePresentKHR failed: ") + vkResultStr(pres);
            ok = false;
        }

        // 不再每帧 waitForIdle（那是 frame-in-flight=1）。Vulkan 的 frame-in-flight=2
        // 由 acquire/present semaphore 门控：最多 swapchain 张数（2~3）帧在途，CPU 不空等。
        nvrhiDevice_->runGarbageCollection();
        return ok;
    }

public:
    // 无 VVL（零厂商 SDK），NVRHI 错误已由回调计入 log::deviceError；这里返回 0 不重复计数。
    int drainMessages() override { return 0; }

    const DeviceInfo& info() const override { return info_; }
    Extent extent() const override { return extent_; }

private:
    bool createInstance(std::string& outError) {
        // loader 由驱动自带，运行时加载，避免依赖 vulkan-1.lib 导入库（本机没有）。
        vulkanModule_ = LoadLibraryW(L"vulkan-1.dll");
        if (!vulkanModule_) {
            outError = "failed to LoadLibrary vulkan-1.dll (Vulkan loader 缺失？)";
            return false;
        }
        getInstanceProcAddr_ = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            GetProcAddress(vulkanModule_, "vkGetInstanceProcAddr"));
        if (!getInstanceProcAddr_) {
            outError = "vkGetInstanceProcAddr not found in vulkan-1.dll";
            return false;
        }
        // vkCreateInstance 是 loader 极少数静态导出的函数之一，可经 NULL instance 取得。
        vkCreateInstance_ = loadProc<PFN_vkCreateInstance>(getInstanceProcAddr_, nullptr, "vkCreateInstance");

        const char* instanceExts[] = {
            VK_KHR_SURFACE_EXTENSION_NAME,
            VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
        };

        VkApplicationInfo appInfo{};
        appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "nl-engine";
        appInfo.applicationVersion = 1;
        appInfo.pEngineName = "nl-engine";
        appInfo.engineVersion = 1;
        appInfo.apiVersion = VK_API_VERSION_1_2;

        VkInstanceCreateInfo instInfo{};
        instInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        instInfo.pApplicationInfo = &appInfo;
        instInfo.enabledLayerCount = 0;
        instInfo.enabledExtensionCount = sizeof(instanceExts) / sizeof(instanceExts[0]);
        instInfo.ppEnabledExtensionNames = instanceExts;

        const VkResult r = vkCreateInstance_(&instInfo, nullptr, &vulkanInstance_);
        if (r != VK_SUCCESS) {
            outError = std::string("vkCreateInstance failed: ") + vkResultStr(r);
            return false;
        }
        // 有了 instance，把其余 Vulkan 函数（核心 + KHR 扩展）一次性解析出来。
        loadRemaining();
        return true;
    }

    // 用 instance 解析除 vkCreateInstance 之外的全部 Vulkan 函数指针。
    void loadRemaining() {
        vkDestroyInstance_      = loadProc<PFN_vkDestroyInstance>(getInstanceProcAddr_, vulkanInstance_, "vkDestroyInstance");
        vkEnumeratePhysicalDevices_ = loadProc<PFN_vkEnumeratePhysicalDevices>(getInstanceProcAddr_, vulkanInstance_, "vkEnumeratePhysicalDevices");
        vkGetPhysicalDeviceProperties_ = loadProc<PFN_vkGetPhysicalDeviceProperties>(getInstanceProcAddr_, vulkanInstance_, "vkGetPhysicalDeviceProperties");
        vkGetPhysicalDeviceQueueFamilyProperties_ = loadProc<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(getInstanceProcAddr_, vulkanInstance_, "vkGetPhysicalDeviceQueueFamilyProperties");
        vkGetPhysicalDeviceSurfaceSupportKHR_ = loadProc<PFN_vkGetPhysicalDeviceSurfaceSupportKHR>(getInstanceProcAddr_, vulkanInstance_, "vkGetPhysicalDeviceSurfaceSupportKHR");
        vkCreateWin32SurfaceKHR_ = loadProc<PFN_vkCreateWin32SurfaceKHR>(getInstanceProcAddr_, vulkanInstance_, "vkCreateWin32SurfaceKHR");
        vkCreateDevice_        = loadProc<PFN_vkCreateDevice>(getInstanceProcAddr_, vulkanInstance_, "vkCreateDevice");
        vkGetDeviceQueue_      = loadProc<PFN_vkGetDeviceQueue>(getInstanceProcAddr_, vulkanInstance_, "vkGetDeviceQueue");
        // M8.0：设备扩展支持查询（RT 扩展按物理设备实际支持情况启用）。
        vkEnumerateDeviceExtensionProperties_ = loadProc<PFN_vkEnumerateDeviceExtensionProperties>(
            getInstanceProcAddr_, vulkanInstance_, "vkEnumerateDeviceExtensionProperties");
        vkGetPhysicalDeviceFeatures2_ = loadProc<PFN_vkGetPhysicalDeviceFeatures2>(getInstanceProcAddr_, vulkanInstance_, "vkGetPhysicalDeviceFeatures2");
        vkGetPhysicalDeviceSurfaceCapabilitiesKHR_ = loadProc<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(getInstanceProcAddr_, vulkanInstance_, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
        vkGetPhysicalDeviceSurfaceFormatsKHR_ = loadProc<PFN_vkGetPhysicalDeviceSurfaceFormatsKHR>(getInstanceProcAddr_, vulkanInstance_, "vkGetPhysicalDeviceSurfaceFormatsKHR");
        vkCreateSwapchainKHR_  = loadProc<PFN_vkCreateSwapchainKHR>(getInstanceProcAddr_, vulkanInstance_, "vkCreateSwapchainKHR");
        vkCreateSemaphore_     = loadProc<PFN_vkCreateSemaphore>(getInstanceProcAddr_, vulkanInstance_, "vkCreateSemaphore");
        vkDestroySemaphore_    = loadProc<PFN_vkDestroySemaphore>(getInstanceProcAddr_, vulkanInstance_, "vkDestroySemaphore");
        vkDestroySwapchainKHR_ = loadProc<PFN_vkDestroySwapchainKHR>(getInstanceProcAddr_, vulkanInstance_, "vkDestroySwapchainKHR");
        vkGetSwapchainImagesKHR_ = loadProc<PFN_vkGetSwapchainImagesKHR>(getInstanceProcAddr_, vulkanInstance_, "vkGetSwapchainImagesKHR");
        vkAcquireNextImageKHR_ = loadProc<PFN_vkAcquireNextImageKHR>(getInstanceProcAddr_, vulkanInstance_, "vkAcquireNextImageKHR");
        vkQueuePresentKHR_     = loadProc<PFN_vkQueuePresentKHR>(getInstanceProcAddr_, vulkanInstance_, "vkQueuePresentKHR");
        vkDestroySurfaceKHR_   = loadProc<PFN_vkDestroySurfaceKHR>(getInstanceProcAddr_, vulkanInstance_, "vkDestroySurfaceKHR");
        vkDestroyDevice_       = loadProc<PFN_vkDestroyDevice>(getInstanceProcAddr_, vulkanInstance_, "vkDestroyDevice");
    }

    bool createSurface(std::string& outError) {
        VkWin32SurfaceCreateInfoKHR surfInfo{};
        surfInfo.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
        surfInfo.hinstance = GetModuleHandle(nullptr);
        surfInfo.hwnd = hwnd_;
        const VkResult r = vkCreateWin32SurfaceKHR_(vulkanInstance_, &surfInfo, nullptr, &vulkanSurface_);
        if (r != VK_SUCCESS) {
            outError = std::string("vkCreateWin32SurfaceKHR failed: ") + vkResultStr(r);
            return false;
        }
        return true;
    }

    bool pickPhysicalDevice(std::string& outError) {
        uint32_t count = 0;
        vkEnumeratePhysicalDevices_(vulkanInstance_, &count, nullptr);
        if (count == 0) { outError = "no Vulkan physical devices"; return false; }
        std::vector<VkPhysicalDevice> phys(count);
        vkEnumeratePhysicalDevices_(vulkanInstance_, &count, phys.data());

        for (VkPhysicalDevice p : phys) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties_(p, &props);
            uint32_t qfCount = 0;
            vkGetPhysicalDeviceQueueFamilyProperties_(p, &qfCount, nullptr);
            std::vector<VkQueueFamilyProperties> qf(qfCount);
            vkGetPhysicalDeviceQueueFamilyProperties_(p, &qfCount, qf.data());

            uint32_t g = UINT32_MAX;
            uint32_t pres = UINT32_MAX;
            for (uint32_t i = 0; i < qfCount; ++i) {
                if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) g = i;
                VkBool32 support = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR_(p, i, vulkanSurface_, &support);
                if (support == VK_TRUE) pres = i;
            }
            if (g != UINT32_MAX && pres != UINT32_MAX) {
                vulkanPhysicalDevice_ = p;
                vulkanGraphicsFamily_ = g;
                vulkanPresentFamily_ = pres;
                info_.adapterName = props.deviceName;
                return true;
            }
        }
        outError = "no Vulkan physical device with graphics + present support";
        return false;
    }

    bool createDevice(std::string& outError) {
        const float priority = 1.0f;
        std::vector<VkDeviceQueueCreateInfo> qcis;
        VkDeviceQueueCreateInfo gqci{};
        gqci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        gqci.queueFamilyIndex = vulkanGraphicsFamily_;
        gqci.queueCount = 1;
        gqci.pQueuePriorities = &priority;
        qcis.push_back(gqci);
        if (vulkanPresentFamily_ != vulkanGraphicsFamily_) {
            VkDeviceQueueCreateInfo pqci{};
            pqci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
            pqci.queueFamilyIndex = vulkanPresentFamily_;
            pqci.queueCount = 1;
            pqci.pQueuePriorities = &priority;
            qcis.push_back(pqci);
        }

        // M7.0（S7）：64 位 buffer 原子是 vis buffer 的硬前提。reportFeatures()
        // 只做查询，真正启用必须在 vkCreateDevice 这里挂 feature 结构 + 扩展。
        // 结构体是 Vulkan 1.4 头文件里独立的 VkPhysicalDeviceShaderAtomicInt64Features
        // （已从 Vulkan12Features 拆出），直接挂 DeviceCreateInfo::pNext 即可；
        // pEnabledFeatures 仍保留 legacy 全 0 结构（规范只禁止与 Features2 混用）。
        VkPhysicalDeviceShaderAtomicInt64Features atom64Query{};
        atom64Query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES;
        VkPhysicalDeviceFeatures2 featuresQuery{};
        featuresQuery.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        featuresQuery.pNext = &atom64Query;
        vkGetPhysicalDeviceFeatures2_(vulkanPhysicalDevice_, &featuresQuery);

        std::vector<const char*> deviceExts = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
        VkPhysicalDeviceShaderAtomicInt64Features atom64Enable{};
        atom64Enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES;
        bool atom64Enabled = false;
        if (atom64Query.shaderBufferInt64Atomics == VK_TRUE) {
            // 只开 buffer 位：M7.0 的 vis buffer 是 RWStructuredBuffer<uint64_t>，
            // 不需要 shared/image 两位，也不额外要求 VK_EXT_shader_image_atomic_int64。
            atom64Enable.shaderBufferInt64Atomics = VK_TRUE;
            deviceExts.push_back(VK_KHR_SHADER_ATOMIC_INT64_EXTENSION_NAME);
            atom64Enabled = true;
        } else {
            nl::core::log::warnCh("renderer", "shaderBufferInt64Atomics unsupported; --mode visbuf will fail");
        }

        // ---- M8.0（S8.0）：RT 扩展 + feature 链（BLAS 构建硬前提）----
        // 按 S8-PLAN 预研：NVRHI 从 DeviceDesc.deviceExtensions 映射内部扩展标志
        // （KHR_acceleration_structure / KHR_ray_query / buffer_device_address），
        // 所以这里启用的扩展名单必须同时传给 NVRHI（createDevice 尾部）。
        // 扩展依赖：VK_KHR_acceleration_structure 依赖 VK_KHR_deferred_host_operations。
        uint32_t devExtCount = 0;
        vkEnumerateDeviceExtensionProperties_(vulkanPhysicalDevice_, nullptr, &devExtCount, nullptr);
        std::vector<VkExtensionProperties> devExts(devExtCount);
        if (devExtCount > 0)
            vkEnumerateDeviceExtensionProperties_(vulkanPhysicalDevice_, nullptr, &devExtCount, devExts.data());
        auto hasExt = [&](const char* name) {
            for (const auto& e : devExts)
                if (std::strcmp(e.extensionName, name) == 0) return true;
            return false;
        };

        // ---- M-RF5：descriptor indexing + mutable descriptor type（bindless SRV 表硬前提）----
        // slangc ResourceDescriptorHeap 产物 = NVRHI MutableSrvUavCbv layout（§9.2 实读），
        // VK 端 NVRHI 需两项：① descriptor indexing 三位（runtimeDescriptorArray /
        // sampledImageUpdateAfterBind / partiallyBound）；② VK_EXT_mutable_descriptor_type
        //（vulkan-resource-bindings.cpp:124 硬检查，缺则 createBindlessLayout 报错）。
        // 两者都由 NVRHI 从 DeviceDesc.deviceExtensions 名单映射内部标志（vulkan-device.cpp
        // extensionStringMap），只需把扩展名加进 deviceExts，feature 结构由 NVRHI 开。
        // 与 atom64 同款条件挂法：驱动支持才开，缺则明确报错（§7 R4：不静默回退双口径）。
        const bool dciAvailable = hasExt(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
        bool descriptorIndexingEnabled = false;
        VkPhysicalDeviceDescriptorIndexingFeatures dciEnable{};
        dciEnable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;
        if (dciAvailable) {
            VkPhysicalDeviceFeatures2 f2q{};
            f2q.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            VkPhysicalDeviceDescriptorIndexingFeatures dq{};
            dq.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;
            f2q.pNext = &dq;
            vkGetPhysicalDeviceFeatures2_(vulkanPhysicalDevice_, &f2q);
            if (dq.runtimeDescriptorArray && dq.descriptorBindingSampledImageUpdateAfterBind
                && dq.descriptorBindingPartiallyBound) {
                dciEnable.runtimeDescriptorArray = VK_TRUE;
                dciEnable.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
                dciEnable.descriptorBindingPartiallyBound = VK_TRUE;
                deviceExts.push_back(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
                descriptorIndexingEnabled = true;
            }
        }
        // Mutable bindless 硬前提：VK_EXT_mutable_descriptor_type。RTX 4060 /驱动 551+
        // 实测支持；缺则明确报错（不静默回退——§7 R4）。
        // 注意：启用该扩展必须同时挂 VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT
        // （mutableDescriptorType=VK_TRUE）进 pNext 链，否则 device 创建后 descriptor
        // set layout 类型无效 → bindless heap 采样空 descriptor（模型全黑、无报错）。
        VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT mutableEnable{};
        mutableEnable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT;
        bool mutableDescriptorEnabled = false;
        if (hasExt(VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME)
            && descriptorIndexingEnabled) {
            mutableEnable.mutableDescriptorType = VK_TRUE;
            deviceExts.push_back(VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME);
            mutableDescriptorEnabled = true;
        } else
            nl::core::log::warnCh("renderer", "VK_EXT_mutable_descriptor_type unavailable; bindless material path unavailable");
        if (!descriptorIndexingEnabled)
            nl::core::log::warnCh("renderer", "VK_EXT_descriptor_indexing unavailable; bindless material path unavailable");

        // ---- M-MS0：mesh shader 扩展 + feature（--mesh-raster 硬件分支）----
        // 与 atom64 同款条件挂法：驱动支持才开（RTX 4060 实测有 VK_EXT_mesh_shader）。
        // NVRHI 从 DeviceDesc.deviceExtensions 映射 EXT_mesh_shader 内部标志（
        // vulkan-device.cpp extensionStringMap），启用名单已在 deviceExts 里同步；
        // Feature::Meshlets 查询 = 该标志。缺省不开时 --mesh-raster 走软回落。
        bool meshShaderEnabled = false;
        VkPhysicalDeviceMeshShaderFeaturesEXT meshEnable{};
        meshEnable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT;
        if (hasExt(VK_EXT_MESH_SHADER_EXTENSION_NAME)) {
            // 特性位查询（同 atom64 先例，Features2 pNext 逐个挂）。
            VkPhysicalDeviceFeatures2 f2q{};
            f2q.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            VkPhysicalDeviceMeshShaderFeaturesEXT mq{};
            mq.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT;
            f2q.pNext = &mq;
            vkGetPhysicalDeviceFeatures2_(vulkanPhysicalDevice_, &f2q);
            if (mq.meshShader == VK_TRUE) {
                meshEnable.meshShader = VK_TRUE;
                deviceExts.push_back(VK_EXT_MESH_SHADER_EXTENSION_NAME);
                meshShaderEnabled = true;
            }
        }
        if (!meshShaderEnabled)
            nl::core::log::warnCh("renderer", "VK_EXT_mesh_shader unavailable; --mesh-raster falls back to software raster");

        const bool rtAccel = hasExt(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
        const bool rtQuery = hasExt(VK_KHR_RAY_QUERY_EXTENSION_NAME);
        bool bdaEnabled = false, rtEnabled = false;
        if (rtAccel) {
            deviceExts.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
            deviceExts.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
            if (rtQuery) deviceExts.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
            if (hasExt(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME))
                deviceExts.push_back(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
            bdaEnabled = true;
            rtEnabled = true;
        } else {
            nl::core::log::warnCh("renderer", "VK_KHR_acceleration_structure unsupported; --mode rt (S8) will fail");
        }
        // feature 链（pNext 逐个挂，pEnabledFeatures 保留 legacy 全 0 结构不变）：
        //   bufferDeviceAddress（AS 构建按 device address 取几何）→ accelerationStructure
        //   → rayQuery（M8.2 Slang RayQuery 用，提前开好）。
        VkPhysicalDeviceBufferDeviceAddressFeatures bdaEnable{};
        bdaEnable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
        bdaEnable.bufferDeviceAddress = VK_TRUE;
        VkPhysicalDeviceAccelerationStructureFeaturesKHR accelEnable{};
        accelEnable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
        accelEnable.accelerationStructure = VK_TRUE;
        VkPhysicalDeviceRayQueryFeaturesKHR rayQueryEnable{};
        rayQueryEnable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
        rayQueryEnable.rayQuery = VK_TRUE;
        bdaEnable.pNext = &accelEnable;
        accelEnable.pNext = &rayQueryEnable;

        VkPhysicalDeviceFeatures features{}; // 默认特性足够画一个清屏三角形

        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = static_cast<uint32_t>(qcis.size());
        dci.pQueueCreateInfos = qcis.data();
        dci.enabledExtensionCount = static_cast<uint32_t>(deviceExts.size());
        dci.ppEnabledExtensionNames = deviceExts.data();
        dci.pEnabledFeatures = &features;
        // pNext 链：atom64（M7.0，条件挂）→ descriptorIndexing（M-RF5，条件挂）
        // → RT 三兄弟（M8.0，条件挂）→ meshShader（M-MS0，条件挂）。
        void* featureChain = nullptr;
        if (atom64Enabled) { atom64Enable.pNext = featureChain; featureChain = &atom64Enable; }
        if (descriptorIndexingEnabled) { dciEnable.pNext = featureChain; featureChain = &dciEnable; }
        if (mutableDescriptorEnabled) { mutableEnable.pNext = featureChain; featureChain = &mutableEnable; }
        if (bdaEnabled)    { bdaEnable.pNext = featureChain;    featureChain = &bdaEnable; }
        if (meshShaderEnabled) { meshEnable.pNext = featureChain; featureChain = &meshEnable; }
        dci.pNext = featureChain;

        const VkResult r = vkCreateDevice_(vulkanPhysicalDevice_, &dci, nullptr, &vulkanDevice_);
        if (r != VK_SUCCESS) {
            outError = std::string("vkCreateDevice failed: ") + vkResultStr(r);
            return false;
        }
        vkGetDeviceQueue_(vulkanDevice_, vulkanGraphicsFamily_, 0, &vulkanGraphicsQueue_);
        vulkanPresentQueue_ = (vulkanPresentFamily_ == vulkanGraphicsFamily_) ? vulkanGraphicsQueue_ : VK_NULL_HANDLE;
        if (!vulkanPresentQueue_) vkGetDeviceQueue_(vulkanDevice_, vulkanPresentFamily_, 0, &vulkanPresentQueue_);

        nvrhi::vulkan::DeviceDesc desc;
        desc.errorCB = &nvrhiMessageCallback_;
        desc.instance = vulkanInstance_;
        desc.physicalDevice = vulkanPhysicalDevice_;
        desc.device = vulkanDevice_;
        desc.graphicsQueue = vulkanGraphicsQueue_;
        desc.graphicsQueueIndex = static_cast<int>(vulkanGraphicsFamily_);
        // M8.0：NVRHI 按扩展名映射内部能力标志（KHR_acceleration_structure /
        // KHR_ray_query / buffer_device_address），启用名单必须同步给它。
        desc.deviceExtensions = deviceExts.data();
        desc.numDeviceExtensions = deviceExts.size();
        desc.bufferDeviceAddressSupported = bdaEnabled;
        nvrhiDeviceHandle_ = nvrhi::vulkan::createDevice(desc); // 内部会初始化 Vulkan 动态 dispatcher
        if (!nvrhiDeviceHandle_) { outError = "nvrhi::vulkan::createDevice returned null"; return false; }
        // 注意：Vulkan 的 semaphore 协调方法只在 raw vulkan::IDevice 上可用，
        // NVRHI 的 validation 包裹层不暴露它们，故这里直接用 raw device（Donut 同款做法）。
        nvrhiDevice_ = nvrhiDeviceHandle_;
        // 注意：Vulkan 侧帧列表保持每帧新建（NVRHI Vulkan 的 scratch/upload 池生命
        // 周期由队列侧引用跟踪管理，per-frame 模式全量回归实测绿；改成常驻复用反而
        // 段错误——两后端列表复用语义不对称，M8.1 实测沉淀）。
        if (rtEnabled) {
            nl::core::log::infoCh("renderer", "rt extensions enabled: acceleration_structure",
                                rtQuery ? "+ray_query" : "",
                                bdaEnabled ? "+buffer_device_address" : "");
        }
        return true;
    }

    void reportFeatures() {
        info_.rayQuery = nvrhiDevice_->queryFeatureSupport(nvrhi::Feature::RayQuery);
        info_.indirectDraw = true;

        // Vulkan 1.4 头文件里 64 位整型原子已从 Vulkan12Features 拆到
        // ShaderAtomicInt64Features 独立结构，需单独挂在 pNext 链上查询。
        VkPhysicalDeviceVulkan12Features vk12{};
        vk12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        VkPhysicalDeviceShaderAtomicInt64Features atom64{};
        atom64.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES;
        vk12.pNext = &atom64;
        VkPhysicalDeviceFeatures2 features2{};
        features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features2.pNext = &vk12;
        vkGetPhysicalDeviceFeatures2_(vulkanPhysicalDevice_, &features2);
        info_.shaderInt64Atomics = (atom64.shaderBufferInt64Atomics == VK_TRUE)
                                || (atom64.shaderSharedInt64Atomics == VK_TRUE);

        nl::core::log::infoCh("renderer", "features: rayQuery=", info_.rayQuery ? 1 : 0,
                            " shaderInt64Atomics=", info_.shaderInt64Atomics ? 1 : 0,
                            " indirectDraw=", info_.indirectDraw ? 1 : 0);
        if (!info_.rayQuery || !info_.shaderInt64Atomics) {
            nl::core::log::warnCh("renderer", "feature report has unsupported items; S7/S8 需按此能力调整");
        }
    }

    bool createSwapchain(std::string& outError) {
        VkSurfaceCapabilitiesKHR caps{};
        vkGetPhysicalDeviceSurfaceCapabilitiesKHR_(vulkanPhysicalDevice_, vulkanSurface_, &caps);

        uint32_t fmtCount = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR_(vulkanPhysicalDevice_, vulkanSurface_, &fmtCount, nullptr);
        std::vector<VkSurfaceFormatKHR> fmts(fmtCount);
        vkGetPhysicalDeviceSurfaceFormatsKHR_(vulkanPhysicalDevice_, vulkanSurface_, &fmtCount, fmts.data());

        // 优先 R8G8B8A8_UNORM，和 DX12 的 RGBA 截图字节序一致；
        // 否则退回 B8G8R8A8_UNORM（spec 保证支持），截图时做 R/B 交换。
        VkFormat chosen = VK_FORMAT_UNDEFINED;
        for (const auto& f : fmts) {
            if (f.format == VK_FORMAT_R8G8B8A8_UNORM) { chosen = VK_FORMAT_R8G8B8A8_UNORM; break; }
        }
        if (chosen == VK_FORMAT_UNDEFINED) {
            for (const auto& f : fmts) {
                if (f.format == VK_FORMAT_B8G8R8A8_UNORM) { chosen = VK_FORMAT_B8G8R8A8_UNORM; break; }
            }
        }
        if (chosen == VK_FORMAT_UNDEFINED) chosen = fmts.empty() ? VK_FORMAT_B8G8R8A8_UNORM : fmts[0].format;

        vulkanSwapFormat_ = (chosen == VK_FORMAT_R8G8B8A8_UNORM)
            ? nvrhi::Format::RGBA8_UNORM
            : nvrhi::Format::BGRA8_UNORM;
        vulkanSwapRB_ = (vulkanSwapFormat_ == nvrhi::Format::BGRA8_UNORM);

        VkColorSpaceKHR colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        for (const auto& f : fmts) {
            if (f.format == chosen) { colorSpace = f.colorSpace; break; }
        }

        uint32_t w = extent_.width, h = extent_.height;
        if (caps.minImageExtent.width > w) w = caps.minImageExtent.width;
        if (caps.minImageExtent.height > h) h = caps.minImageExtent.height;
        if (caps.maxImageExtent.width < w) w = caps.maxImageExtent.width;
        if (caps.maxImageExtent.height < h) h = caps.maxImageExtent.height;
        extent_.width = w; extent_.height = h;

        uint32_t minImages = caps.minImageCount + 1;
        if (caps.maxImageCount > 0 && minImages > caps.maxImageCount) minImages = caps.maxImageCount;

        VkSwapchainCreateInfoKHR sci{};
        sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        sci.surface = vulkanSurface_;
        sci.minImageCount = minImages;
        sci.imageFormat = chosen;
        sci.imageColorSpace = colorSpace;
        sci.imageExtent = { w, h };
        sci.imageArrayLayers = 1;
        sci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        sci.imageSharingMode = (vulkanGraphicsFamily_ == vulkanPresentFamily_)
            ? VK_SHARING_MODE_EXCLUSIVE : VK_SHARING_MODE_CONCURRENT;
        if (sci.imageSharingMode == VK_SHARING_MODE_CONCURRENT) {
            uint32_t idxs[2] = { vulkanGraphicsFamily_, vulkanPresentFamily_ };
            sci.queueFamilyIndexCount = 2;
            sci.pQueueFamilyIndices = idxs;
        }
        sci.preTransform = caps.currentTransform;
        sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        sci.clipped = VK_TRUE;
        sci.oldSwapchain = VK_NULL_HANDLE;

        const VkResult r = vkCreateSwapchainKHR_(vulkanDevice_, &sci, nullptr, &vulkanSwapchain_);
        if (r != VK_SUCCESS) {
            outError = std::string("vkCreateSwapchainKHR failed: ") + vkResultStr(r);
            return false;
        }

        // 二进制 semaphore：acquire 信号一个，present 等另一个。
        VkSemaphoreCreateInfo semInfo{};
        semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        vkCreateSemaphore_(vulkanDevice_, &semInfo, nullptr, &vulkanImageAvailableSem_);
        vkCreateSemaphore_(vulkanDevice_, &semInfo, nullptr, &vulkanRenderFinishedSem_);
        return true;
    }

    bool recreateSwapchain() {
        vulkanSafeWait();
        // acquire / present 的 OUT_OF_DATE 也会走这里：旧的 framebuffer 与 depth
        // 必须一并失效，否则 createTargets() 之后还在引用已销毁的 swapchain image。
        scene_.invalidatePipelines();
        hud_.invalidatePipeline();
        sprite2d_.invalidatePipeline();   // M-SP0：framebuffer 重建后管线需重键
        for (auto& fb : framebuffers_) fb = nullptr;
        depth_ = nullptr;
        if (vulkanSwapchain_) {
            rhiTargets_.clear();
            nativeTargets_.clear();
            vkDestroySwapchainKHR_(vulkanDevice_, vulkanSwapchain_, nullptr);
            vulkanSwapchain_ = VK_NULL_HANDLE;
        }
        std::string err;
        if (!createSwapchain(err)) {
            nl::core::log::deviceError("Vulkan", err);
            return false;
        }
        return true;
    }

    bool createTargets(std::string& outError) {
        rhiTargets_.clear();
        nativeTargets_.clear();

        uint32_t count = 0;
        vkGetSwapchainImagesKHR_(vulkanDevice_, vulkanSwapchain_, &count, nullptr);
        std::vector<VkImage> images(count);
        vkGetSwapchainImagesKHR_(vulkanDevice_, vulkanSwapchain_, &count, images.data());

        for (VkImage img : images) {
            nvrhi::TextureDesc texDesc;
            texDesc.width = extent_.width;
            texDesc.height = extent_.height;
            texDesc.format = vulkanSwapFormat_;
            texDesc.debugName = "SwapChainBuffer";
            texDesc.isRenderTarget = true;
            texDesc.initialState = nvrhi::ResourceStates::Present;
            texDesc.keepInitialState = true;

            auto handle = nvrhiDevice_->createHandleForNativeTexture(
                nvrhi::ObjectTypes::VK_Image, nvrhi::Object(img), texDesc);
            if (!handle) { outError = "createHandleForNativeTexture failed"; return false; }
            rhiTargets_.push_back(handle);
            nativeTargets_.push_back(img);
        }

        // M0.4 深度缓冲：随 swapchain 尺寸一起重建，为每个 framebuffer 提供 depth attachment。
        nvrhi::TextureDesc depthDesc;
        depthDesc.width = extent_.width;
        depthDesc.height = extent_.height;
        depthDesc.format = nvrhi::Format::D32;
        depthDesc.debugName = "SceneDepth";
        depthDesc.isRenderTarget = true;
        depthDesc.initialState = nvrhi::ResourceStates::DepthWrite;
        depthDesc.keepInitialState = true;
        depthDesc.setClearValue(nvrhi::Color(1.0f));
        depth_ = nvrhiDevice_->createTexture(depthDesc);
        if (!depth_) { outError = "createTexture failed for depth buffer"; return false; }
        // T0：场景深度注入 Scene——离屏 HDR fb 复用本 depth_（overlay 深度语义不变）。
        scene_.setSharedDepth(depth_);
        return true;
    }

    // BGRA 回读时把 R/B 交换成 RGBA，保证和 DX12 截图字节序一致。
    bool writeReadback(void* pixels, std::uint32_t rowPitch, const char* path) {
        if (!vulkanSwapRB_) {
            return writePngRGBA8(path, pixels, extent_.width, extent_.height, rowPitch);
        }
        const std::uint32_t w = extent_.width, h = extent_.height;
        const std::uint8_t* src = static_cast<const std::uint8_t*>(pixels);
        std::vector<std::uint8_t> rgba(static_cast<size_t>(rowPitch) * h);
        for (std::uint32_t y = 0; y < h; ++y) {
            const std::uint8_t* s = src + static_cast<size_t>(y) * rowPitch;
            std::uint8_t* d = rgba.data() + static_cast<size_t>(y) * rowPitch;
            for (std::uint32_t x = 0; x < w; ++x) {
                const std::uint8_t b = s[0], g = s[1], r = s[2], a = s[3];
                d[0] = r; d[1] = g; d[2] = b; d[3] = a;
                s += 4; d += 4;
            }
        }
        return writePngRGBA8(path, rgba.data(), w, h, rowPitch);
    }

    void vulkanSafeWait() {
        if (vulkanDevice_) nvrhiDevice_->waitForIdle();
    }

    void shutdown() {
        if (vulkanDevice_) nvrhiDevice_->waitForIdle();
        // 场景 / HUD 资源（含 binding set / pipeline）必须在 device 仍存活时释放。
        scene_.shutdown();
        hud_.shutdown();
        sprite2d_.shutdown();   // M-SP0：device 仍存活时释放 2D pass 全部资源
        rmlui_.shutdown();   // M-UI0：RmlUi context / 几何 / 纹理（device 存活期释放）
        gpuTimer_.shutdown();   // M0.6：device 仍存活时释放 timer query
        for (auto& fb : framebuffers_) fb = nullptr;
        depth_ = nullptr;
        rhiTargets_.clear();
        nativeTargets_.clear();

        // 关键析构顺序：NVRHI 只持有 VkDevice 的「非拥有」包装（vk::Device），
        // 其 Device::~Device() 会用该 device 销毁内部 query pool / pipeline cache /
        // descriptor set layout。必须在销毁原生 VkDevice 之前先把 NVRHI 句柄 Reset，
        // 否则 NVRHI 析构作用于已销毁的 device → use-after-free → 退出段错误（139）。
        // 注意 NVRHI 自身从不 vkDestroyDevice（全源码无此调用），故 VkDevice 只由本
        // 后端销毁一次，不存在双重销毁。
        nvrhiDeviceHandle_.Reset();
        nvrhiDevice_ = nullptr;

        if (vulkanImageAvailableSem_) vkDestroySemaphore_(vulkanDevice_, vulkanImageAvailableSem_, nullptr);
        if (vulkanRenderFinishedSem_) vkDestroySemaphore_(vulkanDevice_, vulkanRenderFinishedSem_, nullptr);
        if (vulkanSwapchain_) vkDestroySwapchainKHR_(vulkanDevice_, vulkanSwapchain_, nullptr);
        if (vulkanSurface_) vkDestroySurfaceKHR_(vulkanInstance_, vulkanSurface_, nullptr);
        if (vulkanDevice_) vkDestroyDevice_(vulkanDevice_, nullptr);
        if (vulkanInstance_) vkDestroyInstance_(vulkanInstance_, nullptr);

        vulkanSwapchain_ = VK_NULL_HANDLE;
        vulkanSurface_ = VK_NULL_HANDLE;
        vulkanDevice_ = VK_NULL_HANDLE;
        vulkanInstance_ = VK_NULL_HANDLE;
        // 注意：vulkan-1.dll（图形 loader）不在 shutdown 卸载——NVRHI 内部仍持有其引用，
        // 进程退出时的静态析构还会用到；卸载会导致退出段错误。让它随进程生命周期存在即可。
    }

    // M0.4：懒建 framebuffer（color + depth）与两套 pipeline（开/关背面剔除）。
    void ensurePipeline(uint32_t index);

    HWND hwnd_ = nullptr;
    Extent extent_{};
    DeviceInfo info_{};
    std::string lodStem_;              // M2.3：<stem>.lodN.nmesh 的 stem
    int lodLevelCount_ = 0;            // 0 = 没有分层资产
    int dagGroupCount_ = 0;            // M3.2：可下钻组数（第二粗层 dagGroups）
    NvrhiMessageCallback nvrhiMessageCallback_;

    // 原生 Vulkan 对象（一律 vulkan 前缀）
    VkInstance vulkanInstance_ = VK_NULL_HANDLE;
    VkPhysicalDevice vulkanPhysicalDevice_ = VK_NULL_HANDLE;
    VkDevice vulkanDevice_ = VK_NULL_HANDLE;
    uint32_t vulkanGraphicsFamily_ = 0;
    VkQueue vulkanGraphicsQueue_ = VK_NULL_HANDLE;
    uint32_t vulkanPresentFamily_ = 0;
    VkQueue vulkanPresentQueue_ = VK_NULL_HANDLE;
    VkSurfaceKHR vulkanSurface_ = VK_NULL_HANDLE;
    VkSwapchainKHR vulkanSwapchain_ = VK_NULL_HANDLE;
    VkSemaphore vulkanImageAvailableSem_ = VK_NULL_HANDLE;
    VkSemaphore vulkanRenderFinishedSem_ = VK_NULL_HANDLE;
    uint32_t vulkanImageIndex_ = 0;

    nvrhi::Format vulkanSwapFormat_ = nvrhi::Format::RGBA8_UNORM;
    bool vulkanSwapRB_ = false;

    // NVRHI 抽象层对象（一律 nvrhi 前缀）
    nvrhi::vulkan::DeviceHandle nvrhiDeviceHandle_;
    nvrhi::vulkan::IDevice* nvrhiDevice_ = nullptr;  // raw device（持有 semaphore 协调方法）
    std::vector<nvrhi::TextureHandle> rhiTargets_;
    std::vector<VkImage> nativeTargets_;

    // ---- M0.4 场景资源：glTF 模型 / 贴图 / pipeline 由共享 Scene 管理 ----
    Scene                                 scene_;
    Hud                                   hud_;
    nl::render::Sprite2DPass              sprite2d_;        // M-SP0：惰性 init（仅 enabled 帧）
    bool                                  sprite2dInited_ = false;
    RmlUiBackend                          rmlui_;   // M-UI0：--rmlui-demo 才初始化
    GpuTimer                              gpuTimer_;
    float                                 gpuLastMs_ = 0.0f;  // M6.2：最近一次 resolve 的整帧 GPU 时间
    nvrhi::TextureHandle                  depth_;
    std::vector<nvrhi::FramebufferHandle> framebuffers_;   // 每个 swapchain slot 一个

    // Vulkan loader 模块句柄（运行时加载，避免依赖 vulkan-1.lib 导入库）
    HMODULE vulkanModule_ = nullptr;
    // 从 loader 动态解析的 Vulkan 函数指针（本机无静态导出符号可链接）
    PFN_vkGetInstanceProcAddr getInstanceProcAddr_ = nullptr;
    PFN_vkCreateInstance      vkCreateInstance_ = nullptr;
    PFN_vkDestroyInstance     vkDestroyInstance_ = nullptr;
    PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices_ = nullptr;
    PFN_vkGetPhysicalDeviceProperties vkGetPhysicalDeviceProperties_ = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetPhysicalDeviceQueueFamilyProperties_ = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR vkGetPhysicalDeviceSurfaceSupportKHR_ = nullptr;
    PFN_vkCreateWin32SurfaceKHR vkCreateWin32SurfaceKHR_ = nullptr;
    PFN_vkCreateDevice        vkCreateDevice_ = nullptr;
    PFN_vkGetDeviceQueue      vkGetDeviceQueue_ = nullptr;
    // M8.0：设备扩展支持查询（RT 扩展按物理设备实际支持情况启用）。
    PFN_vkEnumerateDeviceExtensionProperties vkEnumerateDeviceExtensionProperties_ = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2 vkGetPhysicalDeviceFeatures2_ = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR vkGetPhysicalDeviceSurfaceCapabilitiesKHR_ = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR vkGetPhysicalDeviceSurfaceFormatsKHR_ = nullptr;
    PFN_vkCreateSwapchainKHR  vkCreateSwapchainKHR_ = nullptr;
    PFN_vkCreateSemaphore     vkCreateSemaphore_ = nullptr;
    PFN_vkDestroySemaphore    vkDestroySemaphore_ = nullptr;
    PFN_vkDestroySwapchainKHR vkDestroySwapchainKHR_ = nullptr;
    PFN_vkGetSwapchainImagesKHR vkGetSwapchainImagesKHR_ = nullptr;
    PFN_vkAcquireNextImageKHR vkAcquireNextImageKHR_ = nullptr;
    PFN_vkQueuePresentKHR     vkQueuePresentKHR_ = nullptr;
    PFN_vkDestroySurfaceKHR   vkDestroySurfaceKHR_ = nullptr;
    PFN_vkDestroyDevice       vkDestroyDevice_ = nullptr;
};

    void VkBackend::ensurePipeline(uint32_t index) {
        if (framebuffers_.size() != rhiTargets_.size())
            framebuffers_.assign(rhiTargets_.size(), nullptr);
        if (index < framebuffers_.size() && !framebuffers_[index] && depth_) {
            nvrhi::FramebufferDesc fbDesc;
            fbDesc.addColorAttachment(rhiTargets_[index]);
            fbDesc.setDepthAttachment(depth_);
            framebuffers_[index] = nvrhiDevice_->createFramebuffer(fbDesc);
        }
        // pipeline 绑定 framebuffer 格式（color + depth），建一次即可；resize 后由
        // scene_.invalidatePipelines() 触发重建。两套分别对应开/关背面剔除。
        // M-RD-RENDER（并链）：sceneMode+pulling 混合渲染时 ECS ready 后还要补建
        // visbuf 管线（pipelinesComplete 覆盖两层判据），与 DX12 对称。
        if ((!scene_.ready() || !scene_.pipelinesComplete()) && !framebuffers_.empty()
            && framebuffers_[0]) {
            std::string err;
            if (!scene_.ensurePipelines(nvrhiDevice_, framebuffers_[0]->getFramebufferInfo(), err))
                nl::core::log::deviceError("Vulkan", err);
        }
    }

} // namespace (anonymous)

std::unique_ptr<Backend> createBackend() {
    return std::make_unique<VkBackend>();
}

} // namespace nl::renderer::detail

#endif // NL_BACKEND_VULKAN
