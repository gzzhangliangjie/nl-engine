#pragma once

// renderer 内部接口：两个后端各实现一份，renderer.cpp 只认这个抽象。
#include "nl/renderer/renderer.hpp"
#include "nl/core/paths.hpp"  // 发版打包：meshlet 目录双层解析（B1 拍板 2026-11-15）

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace nl::renderer::detail {

// 读二进制文件到 out（用于加载 Slang 编译出的 SPIR-V / DXIL 字节码）。
// 失败返回 false（文件不存在 / 读不全），由调用方决定报错还是回退。
inline bool readFileBytes(const char* path, std::vector<uint8_t>& out) {
    std::FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    if (std::fseek(f, 0, SEEK_END) != 0) { std::fclose(f); return false; }
    const long sz = std::ftell(f);
    if (sz < 0) { std::fclose(f); return false; }
    std::fseek(f, 0, SEEK_SET);
    out.resize(static_cast<size_t>(sz));
    const size_t rd = sz ? std::fread(out.data(), 1, static_cast<size_t>(sz), f) : 0;
    std::fclose(f);
    return rd == static_cast<size_t>(sz);
}

class Backend {
public:
    virtual ~Backend() = default;

    // modelFile：assets/models/ 下的 .glb（clusterMode=false && cullMode=false）或
    // assets/meshlets/ 下的 .nmesh（clusterMode=true，M1.3；cullMode=true，M4.0 GPU
    // vertex pulling）；上层已做白名单校验。frustumCull（M4.1）仅 cull 模式消费：
    // true = 建 cull compute pass 并每帧剔除；false = 恒等可见列表（M4.0 行为）。
    // dagMode（M5.1）优先于 cullMode：多层 .lodN 驻留 + DAG 遍历 compute 选层。
    // hizMode（M6.0）优先于 dagMode：dag 遍历之上再加深度预通道 + min 金字塔。
    // sceneMode（M-E1b.0）为 true 时不初始化 Scene（其余 swapchain/depth/
    // framebuffer/present 照常）——场景资源由 loadEcsScene 建立后才可绘制。
    // visbufMode（M7.0）独立优先级最高：吃 .nmesh，但走 vis buffer 三段式
    // 光栅而不是 S4 的常规着色路径。
    // rtMode（M8.2）走 initDag 资产链拿 BLAS/TLAS，渲染只做 RayQuery compute + 呈现。
    // shadowMode（M9.0）走 initVisbuf(pulling) 资产链 + 共用 rtTarget_ 呈现。
    // probeMode（M10.0）走 initVisbuf(pulling) 资产链 + velocity prepass + cascade
    // 布点 compute + 探针点可视化。
    // clusterBlas（M13.0）= --cluster-blas：initDag 链上逐簇预建 BLAS（S13-PLAN
    // M13.0）；缺省关，仅 dag/hiz/rt 模式消费，其余模式零扰动。
    virtual bool init(void* nativeWindow, Extent extent, bool enableDebugLayer,
                      const char* modelFile, bool clusterMode, bool cullMode,
                      bool frustumCull, bool dagMode, bool skinMode, bool hizMode,
                     bool sceneMode, bool visbufMode, bool pullingMode, bool rtMode,
                     bool shadowMode, bool referenceMode, bool probeMode,
                     bool clusterBlas, bool waterEnable,
                     bool restirMode, bool probeAdaptiveMode,
                     // M-UI0：--rmlui-demo（缺省关 = 不建 context 不碰管线）。
                     bool rmluiMode,
                     std::string& outError) = 0;

    // M-ASG0：toon ramp LUT 路径（init 之前调用——Scene 只存字符串，
    // init/initSkin 建 t5 绑定面时一次性建纹理）。
    virtual void setToonRampFile(const char* path) = 0;

    // M-IBL0：--env HDR 环境光（create 之后调用——scene 已 init，此处直接
    // 解码 HDR + 跑 prefilter/LUT compute + 建背景通道；失败仅记日志降级直光）。
    virtual void setEnvFile(const char* path) = 0;

    // M-IBL0 诊断：--dump-env（scene 无 env 时 Scene::dumpEnvDebug 内部自检不炸）。
    virtual void dumpEnvDebug() {}

    // 效果对齐 P0-1：色调映射模式 + exposure（转发 scene_.setTonemap）。
    virtual void setTonemap(int mode, float exposure) = 0;
    // 效果对齐：环境背景显示开关（转发 scene_.setEnvBackgroundVisible）。
    virtual void setEnvBackgroundVisible(bool visible) = 0;
    // M-FT2：水体链运行时开关（转发 scene_.setWaterEnable）。
    virtual void setWaterEnable(bool on) = 0;
    // 效果对齐探针：显式覆盖环境旋转角度（转发 scene_.setEnvRotation）。
    virtual void setEnvRotation(float degrees) = 0;

    // 真拆多资产（2026-11-23）：init 之前调用——Scene 只存资产列表，
    // initCull/initVisbuf(pulling)/initDag 按列表并列注册（见 renderer.hpp
    // NaniteAssetDesc 注释）。nullptr/count=0 = 清空，回单资产老路径。
    virtual void setNaniteAssets(const NaniteAssetDesc* assets,
                                 std::uint32_t count) = 0;

    virtual void resize(Extent extent) = 0;

    // M2.3：切 LOD 层（仅 cluster 场景）。读 <stem>.lod<level>.nmesh 重建 VB/IB，
    // 成功后更新 info().triangleCount / lodLevel / lodMaxError；失败保持原层。
    virtual bool setLodLevel(int level, std::string& outError) = 0;

    // M3.2：dag-top 组原子下钻。group < 0 = 回到纯顶层（渲染最粗层全部簇）；
    // group >= 0 = 挖掉该组在顶层生成的父簇区间、换回组内子簇。越界 / 无血缘
    // / 层数不足返回 false 且保持原画面。
    virtual bool setDagCut(int group, std::string& outError) = 0;

    // M-E1b.0：ECS 场景加载（sceneMode=true 的 init 之后调用一次）。转发
    // scene_.initScene 建 shader/批次/实例与灯缓冲/绑定集；成功后更新
    // info().modelName / triangleCount / instanceCount / assetSphere。
    virtual bool loadEcsScene(const SceneObjectDesc* objects, std::uint32_t objectCount,
                              const SceneLightDesc* lights, std::uint32_t lightCount,
                              float ambient, const char* sceneName,
                              std::string& outError) = 0;

    // M-E1b.5 渲染用例：每帧刷新实例数据（世界矩阵/tint/材质）。拓扑与灯不动。
    virtual bool updateEcsObjects(const SceneObjectDesc* objects, std::uint32_t objectCount,
                                  std::string& outError) = 0;

    // M-E7（Q-E7-1 拍板 A）：灯缓冲按需更新（light.* cvar → 预览光照实时）。
    // 与 updateEcsObjects 同构：单 upload 列表 writeBuffer，不改管线/拓扑。
    virtual bool updateEcsLights(const SceneLightDesc* lights, std::uint32_t lightCount,
                                 float ambient, std::string& outError) = 0;

    // M-ASG1 §1：ECS 逐实例属性表上传（bits[7:0]=mode 覆盖 / bits[15:8]=光照组）。
    virtual bool setEcsObjectAttrs(const std::vector<std::uint32_t>& attrs, std::string& outError) = 0;
    // M-ASG1 §1：glTF 逐 prim 着色模式覆盖（下标 = prim 批次序，0 = 跟随全局）。
    virtual void setPrimShadingModes(const std::vector<std::uint32_t>& modes) = 0;

    // M-PT1：.nfx v1 加载端（viewer --nfx）。转发 scene_.loadParticlesNfx，
    // 成功后模拟走 nfx 参数面（fp.particles 仍由 viewer 控制）。
    virtual bool loadParticlesNfx(const char* path, std::string& outError) = 0;

    // M-TOOL1：编辑器粒子调参 RPC 三件套（转发 scene_.particles*）。get 返回
    // 状态+doc 一体 JSON（scene_.particlesStateJson：{active,name,alive,nfx}）。
    virtual bool particlesSetParamsJson(const char* jsonText, std::string& outError) = 0;
    virtual bool particlesGetStateJson(std::string& outJson, std::string& outError) = 0;
    virtual bool particlesSaveNfx(const char* path, std::string& outError) = 0;

    // M10.3：--compare <png> 参考图加载（转发 scene_.loadCompareImage）。
    virtual bool loadCompareImage(const char* path, std::string& outError) = 0;

    // M-RG1：--ktx2 <file> 参考图加载（转发 scene_.loadKtx2Image，GPU 原生 BC7）。
    virtual bool loadKtx2Image(const char* path, std::string& outError) = 0;

    // M-EFF1：shader 热重载（转发 scene_.hotReloadShader；fileStem = 字节码 stem）。
    virtual bool hotReloadShader(const char* fileStem, std::string& outError) = 0;
    // M-EFF1.2：png/ktx2 纹理热重载（转发 scene_.hotReloadTexture）。
    virtual bool hotReloadTexture(const char* path, std::string& outError) = 0;

    // 一帧：clear → 模型绘制（MVP / cull）→（可选）RmlUi 叠加（M-UI0，rml 非空
    // 且 enabled 时生效）→（可选）ImGui HUD 叠加 →（可选）回读 GPU 像素写 PNG →
    // present。hud 为空时不碰 ImGui，rml 为空/未启用时不碰 RmlUi（历史基线不变）。
    // M-SP0：sprite2d 为新增尾参（在 outError 之前）。nullptr / !enabled =
    // 2D pass 不参与本帧，历史路径一像素不动。
    virtual bool renderFrame(ClearColor color, const FrameParams& frame,
                             const char* screenshotPath, HudFrame* hud, RmlUiFrame* rml,
                             Sprite2DFrame* sprite2d,
                             std::string& outError) = 0;

    // M-UI0：UiSink 落点转发（backend 未启用时恒失败码——rmlLoadDocument 回 0，
    // 其余回 false）。两后端实现 = 委派给共享的 rmlui_ 成员（与 hud_ 同构）。
    virtual int  rmlLoadDocument(const char* path) = 0;
    virtual bool rmlCloseDocument(int handle) = 0;
    virtual bool rmlShowDocument(int handle, bool show) = 0;
    virtual bool rmlLoadFontFace(const char* path) = 0;   // G7：额外字体注册
    virtual bool rmlElementSetText(int handle, const char* elId, const char* text) = 0;
    virtual bool rmlElementGetText(int handle, const char* elId, const char** outText) = 0;
    // M-SP1-d：sprite atlas 共享进 RmlUi（key 段常量见 renderer.hpp）+ atlas 纹理取用。
    virtual bool rmlRegisterExternalTexture(std::uintptr_t key, nvrhi::ITexture* tex) = 0;
    virtual nvrhi::ITexture* spriteAtlasTexture(std::uint32_t textureId) = 0;

    // 调试层消息转日志；返回新增设备错误数
    virtual int  drainMessages() = 0;

    virtual const DeviceInfo& info() const = 0;
    virtual Extent extent() const = 0;
};

// backend_dx12.cpp / backend_vulkan.cpp 各自按编译期宏提供唯一实现。
std::unique_ptr<Backend> createBackend();

// pixels 是 RGBA8，rowPitch 是每行字节数（可能大于 width*4）。
bool writePngRGBA8(const char* path, const void* pixels,
                   std::uint32_t width, std::uint32_t height,
                   std::uint32_t rowPitch);

// ---- M2.3：分层 .nmesh 命名与探测（两个后端共用一份，避免各写一套路径规则）----
// nanite-tools lod <base>.nmesh -o <dir>/<stem> 产出 <stem>.lod0.nmesh .. <stem>.lodN.nmesh。
inline std::string meshletStem(const char* nmeshFile) {
    std::string s(nmeshFile ? nmeshFile : "");
    const std::string ext = ".nmesh";
    if (s.size() >= ext.size() && s.compare(s.size() - ext.size(), ext.size(), ext) == 0)
        s.resize(s.size() - ext.size());
    return s;
}

inline std::string lodMeshFileName(const std::string& stem, int level) {
    return stem + ".lod" + std::to_string(level) + ".nmesh";
}

// 从 0 起连续探测，遇到第一个缺失就停（层号不连续视为损坏，宁可少报也不跳号）。
// 上限 64 只是防目录里有病态的大量文件。
inline int probeLodLevelCount(const std::string& stem) {
    if (stem.empty()) return 0;
    int count = 0;
    while (count < 64) {
        std::error_code ec;
        const auto path = std::filesystem::path(nl::core::paths::meshletDir()) / lodMeshFileName(stem, count);
        if (!std::filesystem::is_regular_file(path, ec) || ec) break;
        ++count;
    }
    return count;
}

} // namespace nl::renderer::detail
