#include "scene.hpp"
#include "backend.hpp"       // readFileBytes（两后端共用的字节码读取）
#include "nl/math/math.hpp" // M8.2：inverseMat4（viewProj 求逆做射线生成）

#include "nl/core/log.hpp"
#include "nl/core/paths.hpp"  // 发版打包：路径双层解析（B1 拍板 2026-11-15）
#include "nl/core/mesh_io.hpp"     // M1.0：glTF 解析抽到 core，与 nanite-tools 共用
#include "nl/core/meshlet_io.hpp"  // M1.3：cluster 场景吃 .nmesh 资产
#include "nl/core/ktx2.hpp"        // M-RG1：KTX2 只读解析（原生 BC7 上传）
#include "nl/core/env_hdr.hpp"     // M-IBL0：Radiance RGBE 解码（IBL 环境入口格式）
#include "ltc_lut_data.hpp"        // M-LTC0：官方 Heitz 2016 LUT（tools/ltc_gen.py 生成）
#include "nl/scene/AssetName.hpp"  // M-SC7：白名单单源（本文件原为语义复制点）
#include "json.hpp"                // M-PT1：.nfx v1 解析（vendored nlohmann，与 core 同源）

// M-PT2：粒子贴图解码用 stb_image 声明头。实现（STB_IMAGE_IMPLEMENTATION）只在
// nl_core 的 mesh_io.cpp 展开（tinygltf 内嵌 v2.21；thirdparty/stb/stb_image.h 为
// 同版本声明副本）——renderer 侧只引声明复用符号，禁止重复展开（重复定义链接错）。
#ifdef _MSC_VER
#  pragma warning(push, 0)
#endif
#include <stb_image.h>
#ifdef _MSC_VER
#  pragma warning(pop)
#endif

#include <cmath>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>   // M-EFF1: std::addressof（RefCountPtr operator& 被劫持）
#include <sstream>
#include <fstream>
#include <vector>

namespace nl::renderer::detail {

// M1.3：与 model.slang triIdColor 完全相同的 pcg 整数 hash——簇色在 CPU 端算好
// 烘进顶点，两后端字节一致，不引入任何新 GPU 资源类型。
static void clusterColor(std::uint32_t id, float out[3]) {
    std::uint32_t h = id * 747796405u + 2891336453u;
    h = ((h >> ((h >> 28u) + 4u)) ^ h) * 277803737u;
    h = (h >> 22u) ^ h;
    out[0] = static_cast<float>(h & 255u) / 255.0f;
    out[1] = static_cast<float>((h >> 8u) & 255u) / 255.0f;
    out[2] = static_cast<float>((h >> 16u) & 255u) / 255.0f;
}

// ---- M-SC-MIP（缓解包①）：CPU mipmap 链。ECS 场景贴图此前单 mip（TextureDesc
// 缺省 mipLevels=1），城市资产 NPOT 大贴图缩小采样无 lod 可退 → 满屏麻点（无
// mipmap 的 aliasing）。GPU 降采样要 pass+barrier 编排；CPU box 滤波 init 期一次
// 预烤：sRGB 语义贴图（baseColor/emissive，shader 内 srgbToLinear）在线性空间
// 平均后重编码（gamma 正确滤波），线性贴图（MR/normal/occl）直接均值。采样器
// 同包升各向异性（min/mag/mip 全线性是 aniso 的 NVRHI 前提，setAllFilters 已满足）。
static std::uint32_t mipChainCount(std::uint32_t w, std::uint32_t h) {
    std::uint32_t n = 1;
    while (w > 1u || h > 1u) {
        w = (w > 1u) ? (w >> 1) : 1u;
        h = (h > 1u) ? (h >> 1) : 1u;
        ++n;
    }
    return n;
}

// 单级 box 降采样：2×2 均值，边缘 clamp（NPOT 末行/末列复用上一 texel）。
static void downsampleMipRGBA8(const std::uint8_t* src, std::uint32_t sw, std::uint32_t sh,
                               std::uint8_t* dst, bool srgb) {
    const std::uint32_t dw = (sw > 1u) ? (sw >> 1) : 1u;
    const std::uint32_t dh = (sh > 1u) ? (sh >> 1) : 1u;
    // sRGB↔线性查表（与 slang srgbToLinear / gamma 编码同式）：decode 256 项输入查，
    // encode 4097 项线性 bin 查（pow 换查表，2K² 贴图整链毫秒级）。
    static float kDecode[256];
    static std::uint8_t kEncode[4097];
    static const bool kTablesInit = [] {
        for (int i = 0; i < 256; ++i) {
            const float c = static_cast<float>(i) / 255.0f;
            kDecode[i] = (c <= 0.04045f) ? c / 12.92f
                                         : std::pow((c + 0.055f) / 1.055f, 2.4f);
        }
        for (int i = 0; i <= 4096; ++i) {
            const float c = static_cast<float>(i) / 4096.0f;
            const float s = (c <= 0.0031308f) ? c * 12.92f
                        : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
            kEncode[i] = static_cast<std::uint8_t>(std::lround(
                std::min(1.0f, std::max(0.0f, s)) * 255.0f));
        }
        return true;
    }();
    (void)kTablesInit;
    for (std::uint32_t y = 0; y < dh; ++y) {
        const std::uint32_t y0 = std::min(y * 2u, sh - 1u);
        const std::uint32_t y1 = std::min(y * 2u + 1u, sh - 1u);
        for (std::uint32_t x = 0; x < dw; ++x) {
            const std::uint32_t x0 = std::min(x * 2u, sw - 1u);
            const std::uint32_t x1 = std::min(x * 2u + 1u, sw - 1u);
            const std::uint8_t* p[4] = {
                src + (y0 * sw + x0) * 4u, src + (y0 * sw + x1) * 4u,
                src + (y1 * sw + x0) * 4u, src + (y1 * sw + x1) * 4u };
            std::uint8_t* o = dst + (y * dw + x) * 4u;
            if (srgb) {
                for (int c = 0; c < 3; ++c) {
                    const float avg = 0.25f * (kDecode[p[0][c]] + kDecode[p[1][c]] +
                                               kDecode[p[2][c]] + kDecode[p[3][c]]);
                    o[c] = kEncode[static_cast<int>(avg * 4096.0f + 0.5f)];
                }
            } else {
                for (int c = 0; c < 3; ++c)
                    o[c] = static_cast<std::uint8_t>(
                        (p[0][c] + p[1][c] + p[2][c] + p[3][c] + 2u) >> 2);
            }
            o[3] = static_cast<std::uint8_t>(
                (p[0][3] + p[1][3] + p[2][3] + p[3][3] + 2u) >> 2);
        }
    }
}

// 整条链：mip0 = 原数据原样，逐级 downsampleMipRGBA8 到 1×1。
static std::vector<std::vector<std::uint8_t>> buildMipChainRGBA8(
        const std::uint8_t* mip0, std::uint32_t w, std::uint32_t h, bool srgb) {
    std::vector<std::vector<std::uint8_t>> mips;
    mips.emplace_back(mip0, mip0 + static_cast<std::size_t>(w) * h * 4u);
    std::uint32_t cw = w, ch = h;
    while (cw > 1u || ch > 1u) {
        const std::uint32_t nw = (cw > 1u) ? (cw >> 1) : 1u;
        const std::uint32_t nh = (ch > 1u) ? (ch >> 1) : 1u;
        std::vector<std::uint8_t> next(static_cast<std::size_t>(nw) * nh * 4u);
        downsampleMipRGBA8(mips.back().data(), cw, ch, next.data(), srgb);
        mips.push_back(std::move(next));
        cw = nw;
        ch = nh;
    }
    return mips;
}
// mipChainCount(w,h) 复用 M-SC-MIP 包既有定义（55 行，级数与上面烤链一致）。

// M-ASG0：toon ramp LUT 纹理（懒建，init/initSkin 共用）。--toon-ramp 给文件
// 则整张加载（N×RGBA8 raw，N∈[1,4096]），否则用旧三段 ramp 复刻当缺省内容
//（旗标关时 shader 不采样，内容只为绑定面合法性存在）。整数 Load 采样路径，
// 无采样器状态 → 双后端逐位一致（§2.8 精神）。
bool Scene::ensureToonRampTexture(nvrhi::IDevice* device, std::string& outError)
{
    if (toonRampTex_) return true;
    std::vector<std::uint8_t> px;
    std::uint32_t w = 256;
    if (!toonRampFile_.empty()) {
        std::vector<std::uint8_t> data;
        if (!readFileBytes(toonRampFile_.c_str(), data) ||
            data.size() < 4 || (data.size() % 4) != 0 || data.size() / 4 > 4096u) {
            outError = "invalid toon ramp file '" + toonRampFile_ +
                       "' (expect raw N x RGBA8, 1..4096 entries)";
            return false;
        }
        px = std::move(data);
        w = static_cast<std::uint32_t>(px.size() / 4);
    } else {
        px.resize(256u * 4u);
        for (std::uint32_t i = 0; i < 256u; ++i) {
            const float x = static_cast<float>(i) / 255.0f;
            const float v = (x < 0.5f) ? 0.35f : ((x < 0.85f) ? 0.70f : 1.0f);
            const std::uint8_t b = static_cast<std::uint8_t>(v * 255.0f + 0.5f);
            px[i * 4 + 0] = b;
            px[i * 4 + 1] = b;
            px[i * 4 + 2] = b;
            px[i * 4 + 3] = 255;
        }
    }
    nvrhi::TextureDesc rd;
    rd.width = w;
    rd.height = 1;
    rd.format = nvrhi::Format::RGBA8_UNORM;
    rd.initialState = nvrhi::ResourceStates::ShaderResource;
    rd.keepInitialState = true;
    rd.debugName = "ToonRampLUT";
    toonRampTex_ = device->createTexture(rd);
    if (!toonRampTex_) { outError = "createTexture failed for toon ramp LUT"; return false; }
    nvrhi::CommandListHandle up = device->createCommandList();
    up->open();
    up->writeTexture(toonRampTex_, 0, 0, px.data(), px.size());
    up->close();
    device->executeCommandList(up);
    toonRampWidth_ = w;
    return true;
}

// ---- M-IBL0+效果对齐：官方 PMREM 全链参数（2026-11-28，gtsr-ref 实锤）----
// ibl_sampler.js：textureSize=256, ggxSampleCount=1024, lambertianSampleCount=
// 2048, lutResolution=1024, LUT u_sampleCount=512, mipCount=5（采样 lod=rough·4）。
namespace {
constexpr std::uint32_t kEnvEqW = 2048, kEnvEqH = 1024;   // equirect 内部分辨率
constexpr std::uint32_t kEnvLutSize = 1024;               // BRDF LUT 边长（官方 lutResolution）
constexpr std::uint32_t kBabylonLutSize = 256;            // Babylon correlatedMSBRDF 内嵌 PNG 边长
constexpr std::uint32_t kIblPrefilterSamples = 1024;      // 官方 ggxSampleCount
constexpr std::uint32_t kIblLambertSamples = 2048;        // 官方 lambertianSampleCount
constexpr std::uint32_t kIblLutSamples = 512;             // 官方 LUT u_sampleCount=512
} // namespace

// REF-T10：env 链就绪 / transmissionBg_ 懒建后重建 model 绑定集。init 期
// IBL 组与透射背景均为 null，先绑 dummy/thread-local 占位让 NVRHI 通过；
// 这里凭 batch.srv* 换真句柄（M-IBL0 640 行段抽成函数，新增 t10 调用点共用）。
void Scene::rebuildModelBindingSets(nvrhi::IDevice* device) {
    if (modelBatches_.empty()) return;
    nvrhi::ITexture* t10 = transmissionBg_ ? transmissionBg_.Get() : transmissionDummy_.Get();
    for (ModelPrimBatch& b : modelBatches_) {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, b.srvBc))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(1, b.srvMr))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(2, b.srvNormal))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(3, b.srvOccl))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(4, b.srvEmissive))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(5, toonRampTex_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(6, envGgxAtlas_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(7, brdfLut_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(12, babylonBrdfLut_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(8, envLambertAtlas_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(9, b.srvCc))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(10, t10))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(11,
              envCharlieAtlas_ ? envCharlieAtlas_.Get() : transmissionDummy_.Get()))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(13, envGgxCube_))
          .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_))
          .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_))
          .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, b.lightConstants));
        nvrhi::BindingSetHandle ns = device->createBindingSet(sd, bindingLayout_);
        if (ns) b.set = ns;
    }
    bindingSet_ = modelBatches_[0].set;   // 930 惯例：fields 指向 prim 0
}

bool Scene::ensureEnvResources(nvrhi::IDevice* device, std::string& outError) {
    if (envReady_) return true;

    nvrhi::TextureDesc d;
    d.width = kEnvEqW; d.height = kEnvEqH;
    d.format = nvrhi::Format::RGBA16_FLOAT;
    d.initialState = nvrhi::ResourceStates::ShaderResource;
    d.keepInitialState = true;
    d.isUAV = true;   // prefilter/LUT 走 compute UAV 写（DX12 校验强制，VK 宽松）
    d.debugName = "EnvEquirect";
    envEquirect_ = device->createTexture(d);
    if (!envEquirect_) { outError = "createTexture failed for env equirect"; return false; }

    d.width = kCubeAtlasW; d.height = kCubeAtlasH;
    d.mipLevels = kCubeAtlasMips;
    d.debugName = "EnvCubeAtlas";
    envCubeAtlas_ = device->createTexture(d);
    if (!envCubeAtlas_) { outError = "createTexture failed for env cube atlas"; return false; }

    d.debugName = "EnvGgxAtlas";
    envGgxAtlas_ = device->createTexture(d);
    if (!envGgxAtlas_) { outError = "createTexture failed for env ggx atlas"; return false; }

    // 原生 .env 真 cube（2026-11-29）：family 2 硬件采样替代 atlas 模拟——
    // 官方 WebGL 是 samplerCube 无缝跨面采样，3×2 atlas 面边界渗色无法复现。
    {
        nvrhi::TextureDesc c = d;
        c.width = kCubeAtlasFace; c.height = kCubeAtlasFace;     // 256² 面（= .env 原生面）
        c.dimension = nvrhi::TextureDimension::TextureCube;
        c.arraySize = 6;   // NVRHI 校验：cube 必须 6
        c.mipLevels = 9;   // 256² 面全 mip 链 = log2(256)+1（继承 atlas 的 10 会超限建失败）
        c.isUAV = false;   // 只走 writeTexture 直传
        c.debugName = "EnvGgxCube";
        envGgxCube_ = device->createTexture(c);
        if (!envGgxCube_) { outError = "createTexture failed for env ggx cube"; return false; }
    }

    d.mipLevels = kCubeAtlasMips;   // P0-3：Charlie sheen PMREM（同 GGX atlas 结构）
    d.debugName = "EnvCharlieAtlas";
    envCharlieAtlas_ = device->createTexture(d);
    if (!envCharlieAtlas_) { outError = "createTexture failed for env charlie atlas"; return false; }

    d.mipLevels = 1;
    d.debugName = "EnvLambertAtlas";
    envLambertAtlas_ = device->createTexture(d);
    if (!envLambertAtlas_) { outError = "createTexture failed for env lambert atlas"; return false; }

    d.width = kEnvLutSize; d.height = kEnvLutSize;
    d.mipLevels = 1;
    // 2026-11-27 诊断：RG16F→RG32F——16F 写入把 NaN canonical 成 0x7FFF，掩盖
    // NaN/inf 真实 payload；32F 保留原始位模式供 dump 位分析定位 NaN 产生路径。
    // P0-3：RG32F→RGBA32F（.rg=GGX LUT .b=Charlie LUT，官方双 LUT 合表）。
    d.format = nvrhi::Format::RGBA32_FLOAT;
    d.debugName = "IblBrdfLut";
    brdfLut_ = device->createTexture(d);
    if (!brdfLut_) { outError = "createTexture failed for ibl brdf lut"; return false; }

    // Babylon 官方 correlatedMSBRDF LUT（t12，babylon 家族）：256² RGBA32F，
    // 内容 = 官方内嵌 base64 PNG 逐字节解码（fromRGBD=rgb/a 预展开），
    // 资产 assets/brdf/babylon_ms_brdf.f32（工具生成，见 2026-11-29 日志）。
    {
        d.width = kBabylonLutSize; d.height = kBabylonLutSize;
        d.mipLevels = 1;
        d.debugName = "BabylonBrdfLut";
        babylonBrdfLut_ = device->createTexture(d);
        if (!babylonBrdfLut_) { outError = "createTexture failed for babylon brdf lut"; return false; }
    }

    // bake 链 CB（2026-11-28 重做）：每 dispatch 一个独立 volatile 16B CB——
    // 旧设计 18 次 writeBuffer 共享 1 个 volatile CB，dispatch 读到别的级参数
    // （编码探针实测 face/fl/sx/sy 全乱 + guard 拦截大半线程）→ box 链毁 →
    // IBL irradiance 爆 11× 的总根因。改 per-dispatch CB 后每 CB 只写一次、
    // 版本一一对应，错位源消除。参数在 bake command list 开头一次性写入。
    {
        bool bakeCbOk = true;
        for (auto& c : bakeCb_) {
            nvrhi::BufferDesc cb;
            cb.isConstantBuffer = true;
            cb.isVolatile = true;
            cb.maxVersions = 2;
            cb.byteSize = 16;
            c = device->createBuffer(cb);
            bakeCbOk = bakeCbOk && (c != nullptr);
        }
        if (!bakeCbOk) { outError = "createBuffer failed for bake CB array"; return false; }
    }
    nvrhi::BufferDesc cb;
    cb.isConstantBuffer = true;
    cb.byteSize = 16;
    cb.debugName = "IblLutCB";
    // 2026-11-27 哨兵桩⑤实锤（dump-env 32F 位流）：非 volatile 版 CB 数据没进
    // dispatch——g_lutSize 读到垃圾 → 哨兵分支恒真写满全图；16F 时代「volatile
    // 版 CB 数据没进（nSamples=0）」是误诊（真凶 = integrateBrdf D·V·F 发散
    // inf×0→NaN，CB 被冤枉）。prefilter 的 volatile CB 数据链一直健康 → 回归
    // 同款 volatile 口径（isVolatile=true + maxVersions 16 + 免状态跟踪）。
    // 2026-11-28：重构 per-dispatch bakeCb_ 数组后 cb 是全新 desc，maxVersions
    // 不再从旧 prefilter CB（16）继承——volatile 必须 >0，否则 createBuffer 拒收。
    cb.isVolatile = true;
    cb.maxVersions = 16;
    lutCb_ = device->createBuffer(cb);
    if (!lutCb_) { outError = "createBuffer failed for IblLutCB"; return false; }
    cb.isVolatile = true;   // 背景恢复 volatile（帧循环每帧 writeBuffer 口径）——
                            // 注意 cb 参数块复用，上一行必须恢复
    cb.byteSize = 96;
    cb.debugName = "EnvBgCB";
    envBgCb_ = device->createBuffer(cb);
    if (!envBgCb_) { outError = "createBuffer failed for EnvBgCB"; return false; }

    // 零内容占位上传（绑定面合法性；旗标关时零采样零影响）。writeTexture 是
    // 整 mip 语义（读 rowPitch×height 字节），必须给全尺寸缓冲防越界读。
    // 免状态跟踪（initModel 贴图上传同款——NVRHI upload manager 自带 barrier）。
    nvrhi::CommandListHandle up = device->createCommandList();
    up->open();
    {
        std::vector<std::uint16_t> zero(static_cast<size_t>(kEnvEqW) * kEnvEqH * 4, 0);
        up->writeTexture(envEquirect_, 0, 0, zero.data(),
                         static_cast<size_t>(kEnvEqW) * 8u);
        // LUT 占位 = float(1,1,1,1)：RGBA32F 每像素 16B（rowPitch = W×16）。
        // 2026-11-28 实锤修复：RG32F 时代的 rowPitch=W×8 + 缓冲区减半残留——
        // P0-3 扩到 RGBA32F 后这两处没跟着 ×2，占位每行只灌半行 + 半缓冲越界
        // 读。若 bake 链中途失效，LUT 留垃圾（负值/Garbage）→ FssEss 负 →
        // fSpec/fCc/fSheen 全钳 0、fDiff 假色（负 R 钳 0）——整链静默毁。
        // off 态若被数学触碰也是中性值。
        std::vector<std::uint32_t> lut(static_cast<size_t>(kEnvLutSize) * kEnvLutSize * 4,
                                       0x3f800000u);
        // sheen E LUT（2026-11-29 绒布发粉根因修复）：官方 albedoSheenScalingLUT
        // （glTF-Sample-Renderer pbr.frag:390 + material_info.glsl:454，采样
        // lut_sheen_E.png 的 R 通道）。灌进 brdfLut_.a——GGX(.rg)/Charlie(.b)
        // 两条写出保留 prev.a（env.slang），bake 链零额外 dispatch。
        // 口径与官方一致：R8 UNORM 原值采样（byte/255，无 sRGB 转换）、
        // 1024²= kEnvLutSize 逐像素直灌（PNG 首行 = v=0，与 GL R8 上传同向）。
        // 文件缺失/尺寸不符 → .a 保持 1.0（= 官方 sheenColor=0 的退化，不炸链）。
        {
            std::vector<std::uint8_t> sheenE;
            // 与 shaderDir 同款 exeDir 相对探测（../../assets/...）
            const std::string lutPath = nl::core::paths::exeDir() +
                "/../../assets/thirdparty/gltf-sample-renderer/lut_sheen_E.u8";
            if (readFileBytes(lutPath.c_str(), sheenE) &&
                sheenE.size() == static_cast<size_t>(kEnvLutSize) * kEnvLutSize) {
                for (size_t i = 0; i < sheenE.size(); ++i) {
                    const float e = static_cast<float>(sheenE[i]) / 255.0f;
                    std::uint32_t bits;
                    std::memcpy(&bits, &e, 4);
                    lut[i * 4 + 3] = bits;
                }
                nl::core::log::infoCh("scene", "sheen E LUT loaded: ", lutPath);
            } else {
                nl::core::log::infoCh("scene", "sheen E LUT missing -> .a=1.0 (no sheen albedo scaling): ", lutPath);
            }
        }
        up->writeTexture(brdfLut_, 0, 0, lut.data(),
                         static_cast<size_t>(kEnvLutSize) * 16u);

        // Babylon 官方 correlatedMSBRDF LUT 上传（t12）：预解码 f32 资产直灌。
        // 文件缺失/尺寸不符 → 保持占位 0（babylon 家族镜面会暗，日志提示不炸链）。
        {
            std::vector<std::uint8_t> blut;
            const std::string blutPath = nl::core::paths::exeDir() +
                "/../../assets/brdf/babylon_ms_brdf.f32";
            if (readFileBytes(blutPath.c_str(), blut) &&
                blut.size() == static_cast<size_t>(kBabylonLutSize) * kBabylonLutSize * 16u) {
                up->writeTexture(babylonBrdfLut_, 0, 0, blut.data(),
                                 static_cast<size_t>(kBabylonLutSize) * 16u);
                nl::core::log::infoCh("scene", "babylon MS BRDF LUT loaded: ", blutPath);
            } else {
                nl::core::log::infoCh("scene", "babylon MS BRDF LUT missing -> zero fill: ", blutPath);
            }
        }
    }
    // prefilter 全 mip 不占位上传（未初始化内容：旗标关 = 分支不进零采样；
    // initEnvironment 会对全部 6 级 dispatch 覆写）。
    up->close();
    device->executeCommandList(up);

    envReady_ = true;
    return true;
}

bool Scene::initEnvironment(nvrhi::IDevice* device, const char* hdrFile,
                            std::string& outError) {
    if (!envReady_ && !ensureEnvResources(device, outError)) return false;
    if (envOn_) return true;   // 幂等：重复调只刷内容，不重建链

    // ---- 1. HDR 解码 → 2:1 下采样 → half RGBA ----
    nl::core::EnvHDR hdr;
    std::string hdrErr;
    if (!nl::core::decodeHdrRGBE(hdrFile, hdr, hdrErr)) {
        outError = std::string("env: ") + hdrErr;
        return false;
    }
    // IBL 链参数化（2026-11-29 Babylon 对齐拍板）：家族/lodGenScale/级数全部
    // 跟资产走（HDR 头 #?NL-IBL 行，env_hdr.cpp 解析）。无该行的既有资产 =
    // glTF 官方链，逐字节保形。
    envIblBabylon_ = hdr.iblBabylon;
    envIblLodGenScale_ = hdr.iblLodGenScale;
    envIblMipCount_ = hdr.iblMipCount;
    // C3（2026-11-30 拍板）：Babylon / glTF 两家族统一走官方 IBL 1:1 合成，
    // 不再有 legacy 分支，也不再由 tonemap 模式切换合成路径。

    // ---- 1b. Babylon 家族原生 .env 直传（2026-11-29「抄整条数据链路」拍板）----
    //   Babylon 运行时根本不重烘 env：直接采样 .env 文件自带的 9 级预过滤
    //   mip 链（离线卷积 + RGBD 编码 + lodGenerationScale）。此前我们把同一
    //   数据重写 panorama 再用 glTF-Sample-Renderer 的积分重烘——公式抄了、
    //   数据链路没抄，是白车顶的根。现在：同 basename .env（studio.env 原件）
    //   存在 → 解码 54 块 PNG（9 mip × 6 face，RGBA8 RGBD）→ 按引擎 atlas
    //   3×2 面排布直传 envGgxAtlas_（byte/255 无损入 16F），shader 端
    //   fromRGBD 解码 + Babylon 原版 lod。面序对拍（pancheck/bgcheck 实测）：
    //   .env face 块 = OpenGL 面序（+X,-X,+Y,-Y,+Z,-Z），与 dirToCubeAtlasUv
    //   逐面核对只差 +Y/-Y 两面 V 翻转（首行 tc 约定相反），其余恒等。
    envIblNative_ = false;
    std::vector<std::vector<std::uint16_t>> envNativeMips;   // 每 mip 一份 atlas RGBA16F
    std::vector<std::array<std::vector<std::uint16_t>, 6>> envNativeCubeMips; // 每 mip×6 面（真 cube 直传）
    if (envIblBabylon_) {
        std::string envNativePath(hdrFile);
        const auto dot = envNativePath.rfind('.');
        if (dot != std::string::npos) envNativePath = envNativePath.substr(0, dot) + ".env";
        std::vector<std::uint8_t> raw;
        if (readFileBytes(envNativePath.c_str(), raw) && raw.size() > 64 &&
            raw[0] == 0x86 && raw[1] == 0x16 && raw[2] == 0x87 && raw[3] == 0x96) {
            // JSON 头：magic 8B 后 raw_decode（引擎无 JSON 库，只抠三个字段）
            const char* js = reinterpret_cast<const char*>(raw.data()) + 8;
            const char* jsEnd = reinterpret_cast<const char*>(raw.data()) + raw.size();
            const auto findNum = [&](const char* key, size_t from, size_t& out) -> bool {
                const auto it = std::search(js + from, jsEnd, key, key + std::strlen(key));
                if (it == jsEnd) return false;
                out = static_cast<size_t>(it - js) + std::strlen(key);
                return true;
            };
            const char* mmKey = "\"mipmaps\"";
            const auto mmIt = std::search(js, jsEnd, mmKey, mmKey + 9);
            if (mmIt != jsEnd) {
                const size_t mmOff = static_cast<size_t>(mmIt - js);
                // 顺扫 54 组 "position":N "length":N（块内相邻，顺序固定）
                std::vector<std::pair<size_t, size_t>> blocks;   // (pos,len)
                size_t cur = mmOff;
                bool ok = true;
                // 块内键序 = {"length":N,"position":N}（length 在前，实测）
                for (int b = 0; b < 54 && ok; ++b) {
                    size_t p1, p2;
                    ok = findNum("\"length\":", cur, p1) && findNum("\"position\":", p1, p2);
                    if (!ok) break;
                    const long long lenV = std::atoll(js + p1);
                    const long long posV = std::atoll(js + p2);
                    blocks.emplace_back(static_cast<size_t>(posV), static_cast<size_t>(lenV));
                    cur = p2;
                }
                // lodGenerationScale（烘焙 CB 与 shader lod 都用它）
                size_t lgOff;
                double lodGen = 0.8;
                if (findNum("\"lodGenerationScale\":", 0, lgOff))
                    lodGen = std::atof(js + lgOff);
                size_t wOff;
                int faceDim0 = 256;
                if (findNum("\"width\":", 0, wOff))
                    faceDim0 = std::atoi(js + wOff);
                // irradiance 单项式系数（diffuse IBL 权威来源；9 键 × [r,g,b]）。
                // 键序无保证，逐键独立搜；"x":[ 的误配（"zx":[ 等）用回溯哨兵规避
                // ——从 irradiance 对象起点向后搜，命中的 "x":[ 前一位必须是 { 或 ,。
                {
                    const char* irrKey = "\"irradiance\":";
                    const auto irrIt = std::search(js, jsEnd, irrKey, irrKey + 13);
                    if (irrIt != jsEnd) {
                        const char* scan = irrIt + 13;
                        envShValid_ = true;
                        static const char* kShKeys[9] = {
                            "x", "y", "z", "xx", "yy", "zz", "yz", "zx", "xy"};
                        for (int k = 0; k < 9 && envShValid_; ++k) {
                            char pat[16];
                            std::snprintf(pat, sizeof(pat), "\"%s\":[", kShKeys[k]);
                            const char* found = nullptr;
                            for (const char* s = scan; s < jsEnd; ++s) {
                                s = std::search(s, jsEnd, pat, pat + std::strlen(pat));
                                if (s == jsEnd) break;
                                // 前一位须为 '{' 或 ','（完整键名边界）
                                if (s > js && (*(s - 1) == '{' || *(s - 1) == ',')) {
                                    found = s;
                                    break;
                                }
                            }
                            if (!found) { envShValid_ = false; break; }
                            const char* np = found + std::strlen(pat);
                            for (int c = 0; c < 3; ++c) {
                                envShPoly_[k][c] = static_cast<float>(std::atof(np));
                                while (np < jsEnd && *np != ',' && *np != ']') ++np;
                                if (np < jsEnd && *np == ',') ++np;
                            }
                            scan = found + 2;   // 越过本键继续
                        }
                    }
                }
                if (ok && blocks.size() == 54) {
                    const int mips = envIblMipCount_;
                    // JSON 段长度：找顶层 '}' 收尾（.env 格式 = 8B magic + JSON + 二进制块区）
                    size_t jsonEnd = 8;
                    int depth = 0;
                    bool inStr = false;
                    for (size_t i = 8; i < raw.size(); ++i) {
                        const char c = static_cast<char>(raw[i]);
                        if (inStr) { if (c == '"') inStr = false; continue; }
                        if (c == '"') inStr = true;
                        else if (c == '{') ++depth;
                        else if (c == '}') { if (--depth == 0) { jsonEnd = i + 1; break; } }
                    }
                    envNativeMips.resize(static_cast<size_t>(mips));
                    envNativeCubeMips.resize(static_cast<size_t>(mips));
                    int decoded = 0;
                    for (int m = 0; m < mips && ok; ++m) {
                        const std::uint32_t face = static_cast<std::uint32_t>(faceDim0 >> m);
                        const std::uint32_t aw = kCubeAtlasW >> m, ah = kCubeAtlasH >> m;
                        auto& dst = envNativeMips[static_cast<size_t>(m)];
                        dst.assign(static_cast<size_t>(aw) * ah * 4, 0);
                        for (int fi = 0; fi < 6; ++fi) {
                            // 照抄 Babylon .env 加载链（9.38 environmentTextureTools 原文）：
                            //   GPU 路径（Chrome WebGL2 = harness 实际）：invertY=false 只
                            //   作用于 tempTexture；rgbdDecode 后处理渲进 cube RTT 时
                            //   scale.y=1 → 每个面 row0 = PNG 底行。
                            //   CPU 路径：invertY=true → _unpackFlipY(true) +
                            //   gl.texImage2D(cube face) → 面 row0 = PNG 底行。
                            // 两条路径净效果一致（逐面 V 翻转），atlas 与 cube 同源同翻转。
                            const auto [bpos, blen] =
                                blocks[static_cast<size_t>(m) * 6 + fi];
                            const std::uint8_t* blk = raw.data() + jsonEnd + bpos;
                            const std::uint8_t* png = blk;
                            size_t pngLen = blen;
                            if (blen > 1 && (png[0] == 0x00 || png[0] == 0x82)) { ++png; --pngLen; }
                            int w = 0, h = 0, comp = 0;
                            stbi_uc* img = stbi_load_from_memory(png, static_cast<int>(pngLen),
                                                                 &w, &h, &comp, 4);
                            if (!img || w != static_cast<int>(face) || h != static_cast<int>(face)) {
                                if (img) stbi_image_free(img);
                                ok = false;
                                break;
                            }
                            const std::uint32_t cx = static_cast<std::uint32_t>(fi % 3) * face;
                            const std::uint32_t cy = static_cast<std::uint32_t>(fi / 3) * face;
                            auto& faceDst = envNativeCubeMips[static_cast<size_t>(m)][static_cast<size_t>(fi)];
                            faceDst.assign(static_cast<size_t>(face) * face * 4, 0);
                            for (std::uint32_t y = 0; y < face; ++y) {
                                // 逐面 V 翻转：官方两条上传路径净效果都是「PNG 底行 → t=0」
                                //（2026-11-30 源码重核）：CPU 路径 invertY=true →
                                // _unpackFlipY + gl.texImage2D(cube face) 翻转生效；
                                // GPU 路径（harness 实际）tempTexture 以 invertY=true 上传，
                                // 后处理 scale.y=1（Chrome 下 image 为 HTMLImageElement，
                                // needsInvertingBitmap&&instanceof ImageBitmap 为假），
                                // 渲染进 cube RTT 后同样 row0 = PNG 底行。GL/D3D cube 面
                                // sc/tc 表同式 → 两侧 row0 语义一致，故数据侧补这一翻转即可。
                                // 此前注释称"官方原样上传"与代码零翻转互相矛盾。
                                const stbi_uc* srcRow =
                                    img + (static_cast<size_t>(face - 1u - y) * face) * 4;
                                for (std::uint32_t x = 0; x < face; ++x) {
                                    const std::uint32_t sx = x;
                                    const size_t di = (static_cast<size_t>(cy + y) * aw +
                                                       static_cast<size_t>(cx + x)) * 4;
                                    const size_t ci = (static_cast<size_t>(y) * face + x) * 4;
                                    // RGBD 直存：byte/255 入 16F（8bit 值 16F 精确无损）
                                    const stbi_uc* src = srcRow + static_cast<size_t>(sx) * 4;
                                    const std::uint16_t h0 = nl::core::floatToHalf(
                                        static_cast<float>(src[0]) / 255.0f);
                                    const std::uint16_t h1 = nl::core::floatToHalf(
                                        static_cast<float>(src[1]) / 255.0f);
                                    const std::uint16_t h2 = nl::core::floatToHalf(
                                        static_cast<float>(src[2]) / 255.0f);
                                    const std::uint16_t h3 = nl::core::floatToHalf(
                                        static_cast<float>(src[3]) / 255.0f);
                                    dst[di + 0] = h0; dst[di + 1] = h1;
                                    dst[di + 2] = h2; dst[di + 3] = h3;
                                    faceDst[ci + 0] = h0; faceDst[ci + 1] = h1;
                                    faceDst[ci + 2] = h2; faceDst[ci + 3] = h3;
                                }
                            }
                            stbi_image_free(img);
                            ++decoded;
                        }
                    }
                    if (ok && decoded == 54) {
                        envIblNative_ = true;
                        envIblLodGenScale_ = static_cast<float>(lodGen);
                        nl::core::log::infoCh("scene", "native .env loaded: ", envNativePath,
                                              " mips=", mips, " lodGen=", lodGen);
                    } else {
                        // C8（PARAM-DEBT D5 拍板）：显式 .env 解码失败不再静默回退自烘链——
                        // 回退会出一张"看起来合理"的图掩盖坏资产，直接拒跑（deviceError → 非零退出）。
                        outError = std::string("env: native .env decode failed (blocks=") +
                                   std::to_string(blocks.size()) + " decoded=" +
                                   std::to_string(decoded) + ")";
                        return false;
                    }
                } else {
                    outError = std::string("env: native .env header parse failed (blocks=") +
                               std::to_string(blocks.size()) + ")";
                    return false;
                }
            }
        }
    }

    if (hdr.width < 2 || hdr.height < 2) {
        outError = "env: HDR too small to downsample";
        return false;
    }
    std::vector<float> small;
    nl::core::downsampleRGB2x(hdr.rgb, hdr.width, hdr.height, small);
    const std::uint32_t w = hdr.width / 2, h = hdr.height / 2;
    if (w != kEnvEqW || h != kEnvEqH) {
        // 分辨率对不上内部分辨率：CPU 二次盒滤波硬收敛（简单最近邻抽点；
        // 4K 源经 2:1 = 2048×1024 正好命中，其它分辨率走兜底）。
        std::vector<float> fit(static_cast<size_t>(kEnvEqW) * kEnvEqH * 3, 0.0f);
        for (std::uint32_t y = 0; y < kEnvEqH; ++y) {
            const std::uint32_t sy = std::min(y * h / kEnvEqH, h - 1);
            for (std::uint32_t x = 0; x < kEnvEqW; ++x) {
                const std::uint32_t sx = std::min(x * w / kEnvEqW, w - 1);
                std::memcpy(&fit[(static_cast<size_t>(y) * kEnvEqW + x) * 3],
                            &small[(static_cast<size_t>(sy) * w + sx) * 3], sizeof(float) * 3);
            }
        }
        small.swap(fit);
    }
    std::vector<std::uint16_t> px(static_cast<size_t>(kEnvEqW) * kEnvEqH * 4);
    for (size_t i = 0; i < static_cast<size_t>(kEnvEqW) * kEnvEqH; ++i) {
        px[i * 4 + 0] = nl::core::floatToHalf(small[i * 3 + 0]);
        px[i * 4 + 1] = nl::core::floatToHalf(small[i * 3 + 1]);
        px[i * 4 + 2] = nl::core::floatToHalf(small[i * 3 + 2]);
        px[i * 4 + 3] = 0x3c00u;   // half(1.0)
    }

    // ---- 2. compute 管线 + 布局 + per-mip 绑定集 ----
    auto envPath = [this](const char* artifact) {
        return nl::core::paths::shaderDir() + "/" + artifact + "." + shaderSuffix_;
    };
    auto loadCs = [&](const char* artifact, nvrhi::ShaderHandle& out) -> bool {
        std::vector<std::uint8_t> blob;
        if (!readFileBytes(envPath(artifact).c_str(), blob)) return false;
        nvrhi::ShaderDesc desc;
        desc.setShaderType(nvrhi::ShaderType::Compute).setEntryName("main");
        out = device->createShader(desc, blob.data(), blob.size());
        return out != nullptr;
    };
    if (!loadCs("env.cspanoramap", csPan_) || !loadCs("env.csboxdown", csDs_) ||
        !loadCs("env.csiblpreggx", csPf_) || !loadCs("env.csibllambert", csLam_) ||
        !loadCs("env.csiblbrdflut", csLut_) ||
        !loadCs("env.csiblprefiltercharlie", csCharlie_) ||
        !loadCs("env.csiblcharlielut", csCharlieLut_)) {
        outError = std::string("env: failed to load compute shaders from ") +
                   nl::core::paths::shaderDir();
        return false;
    }
    // pf layout：t0 源 + s0 + b0 参数 + u0 目标（pan/ggx/lambert 三入口共用）
    {
        nvrhi::BindingLayoutDesc ld;
        ld.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(0))
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0));
        pfLayout_ = device->createBindingLayout(ld);
        if (!pfLayout_) { outError = "createBindingLayout failed for env atlas"; return false; }
    }
    // ds layout：t0 atlas + b0 + u0 目标（无采样器——Load 读）
    {
        nvrhi::BindingLayoutDesc ld;
        ld.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0))
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0));
        dsLayout_ = device->createBindingLayout(ld);
        if (!dsLayout_) { outError = "createBindingLayout failed for env downsample"; return false; }
        nvrhi::ComputePipelineDesc pd;
        pd.setComputeShader(csDs_).addBindingLayout(dsLayout_);
        dsPSO_ = device->createComputePipeline(pd);
        if (!dsPSO_) { outError = "createComputePipeline failed for env downsample"; return false; }
    }
    // panorama→atlas mip0（t0 equirect + u0 atlas mip0 + s0 + b0）
    {
        nvrhi::ComputePipelineDesc pd;
        pd.setComputeShader(csPan_).addBindingLayout(pfLayout_);
        panPSO_ = device->createComputePipeline(pd);
        if (!panPSO_) { outError = "createComputePipeline failed for env panorama"; return false; }
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, envEquirect_))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(0, envCubeAtlas_,
                     nvrhi::Format::UNKNOWN,
                     nvrhi::TextureSubresourceSet(0, 1, 0,
                         nvrhi::TextureSubresourceSet::AllArraySlices)))
          .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_))
          .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, bakeCb_[0]));
        panSet_ = device->createBindingSet(sd, pfLayout_);
        if (!panSet_) { outError = "createBindingSet failed for env panorama"; return false; }
    }
    // downsample per-mip（l=1..kCubeAtlasMips-1）：t0 atlas + u0 atlas mip l + b0
    for (std::uint32_t l = 1; l < kCubeAtlasMips; ++l) {
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, envCubeAtlas_))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(0, envCubeAtlas_,
                     nvrhi::Format::UNKNOWN,
                     nvrhi::TextureSubresourceSet(l, 1, 0,
                         nvrhi::TextureSubresourceSet::AllArraySlices)))
          .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, bakeCb_[l]));
        dsSets_[l - 1] = device->createBindingSet(sd, dsLayout_);
        if (!dsSets_[l - 1]) { outError = "createBindingSet failed for env downsample mip"; return false; }
    }
    // GGX per-mip（l=0..kIblMipLevels-1，官方循环 0..mipmapLevels）：t0 atlas + u0 ggx mip l + s0 + b0
    {
        nvrhi::ComputePipelineDesc pd;
        pd.setComputeShader(csPf_).addBindingLayout(pfLayout_);
        pfPSO_ = device->createComputePipeline(pd);
        if (!pfPSO_) { outError = "createComputePipeline failed for env ggx prefilter"; return false; }
        // 级数跟资产家族走（gltf 6 / babylon envIblMipCount_，见下方烘焙注释）
        const std::uint32_t ggxSets = envIblBabylon_ ? envIblMipCount_ : kIblMipLevels;
        for (std::uint32_t l = 0; l < ggxSets; ++l) {
            nvrhi::BindingSetDesc sd;
            sd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, envCubeAtlas_))
              .addItem(nvrhi::BindingSetItem::Texture_UAV(0, envGgxAtlas_,
                         nvrhi::Format::UNKNOWN,
                         nvrhi::TextureSubresourceSet(l, 1, 0,
                             nvrhi::TextureSubresourceSet::AllArraySlices)))
              .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_))
              .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, bakeCb_[9 + l]));
            pfSets_[l] = device->createBindingSet(sd, pfLayout_);
            if (!pfSets_[l]) { outError = "createBindingSet failed for env ggx mip"; return false; }
        }
    }
    // P0-3 Charlie sheen PMREM per-mip（结构同 GGX，N=64）。CB 槽位 = 9+kIblMipLevels+1+l。
    // Babylon 家族不建（sheen = GGX env × LUT.b，pbrBlockSheen 源码实锤）。
    if (!envIblBabylon_) {
        nvrhi::ComputePipelineDesc pd;
        pd.setComputeShader(csCharlie_).addBindingLayout(pfLayout_);
        chPSO_ = device->createComputePipeline(pd);
        if (!chPSO_) { outError = "createComputePipeline failed for env charlie prefilter"; return false; }
        for (std::uint32_t l = 0; l < kIblMipLevels; ++l) {
            nvrhi::BindingSetDesc sd;
            sd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, envCubeAtlas_))
              .addItem(nvrhi::BindingSetItem::Texture_UAV(0, envCharlieAtlas_,
                         nvrhi::Format::UNKNOWN,
                         nvrhi::TextureSubresourceSet(l, 1, 0,
                             nvrhi::TextureSubresourceSet::AllArraySlices)))
              .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_))
              .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, bakeCb_[9 + kIblMipLevels + 1 + l]));
            chSets_[l] = device->createBindingSet(sd, pfLayout_);
            if (!chSets_[l]) { outError = "createBindingSet failed for env charlie mip"; return false; }
        }
    }
    // Lambertian（单 dispatch）：t0 atlas + u0 lambert mip0 + s0 + b0
    {
        nvrhi::ComputePipelineDesc pd;
        pd.setComputeShader(csLam_).addBindingLayout(pfLayout_);
        lamPSO_ = device->createComputePipeline(pd);
        if (!lamPSO_) { outError = "createComputePipeline failed for env lambert"; return false; }
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, envCubeAtlas_))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(0, envLambertAtlas_,
                     nvrhi::Format::UNKNOWN,
                     nvrhi::TextureSubresourceSet(0, 1, 0,
                         nvrhi::TextureSubresourceSet::AllArraySlices)))
          .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_))
          .addItem(nvrhi::BindingSetItem::ConstantBuffer(0,
                     bakeCb_[9 + (envIblBabylon_ ? envIblMipCount_ : kIblMipLevels)]));
        lamSet_ = device->createBindingSet(sd, pfLayout_);
        if (!lamSet_) { outError = "createBindingSet failed for env lambert"; return false; }
    }
    // LUT layout：b0 参数 + u0 目标（volatile CB 必须配 VolatileConstantBuffer
    // 槽——2026-11-27 第二轮实锤：volatile CB 走非 volatile ConstantBuffer 槽
    // 绑不上 → g_lutSize=0 全线程提前 return → LUT 保持占位 (1,1)；非 volatile
    // CB 配同型槽则数据链也断（哨兵桩⑤ g_lutSize 读垃圾）。回归 prefilter
    // 完全同款 volatile 组合：volatile CB + VolatileConstantBuffer 槽 = 唯一
    // 被验证健康的口径）。
    {
        nvrhi::BindingLayoutDesc ld;
        ld.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0))
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0));
        lutLayout_ = device->createBindingLayout(ld);
        if (!lutLayout_) { outError = "createBindingLayout failed for env lut"; return false; }
        nvrhi::ComputePipelineDesc pd;
        pd.setComputeShader(csLut_).addBindingLayout(lutLayout_);
        lutPSO_ = device->createComputePipeline(pd);
        if (!lutPSO_) { outError = "createComputePipeline failed for env lut"; return false; }
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::Texture_UAV(0, brdfLut_, nvrhi::Format::UNKNOWN,
                     nvrhi::TextureSubresourceSet(0, 1, 0,
                         nvrhi::TextureSubresourceSet::AllArraySlices),
                     nvrhi::TextureDimension::Texture2D))
          .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, lutCb_));
        lutSet_ = device->createBindingSet(sd, lutLayout_);
        if (!lutSet_) { outError = "createBindingSet failed for env lut"; return false; }
        // P0-3：Charlie LUT 复用同一张 brdfLut_ 的 .b 通道（写时保留 .rg）。
        nvrhi::ComputePipelineDesc cpd;
        cpd.setComputeShader(csCharlieLut_).addBindingLayout(lutLayout_);
        chLutPSO_ = device->createComputePipeline(cpd);
        if (!chLutPSO_) { outError = "createComputePipeline failed for env charlie lut"; return false; }
        chLutSet_ = device->createBindingSet(sd, lutLayout_);  // 同资源绑定，
                                                               // CB 用同一 lutCb_（g_lutSamples=512）
        if (!chLutSet_) { outError = "createBindingSet failed for env charlie lut"; return false; }
    }

    // ---- 3. 背景通道（vsEnvBg/psEnvBg；PSO 与 t0 HDR 格式锁定 RGBA32F+D32，
    //     skyBg 同款锁定语义——仅 t0Active 生效，直渲回落态跳过）----
    {
        std::vector<std::uint8_t> vsBlob, psBlob;
        if (!readFileBytes(envPath("env.vsenvbg").c_str(), vsBlob) ||
            !readFileBytes(envPath("env.psenvbg").c_str(), psBlob)) {
            outError = std::string("env: failed to load background shaders from ") +
                       nl::core::paths::shaderDir();
            return false;
        }
        nvrhi::ShaderDesc vd;
        vd.setShaderType(nvrhi::ShaderType::Vertex).setEntryName("main");
        nvrhi::ShaderDesc pd;
        pd.setShaderType(nvrhi::ShaderType::Pixel).setEntryName("main");
        vsEnvBg_ = device->createShader(vd, vsBlob.data(), vsBlob.size());
        psEnvBg_ = device->createShader(pd, psBlob.data(), psBlob.size());
        if (!vsEnvBg_ || !psEnvBg_) { outError = "createShader failed for env bg"; return false; }
        nvrhi::BindingLayoutDesc ld;
        ld.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(0))
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(2));
        envBgLayout_ = device->createBindingLayout(ld);
        if (!envBgLayout_) { outError = "createBindingLayout failed for env bg"; return false; }
        nvrhi::BindingSetDesc sd;
        sd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, envEquirect_))
          .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_))
          .addItem(nvrhi::BindingSetItem::ConstantBuffer(2, envBgCb_));
        envBgSet_ = device->createBindingSet(sd, envBgLayout_);
        if (!envBgSet_) { outError = "createBindingSet failed for env bg"; return false; }
        nvrhi::GraphicsPipelineDesc gd;
        gd.setPrimType(nvrhi::PrimitiveType::TriangleList)
          .setVertexShader(vsEnvBg_)
          .setFragmentShader(psEnvBg_)
          .addBindingLayout(envBgLayout_);
        gd.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setFillMode(nvrhi::RasterFillMode::Solid)
            .setCullMode(nvrhi::RasterCullMode::None);
        gd.renderState.depthStencilState.disableDepthTest().disableDepthWrite();
        nvrhi::FramebufferInfo fbInfo;
        fbInfo.addColorFormat(nvrhi::Format::RGBA32_FLOAT);   // t0 离屏 HDR 同格式
        fbInfo.setDepthFormat(nvrhi::Format::D32);
        pipelineEnvBg_ = device->createGraphicsPipeline(gd, fbInfo);
        if (!pipelineEnvBg_) { outError = "createGraphicsPipeline failed for env bg"; return false; }
    }

    // ---- 4. 一次性灌内容：equirect 上传 → panorama→atlas → box 链 → GGX 6 级
    //          → Lambertian → LUT（官方 ibl_sampler.filterAll 编排同序）----
    nvrhi::CommandListHandle cmd = device->createCommandList();
    cmd->open();
    // equirect 直写（initModel 贴图上传同款免跟踪；初态 SRV）。
    cmd->writeTexture(envEquirect_, 0, 0, px.data(),
                      static_cast<size_t>(kEnvEqW) * 8u);
    // bake CB 参数一次写齐（2026-11-28 per-dispatch CB 方案：每 CB 只写 1 次）
    {
        const float pan[4] = {static_cast<float>(kCubeAtlasW), static_cast<float>(kCubeAtlasH),
                              0.0f, 0.0f};
        cmd->writeBuffer(bakeCb_[0], pan, sizeof(pan));
        for (std::uint32_t l = 1; l < kCubeAtlasMips; ++l) {
            const float ds[4] = {static_cast<float>(kCubeAtlasW >> l),
                                 static_cast<float>(kCubeAtlasH >> l),
                                 static_cast<float>(l - 1), 0.0f};
            cmd->writeBuffer(bakeCb_[l], ds, sizeof(ds));
        }
        // IBL 链参数化：GGX 级数与 roughness 排程跟资产家族走。
        //   glTF 官方（缺省）：6 级，roughness = l/(kIblMipLevels-2) = l/4
        //     （ibl_sampler.js mipmapLevels=5，:384 per-mip roughness=l/4，
        //      采样端 lod=roughness·4 反解正是 mip l 的 roughness —— 分母必须 4）。
        //   Babylon .env：envIblMipCount_ 级（studio.env=9），roughness = l/(级数-1)
        //     （mip i 预卷积 roughness i/8；运行时 lod = log2(dim·(r²+0.0005))·0.8
        //      是 Babylon 官方近似口径 —— pbrIBLFunctions getLodFromAlphaG +
        //      .env 头 lodGenerationScale=0.8，照抄不"修正"）。
        const std::uint32_t ggxMips = envIblBabylon_ ? envIblMipCount_ : kIblMipLevels;
        for (std::uint32_t l = 0; l < ggxMips; ++l) {
            const float pf[4] = {static_cast<float>(kCubeAtlasW >> l),
                                 static_cast<float>(kCubeAtlasH >> l),
                                 envIblBabylon_
                                     ? static_cast<float>(l) / static_cast<float>(ggxMips - 1)
                                     : static_cast<float>(l) / static_cast<float>(kIblMipLevels - 2),
                                 static_cast<float>(kIblPrefilterSamples)};
            cmd->writeBuffer(bakeCb_[9 + l], pf, sizeof(pf));
        }
        const float lam[4] = {static_cast<float>(kCubeAtlasW), static_cast<float>(kCubeAtlasH),
                              0.0f, static_cast<float>(kIblLambertSamples)};
        cmd->writeBuffer(bakeCb_[9 + ggxMips], lam, sizeof(lam));
        // P0-3：Charlie per-mip CB（N=64 官方 sheenSampleCount）。
        // Babylon 家族不走 Charlie PMREM（sheen = GGX env × LUT.b，pbrBlockSheen
        // 源码实锤），跳过烘焙；glTF 家族保形不变。
        if (!envIblBabylon_) {
            for (std::uint32_t l = 0; l < kIblMipLevels; ++l) {
                const float ch[4] = {static_cast<float>(kCubeAtlasW >> l),
                                     static_cast<float>(kCubeAtlasH >> l),
                                     // 官方 cubeMapToSheen 同 GGX：roughness = l/4（见上）
                                     static_cast<float>(l) / static_cast<float>(kIblMipLevels - 2),
                                     64.0f};
                cmd->writeBuffer(bakeCb_[9 + kIblMipLevels + 1 + l], ch, sizeof(ch));
            }
        }
    }
    // atlas 全链：panorama 写 mip0 → 逐级 box 降采样（subresource 粒度状态切换：
    // 源 mip SRV + 目标 mip UAV，DX12 子资源 barrier 由 NVRHI 状态跟踪插入）。
    cmd->beginTrackingTextureState(envCubeAtlas_, nvrhi::TextureSubresourceSet(),
                                   nvrhi::ResourceStates::ShaderResource);
    cmd->setTextureState(envCubeAtlas_,
                         nvrhi::TextureSubresourceSet(0, 1, 0,
                             nvrhi::TextureSubresourceSet::AllArraySlices),
                         nvrhi::ResourceStates::UnorderedAccess);
    {
        nvrhi::ComputeState cst;
        cst.setPipeline(panPSO_).addBindingSet(panSet_);
        cmd->setComputeState(cst);
        cmd->dispatch((kCubeAtlasW + 7u) / 8u, (kCubeAtlasH + 7u) / 8u, 1);
    }
    cmd->setTextureState(envCubeAtlas_,
                         nvrhi::TextureSubresourceSet(0, 1, 0,
                             nvrhi::TextureSubresourceSet::AllArraySlices),
                         nvrhi::ResourceStates::ShaderResource);
    for (std::uint32_t l = 1; l < kCubeAtlasMips; ++l) {
        const std::uint32_t lw = kCubeAtlasW >> l, lh = kCubeAtlasH >> l;
        cmd->setTextureState(envCubeAtlas_,
                             nvrhi::TextureSubresourceSet(l - 1, 1, 0,
                                 nvrhi::TextureSubresourceSet::AllArraySlices),
                             nvrhi::ResourceStates::ShaderResource);
        cmd->setTextureState(envCubeAtlas_,
                             nvrhi::TextureSubresourceSet(l, 1, 0,
                                 nvrhi::TextureSubresourceSet::AllArraySlices),
                             nvrhi::ResourceStates::UnorderedAccess);
        nvrhi::ComputeState cst;
        cst.setPipeline(dsPSO_).addBindingSet(dsSets_[l - 1]);
        cmd->setComputeState(cst);
        cmd->dispatch((lw + 7u) / 8u, (lh + 7u) / 8u, 1);
    }
    cmd->setTextureState(envCubeAtlas_, nvrhi::TextureSubresourceSet(),
                         nvrhi::ResourceStates::ShaderResource);
    // GGX 6 级（官方 cubeMapToGGX：roughness = l/(mipmapLevels-1) = l/4；
    // 目标全链先 UAV，逐级写完回 SRV）。
    cmd->beginTrackingTextureState(envGgxAtlas_, nvrhi::TextureSubresourceSet(),
                                   nvrhi::ResourceStates::ShaderResource);
    cmd->setTextureState(envGgxAtlas_, nvrhi::TextureSubresourceSet(),
                         nvrhi::ResourceStates::UnorderedAccess);
    if (envIblNative_) {
        // 原生 .env 直传：每 mip 一整张 3×2 atlas（RGBD byte/255 → 16F）。
        // Babylon 运行时同款 —— 采样器拿到的就是 Babylon 离线卷积的原 mip，
        // 零重卷积零重排。lod 上限 log2(256)·0.8=6.4，mip8/9 留空无采样。
        for (std::uint32_t m = 0;
             m < envNativeMips.size() && m < static_cast<std::uint32_t>(envIblMipCount_); ++m) {
            const std::uint32_t aw = kCubeAtlasW >> m;
            // NVRHI 签名 writeTexture(dest, arraySlice, mipLevel, ...)——slice 在前
            // mip 在后，写反 = arraySlice 越界 + mip0 尺寸错配（DX12 bake AV / VK 全黑）。
            cmd->writeTexture(envGgxAtlas_, 0, m, envNativeMips[m].data(),
                              static_cast<size_t>(aw) * 8u);
        }
        // 真 cube 直传：块 n = GL 面 n = cube slice n（Babylon 同款），面内零变换。
        for (std::uint32_t m = 0;
             m < envNativeCubeMips.size() && m < static_cast<std::uint32_t>(envIblMipCount_); ++m) {
            const std::uint32_t fs = kCubeAtlasFace >> m;
            for (std::uint32_t fi = 0; fi < 6; ++fi) {
                cmd->writeTexture(envGgxCube_, fi, m,
                                  envNativeCubeMips[m][fi].data(),
                                  static_cast<size_t>(fs) * 8u);
            }
        }
    } else {
        for (std::uint32_t l = 0; l < (envIblBabylon_ ? envIblMipCount_ : kIblMipLevels); ++l) {
            const std::uint32_t lw = kCubeAtlasW >> l, lh = kCubeAtlasH >> l;
            nvrhi::ComputeState cst;
            cst.setPipeline(pfPSO_).addBindingSet(pfSets_[l]);
            cmd->setComputeState(cst);
            cmd->dispatch((lw + 7u) / 8u, (lh + 7u) / 8u, 1);
        }
    }
    cmd->setTextureState(envGgxAtlas_, nvrhi::TextureSubresourceSet(),
                         nvrhi::ResourceStates::ShaderResource);
    // P0-3 Charlie sheen PMREM 6 级（结构同 GGX，N=64）。
    // Babylon 家族跳过（sheen = GGX env × LUT.b，无 Charlie PMREM）。
    if (!envIblBabylon_) {
        cmd->beginTrackingTextureState(envCharlieAtlas_, nvrhi::TextureSubresourceSet(),
                                       nvrhi::ResourceStates::ShaderResource);
        cmd->setTextureState(envCharlieAtlas_, nvrhi::TextureSubresourceSet(),
                             nvrhi::ResourceStates::UnorderedAccess);
        for (std::uint32_t l = 0; l < kIblMipLevels; ++l) {
            const std::uint32_t lw = kCubeAtlasW >> l, lh = kCubeAtlasH >> l;
            nvrhi::ComputeState cst;
            cst.setPipeline(chPSO_).addBindingSet(chSets_[l]);
            cmd->setComputeState(cst);
            cmd->dispatch((lw + 7u) / 8u, (lh + 7u) / 8u, 1);
        }
        cmd->setTextureState(envCharlieAtlas_, nvrhi::TextureSubresourceSet(),
                             nvrhi::ResourceStates::ShaderResource);
    }
    // Lambertian 单 dispatch（状态口径同上）。
    cmd->beginTrackingTextureState(envLambertAtlas_, nvrhi::TextureSubresourceSet(),
                                   nvrhi::ResourceStates::ShaderResource);
    cmd->setTextureState(envLambertAtlas_, nvrhi::TextureSubresourceSet(),
                         nvrhi::ResourceStates::UnorderedAccess);
    {
        nvrhi::ComputeState cst;
        cst.setPipeline(lamPSO_).addBindingSet(lamSet_);
        cmd->setComputeState(cst);
        cmd->dispatch((kCubeAtlasW + 7u) / 8u, (kCubeAtlasH + 7u) / 8u, 1);
    }
    // 原生 .env：Lambertian 权威来源 = JSON irradiance 多项式 → 官方 SH 分支
    // 求值（见下方 L[9] 推导），覆盖 csLam 产物（csLam 的源 = 我们自转的
    // .hdr panorama，垂直翻转坏数据，水平法向 irr≈0 实锤丢绿侧板）。
    // 方向约定：系数是 Babylon LH 世界（glTF RH→LH z 取反），bake 逐方向
    // n_bab=(x,y,−z)。写入布局 = 引擎 atlas 槽位（csPan 写入式 atlasToDir
    // 互逆），shader dirToCubeAtlasUv 读回自洽。
    if (envIblNative_ && envShValid_) {
        const std::uint32_t aw = kCubeAtlasW, ah = kCubeAtlasH;
        std::vector<std::uint16_t> lamData(static_cast<size_t>(aw) * ah * 4u);
        const float(&P)[9][3] = envShPoly_;
        // 官方 SPHERICAL_HARMONICS 分支（ToyCar 活跃路径，bindForSubMesh 实锤
        // preScaledHarmonics = FromPolynomial × π × gM[9]；2026-11-29 数值裁决
        // SH 与官方 dbg54 线性值 roof 1.02/grille 0.95 吻合，C-form 单项式全不
        // 对——两分支在球面上不等价，本烘培必须走 SH）。FromPolynomial：
        //   l00=.376127(xx+yy)+.376126 zz；l1_1=.977204y、l11=.977204x 取反；
        //   l2_2/l2_1/l21=1.16538(xy/yz/zx)，l2_1/l21 取反；
        //   l20=1.34567zz−.672834(xx+yy)；l22=1.16538(xx−yy)；整体 ×π。
        // gM=[√(1/4π),−√(3/4π),√(3/4π),−√(3/4π),√(15/4π),−√(15/4π),
        //     √(5/16π),−√(15/4π),√(15/16π)]（符号翻转与 gM 负号成对相消）。
        // 求值（harmonicsFunctions）：L00+L1_1·y+L10·z+L11·x+L2_2·xy
        //   +L2_1·yz+L20(3z²−1)+L21·zx+L22(x²−y²)。
        float L[9][3];
        {
            const float kPiSh = 3.14159265358979f;
            const float s0 = std::sqrt(1.0f / (4.0f * kPiSh));
            const float s3 = std::sqrt(3.0f / (4.0f * kPiSh));
            const float s15 = std::sqrt(15.0f / (4.0f * kPiSh));
            const float s5 = std::sqrt(5.0f / (16.0f * kPiSh));
            const float s15h = std::sqrt(15.0f / (16.0f * kPiSh));
            for (int c = 0; c < 3; ++c) {
                L[0][c] = kPiSh * s0 * (0.376127f * (P[3][c] + P[4][c]) + 0.376126f * P[5][c]);
                L[1][c] = kPiSh * s3 * 0.977204f * P[1][c];              // l1_1·y（双负相消）
                L[2][c] = kPiSh * s3 * 0.977204f * P[2][c];              // l10·z
                L[3][c] = kPiSh * s3 * 0.977204f * P[0][c];              // l11·x（双负相消）
                L[4][c] = kPiSh * s15 * 1.16538f * P[8][c];              // l2_2·xy
                L[5][c] = kPiSh * s15 * 1.16538f * P[6][c];              // l2_1·yz（双负相消）
                L[6][c] = kPiSh * s5 * (1.34567f * P[5][c] - 0.672834f * (P[3][c] + P[4][c]));
                L[7][c] = kPiSh * s15 * 1.16538f * P[7][c];              // l21·zx（双负相消）
                L[8][c] = kPiSh * s15h * 1.16538f * (P[3][c] - P[4][c]); // l22(x²−y²)
            }
        }
        for (std::uint32_t face = 0; face < 6; ++face) {
            const std::uint32_t cx = (face % 3u) * 256u, cy = (face / 3u) * 256u;
            for (std::uint32_t y = 0; y < 256u; ++y) {
                for (std::uint32_t x = 0; x < 256u; ++x) {
                    const float s = (static_cast<float>(x) + 0.5f) / 256.0f * 2.0f - 1.0f;
                    const float t = (static_cast<float>(y) + 0.5f) / 256.0f * 2.0f - 1.0f;
                    // 面表 = shader dirToCubeAtlasUv 的逐面**严格逆**（2026-11-30
                    // 重新逐面推导，旧表 6 面有 5 面符号错、仅 face3 因两次翻转
                    // 相消才正确）。shader 家族 2 分支先把引擎方向转 Babylon 世界
                    // db=(-d.x, d.y, d.z)，再按 GL 面表求 st：
                    //   f0(+X): st=(-db.z,-db.y)/|db.x|  → db=( 1,-t,-s)
                    //   f1(-X): st=( db.z,-db.y)/|db.x|  → db=(-1,-t, s)
                    //   f2(+Y): st=( db.x, db.z)/|db.y|  → db=( s, 1, t)
                    //   f3(-Y): st=( db.x, db.z)/|db.y|  → db=( s,-1, t)
                    //   f4(+Z): st=( db.x,-db.y)/|db.z|  → db=( s,-t, 1)
                    //   f5(-Z): st=(-db.x,-db.y)/|db.z|  → db=(-s,-t,-1)
                    // 求值即按官方 SH 式（harmonicsFunctions.glsl）在 db 上算。
                    float bx, by, bz;
                    switch (face) {
                        case 0u: bx =  1.0f; by = -t; bz = -s; break;
                        case 1u: bx = -1.0f; by = -t; bz =  s; break;
                        case 2u: bx =  s;    by =  1.0f; bz = t; break;
                        case 3u: bx =  s;    by = -1.0f; bz = t; break;
                        case 4u: bx =  s;    by = -t; bz =  1.0f; break;
                        default: bx = -s;    by = -t; bz = -1.0f; break;
                    }
                    const float inv = 1.0f / std::sqrt(bx * bx + by * by + bz * bz);
                    const float nx = bx * inv, ny = by * inv, nz = bz * inv;
                    std::uint16_t* dst = &lamData[(static_cast<size_t>(cy + y) * aw +
                                                   static_cast<size_t>(cx + x)) * 4u];
                    for (int c = 0; c < 3; ++c) {
                        const float v = L[0][c] + L[1][c] * ny + L[2][c] * nz +
                                        L[3][c] * nx + L[4][c] * nx * ny +
                                        L[5][c] * ny * nz + L[6][c] * (3.0f * nz * nz - 1.0f) +
                                        L[7][c] * nz * nx + L[8][c] * (nx * nx - ny * ny);
                        dst[c] = nl::core::floatToHalf(v);
                    }
                    dst[3] = nl::core::floatToHalf(1.0f);
                }
            }
        }
        cmd->writeTexture(envLambertAtlas_, 0, 0, lamData.data(),
                          static_cast<size_t>(aw) * 8u);
    }
    cmd->setTextureState(envLambertAtlas_, nvrhi::TextureSubresourceSet(),
                         nvrhi::ResourceStates::ShaderResource);
    // LUT：1024² 一次 dispatch（N=512 官方；状态口径同上）。
    cmd->beginTrackingTextureState(brdfLut_, nvrhi::TextureSubresourceSet(),
                                   nvrhi::ResourceStates::ShaderResource);
    cmd->setTextureState(brdfLut_, nvrhi::TextureSubresourceSet(),
                         nvrhi::ResourceStates::UnorderedAccess);
    // 2026-11-27 哨兵桩⑤实锤：lutCb_ 回归 volatile 口径（非 volatile 版 CB 数据
    // 没进 dispatch，g_lutSize 读垃圾 → 哨兵分支恒真写满全图；详见 ensureEnvResources
    // IblLutCB 创建处注释）。volatile writeBuffer 免状态跟踪，与 prefilter 同款。
    {
        const float lut[4] = {static_cast<float>(kEnvLutSize),
                              static_cast<float>(kEnvLutSize),
                              static_cast<float>(kIblLutSamples), 0.0f};
        cmd->writeBuffer(lutCb_, lut, sizeof(lut));
        nvrhi::ComputeState cst;
        cst.setPipeline(lutPSO_).addBindingSet(lutSet_);
        cmd->setComputeState(cst);
        cmd->dispatch((kEnvLutSize + 7u) / 8u, (kEnvLutSize + 7u) / 8u, 1);
    }
    // P0-3：Charlie LUT 写 .b（同 lutCb_ 参数，紧接 GGX LUT，仍保持 UAV 状态）。
    {
        nvrhi::ComputeState cst;
        cst.setPipeline(chLutPSO_).addBindingSet(chLutSet_);
        cmd->setComputeState(cst);
        cmd->dispatch((kEnvLutSize + 7u) / 8u, (kEnvLutSize + 7u) / 8u, 1);
    }
    cmd->setTextureState(brdfLut_, nvrhi::TextureSubresourceSet(),
                         nvrhi::ResourceStates::ShaderResource);
    cmd->close();
    device->executeCommandList(cmd);

    envOn_ = true;
    // M-IBL0 修复（2026-11-28）：initModel 先于 setEnvFile 执行——批次绑定集
    // 创建时 envGgxAtlas_/brdfLut_ 还是 null 句柄，绑进去的 IBL 纹理采样恒 0
    //（模型探针下冠纯黑、整球只剩直射光的根因；envBg 正常因其绑定集在
    // initEnvironment 内部创建）。env 链就绪后凭 batch.srv* 重建全部绑定集。
    // REF-T10：t10 同步换真 transmissionBg_（此时仍为 null → helper 用 dummy；
    // 首帧 ensureRtTargets 建真纹理后再重建一次，见该函数内调用点）。
    rebuildModelBindingSets(device);
    nl::core::log::infoCh("scene", "env ready: ", hdrFile,
                        " | equirect ", kEnvEqW, "x", kEnvEqH,
                        " | cube-atlas ", kCubeAtlasW, "x", kCubeAtlasH,
                        " x", kCubeAtlasMips, "mips (official PMREM)",
                        " | ggx mips=",
                        envIblBabylon_ ? envIblMipCount_ : kIblMipLevels,
                        " family=", envIblBabylon_ ? "babylon" : "gltf",
                        " lodGenScale=", envIblLodGenScale_,
                        " samples=", kIblPrefilterSamples,
                        " | lambert samples=", kIblLambertSamples,
                        " | lut=", kEnvLutSize, " n=", kIblLutSamples);
    return true;
}

// M-IBL0 诊断：--dump-env（口径见 scene.hpp 注）。staging 回读 → half 位模式
// 统计（NaN: exp=0x1F 且 mantissa≠0；数值 half→float 手解码）。不落盘，一行
// 日志出硬证据。目标：prefilter 整纹（6 mips 全复制）+ LUT。
// 坑（2026-11-27 实锤）：src mip>0 的 region copy（TextureSlice{mip}）触发
// DX12 device removed（先例 7139 从不跨 mip copy——全走整纹/独立纹理路径）。
void Scene::dumpEnvDebug(nvrhi::IDevice* device) {
    if (!envGgxAtlas_ || !brdfLut_) {
        nl::core::log::infoCh("scene", "dump-env: env textures not ready");
        return;
    }
    nvrhi::StagingTextureHandle pfStag, lutStag, cubeStag;
    nvrhi::CommandListHandle cmd = device->createCommandList();
    cmd->open();
    {
        const auto& d = envGgxAtlas_->getDesc();
        auto sDesc = nvrhi::TextureDesc()
            .setWidth(d.width).setHeight(d.height)
            .setFormat(d.format).setDebugName("EnvDumpStagingPf");
        sDesc.mipLevels = d.mipLevels;
        sDesc.arraySize = 1;
        sDesc.sampleCount = 1;
        pfStag = device->createStagingTexture(sDesc, nvrhi::CpuAccessMode::Read);
        if (pfStag) {
            cmd->setTextureState(envGgxAtlas_, nvrhi::TextureSubresourceSet(),
                                 nvrhi::ResourceStates::CopySource);
            // 2026-11-28 二次实锤：src mip>0 的 copyTexture（TextureSlice{m}）=
            // device removed（同 675 行 11-27 坑）。staging 只回读 mip0；mip1+
            // 不可经 copyTexture 回读，链路验证改走 diag1 探针（lod0 对照）。
            cmd->copyTexture(pfStag, nvrhi::TextureSlice(), envGgxAtlas_,
                             nvrhi::TextureSlice());
            cmd->setTextureState(envGgxAtlas_, nvrhi::TextureSubresourceSet(),
                                 nvrhi::ResourceStates::ShaderResource);
        }
    }
    // --dump-env 诊断：box 链 envCubeAtlas_ mip0 staging 回读统计（保留，不随里程碑回滚）
    if (envCubeAtlas_) {
        const auto& d = envCubeAtlas_->getDesc();
        auto sDesc = nvrhi::TextureDesc()
            .setWidth(d.width).setHeight(d.height)
            .setFormat(d.format).setDebugName("EnvDumpStagingCube");
        sDesc.mipLevels = d.mipLevels;
        sDesc.arraySize = 1;
        sDesc.sampleCount = 1;
        cubeStag = device->createStagingTexture(sDesc, nvrhi::CpuAccessMode::Read);
        if (cubeStag) {
            cmd->setTextureState(envCubeAtlas_, nvrhi::TextureSubresourceSet(),
                                 nvrhi::ResourceStates::CopySource);
            // 2026-11-28 二次实锤：同 pf 段——src mip>0 copy = device removed。
            // 只回读 mip0（太阳应恰好一次 = face 公式修复的直接验证）。
            cmd->copyTexture(cubeStag, nvrhi::TextureSlice(), envCubeAtlas_,
                             nvrhi::TextureSlice());
            cmd->setTextureState(envCubeAtlas_, nvrhi::TextureSubresourceSet(),
                                 nvrhi::ResourceStates::ShaderResource);
        }
    }
    {
        const auto& d = brdfLut_->getDesc();
        auto sDesc = nvrhi::TextureDesc()
            .setWidth(d.width).setHeight(d.height)
            .setFormat(d.format).setDebugName("EnvDumpStagingLut");
        sDesc.mipLevels = 1;
        sDesc.arraySize = 1;
        sDesc.sampleCount = 1;
        lutStag = device->createStagingTexture(sDesc, nvrhi::CpuAccessMode::Read);
        if (lutStag) {
            cmd->setTextureState(brdfLut_, nvrhi::TextureSubresourceSet(),
                                 nvrhi::ResourceStates::CopySource);
            cmd->copyTexture(lutStag, nvrhi::TextureSlice(), brdfLut_,
                             nvrhi::TextureSlice());
            cmd->setTextureState(brdfLut_, nvrhi::TextureSubresourceSet(),
                                 nvrhi::ResourceStates::ShaderResource);
        }
    }
    cmd->close();
    device->executeCommandList(cmd);
    device->waitForIdle();
    auto stat = [](const std::uint16_t* p, size_t n, const char* tag) {
        std::uint32_t nan = 0, inf = 0, zero = 0;
        float mn = 1e30f, mx = -1e30f;
        for (size_t i = 0; i < n; ++i) {
            const std::uint16_t h = p[i];
            const std::uint32_t e = (h >> 10) & 0x1Fu, m = h & 0x03FFu;
            if (e == 0x1F) { (m ? nan : inf)++; continue; }
            if (h == 0) { zero++; continue; }
            const float sign = ((h >> 15) & 1) ? -1.0f : 1.0f;
            const float frac = 1.0f + float(m) / 1024.0f;
            const float v = sign * std::ldexp(frac, int(e) - 15);
            mn = (v < mn) ? v : mn;
            mx = (v > mx) ? v : mx;
        }
        nl::core::log::infoCh("scene", "dump-env ", tag, ": n=", (std::uint32_t)n,
                            " nan=", nan, " inf=", inf, " zero=", zero,
                            " min=", mn, " max=", mx);
    };
    auto readStag = [&](nvrhi::StagingTextureHandle st, nvrhi::ITexture* tex,
                        std::uint32_t mips, const char* tag) {
        if (!st) { nl::core::log::infoCh("scene", "dump-env ", tag, ": staging fail"); return; }
        // 2026-11-28 勘误：brdfLut_ 早已从 RG32F 扩成 RGBA32F（Charlie LUT 写
        // B 通道），原判定只认 RG32_FLOAT → 把 float32 位流按 half 解读，R/B
        // 出现 ±65504/NaN 假象，误导 IBL 排查。两种 32F 都要按 float 读。
        const auto texFmt = tex->getDesc().format;
        const bool isLut32F = (texFmt == nvrhi::Format::RG32_FLOAT ||
                               texFmt == nvrhi::Format::RGBA32_FLOAT);
        const std::uint32_t ch =
            isLut32F ? (texFmt == nvrhi::Format::RG32_FLOAT ? 2u : 4u)
                     : (texFmt == nvrhi::Format::RG16_FLOAT ? 2u : 4u);
        for (std::uint32_t m = 0; m < mips; ++m) {
            size_t rowPitch = 0;
            void* p = device->mapStagingTexture(st, nvrhi::TextureSlice{m},
                                                nvrhi::CpuAccessMode::Read, &rowPitch);
            if (!p) { nl::core::log::infoCh("scene", "dump-env ", tag, " mip", m, ": map fail"); continue; }
            const std::uint32_t w = tex->getDesc().width >> m;
            const std::uint32_t hgt = tex->getDesc().height >> m;
            if (isLut32F) {
                // RG32F：float 位流落盘（原始 NaN/inf payload 不被 16F canonical 化），
                // Python 逐位分析定位 NaN 产生路径。
                std::vector<float> flat(size_t(w) * hgt * ch);
                for (std::uint32_t y = 0; y < hgt; ++y) {
                    const auto* row = reinterpret_cast<const float*>(
                        reinterpret_cast<const std::uint8_t*>(p) + size_t(y) * rowPitch);
                    std::memcpy(flat.data() + size_t(y) * w * ch, row,
                                size_t(w) * ch * 4u);
                }
                device->unmapStagingTexture(st);
                FILE* f = std::fopen((nl::core::paths::exeDir() + "/lut-dump.bin").c_str(), "wb");
                if (f) {
                    std::fwrite(flat.data(), 4u, flat.size(), f);
                    std::fclose(f);
                    nl::core::log::infoCh("scene", "dump-env: lut float bits -> exeDir/lut-dump.bin (",
                                        flat.size(), " floats)");
                }
                continue;
            }
            std::vector<std::uint16_t> flat(size_t(w) * hgt * ch);
            for (std::uint32_t y = 0; y < hgt; ++y) {
                const auto* row = reinterpret_cast<const std::uint16_t*>(
                    reinterpret_cast<const std::uint8_t*>(p) + size_t(y) * rowPitch);
                std::memcpy(flat.data() + size_t(y) * w * ch, row,
                            size_t(w) * ch * 2u);
            }
            device->unmapStagingTexture(st);
            const std::string tg = std::string(tag) + (mips > 1 ? "-mip" : "") +
                                   (mips > 1 ? std::to_string(m) : "");
            stat(flat.data(), flat.size(), tg.c_str());
            // 诊断：全 mip 原始 half 位流落盘（exeDir/pf-mip<m>.bin）——
            // Python 官方公式对拍用 GPU 真实 mip 链（box-filter 近似会抹掉
            // HDR 热点能量，造成 2.5× 亮度误判）。
            {
                FILE* f = std::fopen(
                    (nl::core::paths::exeDir() + "/" + tag + "-mip" + std::to_string(m) + ".bin").c_str(),
                    "wb");
                if (f) {
                    std::fwrite(flat.data(), 2u, flat.size(), f);
                    std::fclose(f);
                }
            }
        }
    };
    readStag(pfStag, envGgxAtlas_, 1, "pf");
    readStag(lutStag, brdfLut_, 1, "lut");
    // --dump-env 诊断：cube atlas mip0 统计 + half 位流落盘（保留）。mip1+ 不可
    // copyTexture 回读（675 行坑），链路验证走 diag1 探针。
    if (cubeStag) {
        // 复用 readStag：RG16F 判定只对 lut 生效，cube 是 RGBA16F → ch=4 ✓
        readStag(cubeStag, envCubeAtlas_, 1, "cube");
    }
}

bool Scene::init(nvrhi::IDevice* device, const char* shaderSuffix,
                 const char* vsEntry, const char* psEntry,
                 const char* modelFile, std::string& outError) {
    shaderSuffix_ = shaderSuffix;   // M-P3：供 dbgLines_.ensure 定位 debug_line 字节码
    // ---- 1. 加载 Slang 双目标字节码（同一份 model.slang 出的 spv / dxil）----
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

    // ---- 2. 解析 GLB（core::mesh_io：场景图遍历 + 节点变换烘进顶点）----
    // M0.7：模型文件名由 --model 传入（上层 Renderer::create 已做白名单校验：
    // 仅 assets/models/ 下的 ASCII .glb 文件名，无路径分隔符）。缺省 Suzanne.glb。
    const std::string modelPath = std::string(nl::core::paths::assetDir() + "/") + modelFile;
    nl::core::SceneMeshData meshData;
    std::string loadWarning;
    if (!nl::core::loadGltfScene(modelPath.c_str(), meshData, loadWarning)) {
        outError = modelFile + std::string(": ") + loadWarning; return false;
    }
    if (!loadWarning.empty()) nl::core::log::debugCh("scene", loadWarning);
    // M0.4 起的约定：只画第一个子网格；其余子网格留给 nanite-tools 侧处理。
    if (meshData.meshes.empty()) {
        outError = modelFile + std::string(" has no mesh primitive"); return false;
    }
    // M7.2：多材质对照组（D-M7.2-1）。所有 primitive 拼进共享 VB/IB，每 prim
    // 一套绑定（t0/t1 贴图 + b1 因子）按区间 drawIndexed。单 prim 资产 = 1 批，
    // 行为与 M0.4 逐字节一致（同一份顶点/索引/贴图/b1 内容，model.slang 零改动）。
    for (const auto& prim : meshData.meshes) {
        if (prim.indices.empty()) {
            outError = modelFile + std::string(" has a primitive with no indices");
            return false;
        }
    }
    const nl::core::PrimitiveMesh& prim0 = meshData.meshes[0];
    // 白模兜底（M-REF0 挂账回收）：无 base color texture 不再拒 init。per-prim
    // 建纹/上传段已对缺贴图 prim 走 1×1 白 dummy（shader 采样值×baseColorFactor，
    // factor 来自材质声明），行为与 --scene 管线的无贴图路径同语义。
    bool anyBaseColor = false;
    for (const auto& p : meshData.meshes) anyBaseColor = anyBaseColor || p.hasBaseColor;
    if (!anyBaseColor)
        nl::core::log::debugCh("scene", modelFile, ": no base color texture, white dummy fallback");
    size_t vertexCount = 0;
    std::uint32_t totalIndexCount = 0;
    for (const auto& p : meshData.meshes) {
        vertexCount += p.vertices.size();
        totalIndexCount += static_cast<std::uint32_t>(p.indices.size());
    }
    std::vector<SceneVertex> vertices;
    vertices.reserve(vertexCount);
    std::vector<std::uint32_t> indexAccum;
    indexAccum.reserve(totalIndexCount);
    struct PrimSpan { std::uint32_t firstIndex; std::uint32_t indexCount; };
    std::vector<PrimSpan> primSpans;
    primSpans.reserve(meshData.meshes.size());
    for (const auto& p : meshData.meshes) {
        const std::uint32_t base = static_cast<std::uint32_t>(vertices.size());
        for (const auto& mv : p.vertices) {
            vertices.push_back({ mv.pos[0], mv.pos[1], mv.pos[2],
                                 mv.normal[0], mv.normal[1], mv.normal[2],
                                 mv.uv[0], mv.uv[1] });
        }
        // prim 索引是子网格局部的 → 拼接后统一加顶点基址
        const std::uint32_t firstIndex = primSpans.empty()
            ? 0u : primSpans.back().firstIndex + primSpans.back().indexCount;
        for (std::uint32_t idx : p.indices)
            indexAccum.push_back(idx + base);
        primSpans.push_back({firstIndex,
                             static_cast<std::uint32_t>(p.indices.size())});
    }
    const std::vector<std::uint32_t>& indices = indexAccum;
    indexCount_ = totalIndexCount;
    const auto texWidth = prim0.texWidth;
    const auto texHeight = prim0.texHeight;

    // M-REF0 挂账回收：glb assetSphere 自适应取景。顶点已烘节点变换（mesh_io
    // 场景图遍历），bbox 中心/半径填 assetSphere_ —— viewer Normal 无 --dist 时
    // 按球半径取景、pivot 落球心 XZ（与 cluster/dag/ECS 路径同字段同口径）。
    // 恒填（历史 normal 用例全带显式 --dist，不受影响；只有无 --dist 的新资产吃到）。
    {
        float mn[3] = { 0, 0, 0 }, mx[3] = { 0, 0, 0 };
        bool any = false;
        for (const auto& v : vertices) {
            if (!any) { mn[0] = mx[0] = v.px; mn[1] = mx[1] = v.py; mn[2] = mx[2] = v.pz; any = true; continue; }
            mn[0] = std::min(mn[0], v.px); mx[0] = std::max(mx[0], v.px);
            mn[1] = std::min(mn[1], v.py); mx[1] = std::max(mx[1], v.py);
            mn[2] = std::min(mn[2], v.pz); mx[2] = std::max(mx[2], v.pz);
        }
        if (any) {
            const float cx = (mn[0] + mx[0]) * 0.5f;
            const float cy = (mn[1] + mx[1]) * 0.5f;
            const float cz = (mn[2] + mx[2]) * 0.5f;
            const float dx = mx[0] - mn[0], dy = mx[1] - mn[1], dz = mx[2] - mn[2];
            assetSphere_[0] = cx;
            assetSphere_[1] = cy;
            assetSphere_[2] = cz;
            assetSphere_[3] = 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz);
            // 官方 fitViewToScene 用 AABB 最长边（不是包围球直径）算距离。
            assetBounds_[0] = mn[0]; assetBounds_[1] = mn[1]; assetBounds_[2] = mn[2];
            assetBounds_[3] = mx[0]; assetBounds_[4] = mx[1]; assetBounds_[5] = mx[2];
        }
    }

    // ---- 3. 建 GPU 资源（debug 名带模型名，RenderDoc / validation 里分得清）----
    const std::string vbName = std::string(modelFile) + "VB";
    const std::string ibName = std::string(modelFile) + "IB";
    nvrhi::BufferDesc vbDesc;
    vbDesc.byteSize = vertices.size() * sizeof(SceneVertex);
    vbDesc.isVertexBuffer = true;
    vbDesc.debugName = vbName.c_str();
    vbDesc.initialState = nvrhi::ResourceStates::CopyDest;
    vertexBuffer_ = device->createBuffer(vbDesc);
    nvrhi::BufferDesc ibDesc;
    ibDesc.byteSize = indices.size() * sizeof(std::uint32_t);
    ibDesc.isIndexBuffer = true;
    ibDesc.debugName = ibName.c_str();
    ibDesc.initialState = nvrhi::ResourceStates::CopyDest;
    indexBuffer_ = device->createBuffer(ibDesc);
    if (!vertexBuffer_ || !indexBuffer_) { outError = "createBuffer failed for model VB/IB"; return false; }

    // M0.4 的 MVP 走 NVRHI volatile constant buffer：语义接近 push constant，
    // 但两后端（DX12 root CBV / Vulkan push-descriptor 版本池）由 NVRHI 统一管理。
    nvrhi::BufferDesc cbDesc;
    cbDesc.byteSize = sizeof(SceneConstants);
    cbDesc.isConstantBuffer = true;
    cbDesc.isVolatile = true;
    cbDesc.maxVersions = 16;
    cbDesc.debugName = "SceneConstants";
    constants_ = device->createBuffer(cbDesc);
    if (!constants_) { outError = "createBuffer failed for volatile constant buffer"; return false; }

    // M-ASG0：toon ramp LUT（psMain t5 恒绑定——shadeToon 调用图引用，绑定面
    // 必须齐）。缺省内容 = 旧三段 ramp 复刻；--toon-ramp 文件整张替换。
    if (!ensureToonRampTexture(device, outError)) return false;

    // M-IBL0：env 纹理组（psMain t6/t7 恒绑定面齐——ensureEnvResources 建全尺寸
    // 黑占位；--env 时 initEnvironment 再灌内容。旗标关 = 内容零采样零影响）。
    if (!ensureEnvResources(device, outError)) return false;

    // M7.2：每 prim 一套贴图 + 因子 + 绑定集（共享 layout/sampler/constants_），
    // 几何共享 VB/IB 按 drawIndexed(startIndex) 分区间画。缺贴图的 prim 用
    // 1x1 dummy（白基色 / roughness=1 metallic=0），与 initCull 的占位语义一致。
    nvrhi::SamplerDesc samplerDesc;
    samplerDesc.setAllFilters(true).setAllAddressModes(nvrhi::SamplerAddressMode::Wrap);
    // 2026-11-30：官方 glTF 材质贴图实况（CDP dump：anisotropicFilteringLevel=4、
    // samplingMode=3 trilinear）——此前我方 aniso 恒 1，斜视下 normal/MR/baseColor
    // 全部偏糊：绒布法线被糊平 → eho 恒 1（无地平遮蔽）→ 镜面瓣亮斑，贴图细节
    // （织纹/贴花）同时丢失。按官方 4 级对齐。
    samplerDesc.setMaxAnisotropy(4.0f);
    sampler_ = device->createSampler(samplerDesc);
    if (!sampler_) { outError = "createSampler failed"; return false; }
    // REF-T10：t10 透射背景 1x1 占位（init 期 transmissionBg_ 懒建未就绪；
    // NVRHI 拒收 null SRV 绑定，2026-11-28 createBindingSet failed 实锤）。
    // RGBA32F 与真 transmissionBg_ 同格式，采样路径一致，init 期不会读
    //（transmissionFactor=0 分支不进）；真纹理就绪后重建绑定集换句柄。
    {
        nvrhi::TextureDesc d;
        d.width = 1; d.height = 1;
        d.format = nvrhi::Format::RGBA32_FLOAT;
        d.initialState = nvrhi::ResourceStates::ShaderResource;
        d.keepInitialState = true;
        d.debugName = "TransmissionDummy1x1";
        transmissionDummy_ = device->createTexture(d);
        if (!transmissionDummy_) { outError = "createTexture failed for transmission dummy"; return false; }
    }
    modelBatches_.clear();
    nvrhi::TextureHandle prim0BaseColor, prim0MR;
    std::vector<nvrhi::TextureHandle> bcHandles, mrHandles, normalHandles, ccHandles;
    std::vector<nvrhi::TextureHandle> occlHandles, emissiveHandles;  // P0-4
    for (size_t pi = 0; pi < meshData.meshes.size(); ++pi) {
        const nl::core::PrimitiveMesh& prim = meshData.meshes[pi];
        const std::string suffix = std::to_string(pi);
        nvrhi::TextureHandle bcHandle;
        {
            nvrhi::TextureDesc bcDesc;
            if (prim.hasBaseColor) {
                bcDesc.width = prim.texWidth;
                bcDesc.height = prim.texHeight;
            } else {
                bcDesc.width = 1;
                bcDesc.height = 1;
            }
            bcDesc.format = nvrhi::Format::RGBA8_UNORM;
            bcDesc.debugName = (std::string(modelFile) + "BaseColor" + suffix).c_str();
            bcDesc.initialState = nvrhi::ResourceStates::ShaderResource;
            bcDesc.keepInitialState = true;
            // 2026-11-28：显式全链（NVRHI 本版拒 mipLevels=0）——flakes/极点无
            // mip 时单纹素糊 30px 大星斑（官方样例同资产有 mip 平滑）。
            bcDesc.mipLevels = prim.hasBaseColor ? mipChainCount(prim.texWidth, prim.texHeight) : 1u;
            bcHandle = device->createTexture(bcDesc);
            if (!bcHandle) { outError = "createTexture failed for base color " + suffix; return false; }
        }
        // M-EXT0：normal 贴图（t2）。无贴图材质退 1×1 中性兜底（0.5,0.5,1），
        // shader 按 g_ccP.z=0 关分支零采样（psScene P9 V2 兜底惯例同源）。
        nvrhi::TextureHandle normalHandle;
        {
            nvrhi::TextureDesc ntDesc;
            if (prim.hasNormalTex) {
                ntDesc.width = prim.normalWidth;
                ntDesc.height = prim.normalHeight;
            } else {
                ntDesc.width = 1;
                ntDesc.height = 1;
            }
            ntDesc.format = nvrhi::Format::RGBA8_UNORM;
            ntDesc.debugName = (std::string(modelFile) + "Normal" + suffix).c_str();
            ntDesc.initialState = nvrhi::ResourceStates::ShaderResource;
            ntDesc.keepInitialState = true;
            ntDesc.mipLevels = prim.hasNormalTex ? mipChainCount(prim.normalWidth, prim.normalHeight) : 1u;   // 全链：极点缩小采样必须走 mip（同 bcDesc 注释）。
            normalHandle = device->createTexture(ntDesc);
            if (!normalHandle) { outError = "createTexture failed for normal " + suffix; return false; }
        }
        // M-IBL1：clearcoatTexture 遮罩（t9）。无贴图退 1×1 白兜底（=1，遮罩恒开），
        // shader 按 g_envP.w<0.5 关分支零采样。
        nvrhi::TextureHandle ccHandle;
        {
            nvrhi::TextureDesc ccDesc;
            ccDesc.width = prim.hasCcTex ? prim.ccWidth : 1;
            ccDesc.height = prim.hasCcTex ? prim.ccHeight : 1;
            ccDesc.format = nvrhi::Format::RGBA8_UNORM;
            ccDesc.debugName = (std::string(modelFile) + "CcMask" + suffix).c_str();
            ccDesc.initialState = nvrhi::ResourceStates::ShaderResource;
            ccDesc.keepInitialState = true;
            ccDesc.mipLevels = 1u;   // 遮罩线性采样，无需 mip 链
            ccHandle = device->createTexture(ccDesc);
            if (!ccHandle) { outError = "createTexture failed for cc mask " + suffix; return false; }
        }
        // P0-4：occlusion (t3) / emissive (t4)。无贴图退 1×1 中性兜底
        // （occl=白=1 无遮蔽，emissive=黑=0 无自发光），shader 恒采样。
        nvrhi::TextureHandle occlHandle, emissiveHandle;
        {
            nvrhi::TextureDesc od;
            od.width = prim.hasOcclTex ? prim.occlWidth : 1;
            od.height = prim.hasOcclTex ? prim.occlHeight : 1;
            od.format = nvrhi::Format::RGBA8_UNORM;
            od.debugName = (std::string(modelFile) + "Occlusion" + suffix).c_str();
            od.initialState = nvrhi::ResourceStates::ShaderResource;
            od.keepInitialState = true;
            od.mipLevels = 1u;
            occlHandle = device->createTexture(od);
            if (!occlHandle) { outError = "createTexture failed for occlusion " + suffix; return false; }
            nvrhi::TextureDesc ed = od;
            ed.width = prim.hasEmissiveTex ? prim.emissiveWidth : 1;
            ed.height = prim.hasEmissiveTex ? prim.emissiveHeight : 1;
            ed.debugName = (std::string(modelFile) + "Emissive" + suffix).c_str();
            emissiveHandle = device->createTexture(ed);
            if (!emissiveHandle) { outError = "createTexture failed for emissive " + suffix; return false; }
        }
        // pbr-direct：metallicRoughness 贴图（t1）。RGBA8_UNORM——MR 是线性数据
        // （G=roughness B=metallic，glTF 2.0 spec §3.9.3），千万别学 baseColor 上
        // SRGB 视图格式。无 MR 贴图的材质退 1x1 dummy（roughness=1, metallic=0）。
        nvrhi::TextureHandle mrHandle;
        {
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
            mrDesc.debugName = (std::string(modelFile) + "MetallicRoughness" + suffix).c_str();
            mrDesc.mipLevels = prim.hasMR ? mipChainCount(prim.mrWidth, prim.mrHeight) : 1u;   // 全链（同 bcDesc 注释）。
            mrHandle = device->createTexture(mrDesc);
            if (!mrHandle) { outError = "createTexture failed for metallicRoughness " + suffix; return false; }
        }
        // 每 prim 独立 b1（因子不同；光照/相机每帧同值写入各批）。
        nvrhi::BufferHandle lcBuf;
        {
            nvrhi::BufferDesc lcDesc;
            lcDesc.byteSize = sizeof(LightConstants);
            lcDesc.isConstantBuffer = true;
            lcDesc.isVolatile = true;
            lcDesc.maxVersions = 16;
            lcDesc.debugName = ("LightConstants" + suffix).c_str();
            lcBuf = device->createBuffer(lcDesc);
            if (!lcBuf) { outError = "createBuffer failed for light constants " + suffix; return false; }
        }

        // 布局槽位与 model.slang 的 register(b0/t0/t1/s0/b0/b1) 一致；
        // Vulkan 侧由 NVRHI 默认 VulkanBindingOffsets 映射为 CB=256 / SRV=0 / Sampler=128，
        // 与 slangc 的 -fvk-b-shift 256 -fvk-s-shift 128 严格对应。b1 = LightConstants
        //（slot 1，pbr-direct 新开；SceneConstants 160 B 老规矩不动）。
        if (!bindingLayout_) {
            nvrhi::BindingLayoutDesc layoutDesc;
            layoutDesc.setVisibility(nvrhi::ShaderType::All)
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
                // M-EXT0：t2 normal 贴图（shadePbr 扰动分支引用；psScene 调用图
                // 同名槽位是另一条编译调用图——t1/t5/t6 先例互不见面）。
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
                // P0-4：t3 occlusion / t4 emissive（psMain shadePbr P0-4 引用）
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(4))
                // M-ASG0：t5 toon ramp LUT（psMain shadeToon 引用；ECS 段的
                // t5 instanceData StructuredBuffer 是另一条编译调用图——t1 先例）。
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(5))
                // M-IBL0：t6 prefilter mip 链 / t7 BRDF LUT（psMain shadePbr env
                // 分支引用；t7 在 psScene 调用图是 shadowMap Texture2DArray——
                // 同文件跨入口 dead-strip，t1/t5 先例同款互不见面）。
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(6))
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(7))
                // M-IBL1：t8 irradiance（shadePbr env 分支引用；t8 在 toon
                // 调用图是 toonRampScene——跨入口 dead-strip 互不见面）。
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(8))
                // M-IBL1：t9 clearcoatTexture 遮罩（psMain 调用图未用 t9，
                // psScene 的 g_objAttrs 是另一条编译调用图——t1/t5 先例同款）。
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(9))
                // REF-T10：t10 透射背景（psMain shadePbr 引用；psScene 的
                // g_ltcLut 是另一条编译调用图——t1/t5/t8/t9 先例同款）。
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(10))
                // P0-3：t11 Charlie sheen PMREM（psMain shadePbr sheen 分支）
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(11))
                // Babylon 家族：t12 官方 correlatedMSBRDF LUT（psMain shadePbr
                // babylon 分支引用；其他调用图互不见面——t1/t5/t8/t9 先例同款）
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(12))
                // 2026-11-29：t13 真 TextureCube（原生 .env 直传，替代 atlas 渗色）
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(13))
                .addItem(nvrhi::BindingLayoutItem::Sampler(0))
                .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
                .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1));
            bindingLayout_ = device->createBindingLayout(layoutDesc);
            if (!bindingLayout_) { outError = "createBindingLayout failed"; return false; }
        }
        nvrhi::BindingSetDesc setDesc;
        setDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(0, bcHandle))
               .addItem(nvrhi::BindingSetItem::Texture_SRV(1, mrHandle))
               .addItem(nvrhi::BindingSetItem::Texture_SRV(2, normalHandle))
               .addItem(nvrhi::BindingSetItem::Texture_SRV(3, occlHandle))
               .addItem(nvrhi::BindingSetItem::Texture_SRV(4, emissiveHandle))
               .addItem(nvrhi::BindingSetItem::Texture_SRV(5, toonRampTex_))
               .addItem(nvrhi::BindingSetItem::Texture_SRV(6, envGgxAtlas_))
               .addItem(nvrhi::BindingSetItem::Texture_SRV(13, envGgxCube_))
               .addItem(nvrhi::BindingSetItem::Texture_SRV(7, brdfLut_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(12, babylonBrdfLut_))
               .addItem(nvrhi::BindingSetItem::Texture_SRV(8, envLambertAtlas_))
               .addItem(nvrhi::BindingSetItem::Texture_SRV(9, ccHandle))
               // REF-T10：init 期 transmissionBg_ 尚未懒建（ensureRtTargets
               // 在首帧才跑），绑 1x1 dummy 让 createBindingSet 通过；真纹理
               // 就绪后 rebuildModelBindingSets 换真句柄。
               .addItem(nvrhi::BindingSetItem::Texture_SRV(10, transmissionDummy_))
               // P0-3：Charlie atlas 同 t10 懒建（setEnvFile 后）——init 期绑 dummy
               .addItem(nvrhi::BindingSetItem::Texture_SRV(11, transmissionDummy_))
               .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_))
               .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_))
               .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, lcBuf));
        ModelPrimBatch batch;
        batch.set = device->createBindingSet(setDesc, bindingLayout_);
        if (!batch.set) { outError = "createBindingSet failed for prim " + suffix; return false; }
        batch.lightConstants = lcBuf;
        batch.srvBc = bcHandle;
        batch.srvMr = mrHandle;
        batch.srvNormal = normalHandle;
        batch.srvCc = ccHandle;
        batch.srvOccl = occlHandle;
        batch.srvEmissive = emissiveHandle;
        for (int c = 0; c < 3; ++c) batch.emissiveFactor[c] = prim.emissiveFactor[c];
        batch.occlStrength = prim.occlStrength;
        batch.hasCcTex = prim.hasCcTex;
        batch.startIndex = primSpans[pi].firstIndex;
        batch.indexCount = primSpans[pi].indexCount;
        // M-IBL0：白模兜底（无 baseColor 贴图）时 factor 已烘进 1×1 贴图
        //（下方上传分支），batch 因子置恒等 1 防 pbr 分支 factor×texel 双重计费
        //（ECS 路径 11775 惯例同源：贴图是唯一颜色源）。有贴图 = 因子照传。
        if (prim.hasBaseColor) {
            std::memcpy(batch.baseColorFactor, prim.baseColorFactor,
                        sizeof(batch.baseColorFactor));
        } else {
            const float identity[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            std::memcpy(batch.baseColorFactor, identity, sizeof(identity));
        }
        if (prim.hasMR) {
            // 有 MR 贴图：因子照传（贴图值 × factor 双乘，spec 口径）。
            batch.metallicFactor = prim.metallicFactor;
            batch.roughnessFactor = prim.roughnessFactor;
        } else {
            // M-EXT0：factor-only 材质 MR 因子烘 1×1 贴图（下方上传分支），
            // 批因子置恒等 1 防双乘（baseColorFactor 烘贴图惯例同源；旧 dummy
            // G=255/B=0 会把 metallicFactor 压成 0——红球金属项丢失根因之二）。
            batch.metallicFactor = 1.0f;
            batch.roughnessFactor = 1.0f;
        }
        // M-EXT0：清漆层/normal 参数进批（每帧写 b1 g_ccP；normalScale=0 关）。
        batch.clearcoatFactor = prim.clearcoatFactor;
        batch.ccRoughnessFactor = prim.ccRoughnessFactor;
        batch.normalScale = prim.hasNormalTex ? prim.normalScale : 0.0f;
        batch.normalUVScale = prim.normalUVScale;
        batch.baseColorUVScale = prim.baseColorUVScale;
        std::memcpy(batch.sheenColorFactor, prim.sheenColorFactor,
                    sizeof(batch.sheenColorFactor));
        batch.sheenRoughnessFactor = prim.sheenRoughnessFactor;
        batch.transmissionFactor = prim.transmissionFactor;  // REF-T10
        batch.doubleSided = prim.doubleSided;  // Babylon：backFaceCulling=!doubleSided
        modelBatches_.push_back(batch);
        bcHandles.push_back(bcHandle);
        mrHandles.push_back(mrHandle);
        normalHandles.push_back(normalHandle);
        ccHandles.push_back(ccHandle);
        occlHandles.push_back(occlHandle);      // P0-4
        emissiveHandles.push_back(emissiveHandle);
        if (pi == 0) { prim0BaseColor = bcHandle; prim0MR = mrHandle; }
    }
    // 老 fields 指向 prim 0（既有消费者/日志语义不变）。
    texture_ = prim0BaseColor;
    mrTexture_ = prim0MR;
    lightConstants_ = modelBatches_[0].lightConstants;
    bindingSet_ = modelBatches_[0].set;
    std::memcpy(pbrBaseColorFactor_, prim0.baseColorFactor, sizeof(pbrBaseColorFactor_));
    if (!prim0.hasBaseColor) {
        // M-IBL0：白模兜底 prim0 同款恒等（factor 烘贴图，resolve 链防双重计费）。
        const float identity[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        std::memcpy(pbrBaseColorFactor_, identity, sizeof(identity));
    }
    pbrMetallicFactor_  = prim0.metallicFactor;
    pbrRoughnessFactor_ = prim0.roughnessFactor;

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
    inputLayout_ = device->createInputLayout(attrs, 3, vs_);
    if (!inputLayout_) { outError = "createInputLayout failed for model"; return false; }

    // ---- 4. 一次性上传：staging → VB/IB/Texture ----
    // NVRHI 的 writeBuffer/writeTexture 内部走 upload manager 的 staging buffer +
    // CopyBufferRegion / CopyTextureRegion（Vulkan 是 vkCmdCopyBufferToImage），
    // 并按自动 barrier 跟踪把资源转到 VertexBuffer / IndexBuffer / ShaderResource；
    // 这就是 M0.4 要「看懂」的那层转换，不需要手写 VkImageMemoryBarrier。
    nvrhi::CommandListHandle upload = device->createCommandList();
    upload->open();
    upload->beginTrackingBufferState(vertexBuffer_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(vertexBuffer_, vertices.data(), vertices.size() * sizeof(SceneVertex));
    upload->setPermanentBufferState(vertexBuffer_, nvrhi::ResourceStates::VertexBuffer);
    upload->beginTrackingBufferState(indexBuffer_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(indexBuffer_, indices.data(), indices.size() * sizeof(std::uint32_t));
    upload->setPermanentBufferState(indexBuffer_, nvrhi::ResourceStates::IndexBuffer);
    // pbr-direct：MR 贴图同一命令列表上传（线性数据，无 gamma 语义）；M7.2
    // 起 per-prim 贴图逐套上传（句柄由创建循环的 bcHandles/mrHandles 给出）。
    for (size_t pi = 0; pi < meshData.meshes.size(); ++pi) {
        const nl::core::PrimitiveMesh& prim = meshData.meshes[pi];
        // M-SC-MIP 同款（ECS 13097 惯例）：CPU 预烤整链逐级上传。writeTexture
        // 参数序 = (arraySlice, mipLevel)。baseColor sRGB 语义 gamma 正确滤波；
        // MR/normal 线性数据直接均值。1×1 兜底链长 1，写法统一。
        {
            std::vector<std::uint8_t> bc1x1;
            const std::uint8_t* bcData = prim.baseColorRGBA.data();
            std::uint32_t bcW = prim.texWidth;
            if (!prim.hasBaseColor) {
                // 烘 sRGB 编码值：shader 对 baseColor texel 统一 srgbToLinear
                // 解码一次 → 还原线性 factor。此前烘线性值被再解码一次 =
                // 双重解码（ToyCar Fabric 0.15 → 0.0196，7.7x 暗灰，绒布
                // 暗斑/整体发灰根因，2026-11-29 GPU 探针实锤）。alpha 保持
                // 线性（混合语义不经 sRGB）。
                const auto encSrgb = [](float f) -> std::uint8_t {
                    const float s = std::min(1.0f, std::max(0.0f, f));
                    const float e = (s <= 0.0031308f)
                        ? 12.92f * s
                        : 1.055f * std::pow(s, 1.0f / 2.4f) - 0.055f;
                    return static_cast<std::uint8_t>(std::lround(e * 255.0f));
                };
                const auto encLin = [](float f) -> std::uint8_t {
                    return static_cast<std::uint8_t>(std::lround(
                        std::min(1.0f, std::max(0.0f, f)) * 255.0f));
                };
                bc1x1 = {encSrgb(prim.baseColorFactor[0]), encSrgb(prim.baseColorFactor[1]),
                         encSrgb(prim.baseColorFactor[2]), encLin(prim.baseColorFactor[3])};
                bcData = bc1x1.data();
                bcW = 1;
            }
            const auto chain = buildMipChainRGBA8(bcData, bcW,
                prim.hasBaseColor ? prim.texHeight : 1, /*srgb=*/true);
            for (std::uint32_t m = 0; m < chain.size(); ++m) {
                const std::uint32_t mw = std::max(1u, bcW >> m);
                upload->writeTexture(bcHandles[pi], 0, m, chain[m].data(),
                                     static_cast<size_t>(mw) * 4u);
            }
        }
        {
            std::vector<std::uint8_t> mr1x1;
            const std::uint8_t* mrData = prim.metallicRoughnessRGBA.data();
            std::uint32_t mrW = prim.mrWidth;
            if (!prim.hasMR) {
                const auto encL = [](float f) -> std::uint8_t {
                    return static_cast<std::uint8_t>(
                        std::lround(std::min(1.0f, std::max(0.0f, f)) * 255.0f));
                };
                // G=roughness B=metallic（批因子已置恒等防双乘）。
                mr1x1 = {0u, encL(prim.roughnessFactor), encL(prim.metallicFactor), 255u};
                mrData = mr1x1.data();
                mrW = 1;
            }
            const auto chain = buildMipChainRGBA8(mrData, mrW,
                prim.hasMR ? prim.mrHeight : 1, /*srgb=*/false);
            for (std::uint32_t m = 0; m < chain.size(); ++m) {
                const std::uint32_t mw = std::max(1u, mrW >> m);
                upload->writeTexture(mrHandles[pi], 0, m, chain[m].data(),
                                     static_cast<size_t>(mw) * 4u);
            }
        }
        {
            std::vector<std::uint8_t> nt1x1;
            const std::uint8_t* ntData = prim.normalRGBA.data();
            std::uint32_t ntW = prim.normalWidth;
            if (!prim.hasNormalTex) {
                nt1x1 = {128u, 128u, 255u, 255u};   // (0.5,0.5,1) 中性兜底
                ntData = nt1x1.data();
                ntW = 1;
            }
            const auto chain = buildMipChainRGBA8(ntData, ntW,
                prim.hasNormalTex ? prim.normalHeight : 1, /*srgb=*/false);
            for (std::uint32_t m = 0; m < chain.size(); ++m) {
                const std::uint32_t mw = std::max(1u, ntW >> m);
                upload->writeTexture(normalHandles[pi], 0, m, chain[m].data(),
                                     static_cast<size_t>(mw) * 4u);
            }
        }
        // M-IBL1：clearcoatTexture 遮罩上传（线性数据，单 mip）。无贴图白兜底
        // （R=255 → 遮罩恒 1，配合 g_envP.w=0 关分支）。
        {
            const std::uint8_t ccWhite[4] = {255u, 255u, 255u, 255u};
            const std::uint8_t* ccData = prim.hasCcTex ? prim.ccRGBA.data() : ccWhite;
            // writeTexture 第 5 参是 rowPitch（每行字节数），不是总字节数——
            // 传总字节 1024×1024×4=4MB 会让 NVRHI 按 1024 行×4MB 算 staging
            // → 越界 segfault（2026-11-28 实锤 rc=139，ToyCar ccTexture 专属）。
            const size_t ccRowPitch = prim.hasCcTex
                ? static_cast<size_t>(prim.ccWidth) * 4u : 4u;
            if (ccData) {
                upload->writeTexture(ccHandles[pi], 0, 0, ccData, ccRowPitch);
            }
        }
        // P0-4：occlusion/emissive 上传（线性数据，单 mip，rowPitch 单行字节）。
        {
            const std::uint8_t occlWhite[4] = {255u, 255u, 255u, 255u};
            const std::uint8_t emisBlack[4] = {0u, 0u, 0u, 255u};
            const std::uint8_t* occlData = prim.hasOcclTex ? prim.occlRGBA.data() : occlWhite;
            const std::uint8_t* emisData = prim.hasEmissiveTex ? prim.emissiveRGBA.data() : emisBlack;
            const size_t occlRow = prim.hasOcclTex ? static_cast<size_t>(prim.occlWidth) * 4u : 4u;
            const size_t emisRow = prim.hasEmissiveTex ? static_cast<size_t>(prim.emissiveWidth) * 4u : 4u;
            upload->writeTexture(occlHandles[pi], 0, 0, occlData, occlRow);
            upload->writeTexture(emissiveHandles[pi], 0, 0, emisData, emisRow);
        }
    }
    upload->close();
    device->executeCommandList(upload);

    // M0.7：模型名与三角形数带回给 backend（DeviceInfo）→ viewer（HUD 自证）。
    modelName_ = modelFile;
    triangleCount_ = indexCount_ / 3;

    nl::core::log::infoCh("scene", "model ready: ", modelFile, " | vertices=", vertexCount,
                        " triangles=", triangleCount_, " indices=", indexCount_,
                        " | prims=", meshData.meshes.size(),
                        " | baseColor ", texWidth, "x", texHeight,
                        " | shader=", shaderSuffix);
    return true;
}

// ---- M1.3：cluster 场景。加载 .nmesh，每簇随机着色，簇窗口展开成全局索引 ----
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

    // 输入布局多一个 CLUSTERCOLOR（stride 44B）；其余三个与 SceneVertex 布局一致。
    nvrhi::VertexAttributeDesc attrs[4] = {
        nvrhi::VertexAttributeDesc().setName("POSITION")
            .setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(0)
            .setBufferIndex(0).setElementStride(sizeof(ClusterVertex)),
        nvrhi::VertexAttributeDesc().setName("NORMAL")
            .setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(12)
            .setBufferIndex(0).setElementStride(sizeof(ClusterVertex)),
        nvrhi::VertexAttributeDesc().setName("TEXCOORD")
            .setFormat(nvrhi::Format::RG32_FLOAT).setOffset(24)
            .setBufferIndex(0).setElementStride(sizeof(ClusterVertex)),
        nvrhi::VertexAttributeDesc().setName("CLUSTERCOLOR")
            .setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(32)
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
// M-WAT1：默认波形表（osgw 式显式数组；ω = √(g·k) 深水色散，确定性常量，
// 任务书 §9b 口径：波向/振幅/波长/陡度 CPU 侧单源）。unused 波 amp=0 恒零贡献。
static const WaterWaveParams kWaterWaves[8] = {
    {{ 1.000f,  0.000f}, 0.140f, 9.0f, 0.28f},
    {{ 0.454f,  0.891f}, 0.090f, 5.2f, 0.30f},
    {{ 0.755f, -0.656f}, 0.060f, 3.1f, 0.32f},
    {{-0.342f,  0.940f}, 0.035f, 1.9f, 0.30f},
    {{ 0.906f,  0.423f}, 0.020f, 1.2f, 0.26f},
    {{-0.866f,  0.500f}, 0.012f, 0.8f, 0.20f},
    {{ 0.174f,  0.985f}, 0.008f, 0.55f, 0.15f},
    {{ 0.966f, -0.259f}, 0.005f, 0.40f, 0.10f},
};
static const float kWaterBaseColor[3] = {0.05f, 0.23f, 0.30f};  // 深水基色（线性）
static constexpr float kWaterAmbient = 0.35f;
static constexpr float kWaterSpecPow = 180.0f;
static constexpr float kWaterSpecGain = 0.9f;
// M-WAT2（拍板 Q-WA7=A）：折射/吸收/泡沫参数。吸收口径：红光衰减最快
//（0.45/m）→ 厚处偏蓝绿（Beer-Lambert 单调渐变，WATER-PLAN §6.2 验收）；
// 缺省厚度 = bilateral 无邻居（水面中心）fallback。
static constexpr float kWaterIor = 1.333f;
static constexpr float kWaterRefractStrength = 0.45f;
static constexpr float kWaterFoamThreshold = 0.62f;
static constexpr float kWaterFoamGain = 0.85f;
static const float kWaterAbsorb[3] = {0.45f, 0.16f, 0.08f};
static constexpr float kWaterThickMeters = 4.0f;   // M-WAT2：深水 fallback 厚度（bilateral 无邻居时）
// M-WAT2 池底平面参数（解析折射消费；与 initCull 池底网格生成共用口径）。
// 池底在 vis 中被水面深度遮挡 → 方案 A copy 无水后内容 → composite 内对折射
// 光线做 ray-plane 解析求交直接采池底贴图（WATER-PLAN §9c 实现注记）。
static constexpr float kWaterFloorY = -1.5f;
static constexpr float kWaterFloorHalf = 26.0f;
// M-WAT3（拍板 A+B）：岸线软化 + 岸线泡沫。fadeDist = 径向差淡出距离（UE
// DistanceToNearestSurface 同构）；shoreFoam = diff 窄带白沫（UE WaterBody
// 岸线泡沫同构）。复用 bilateral 邻域 diff，零新 pass/零新资源。
static constexpr float kWaterFadeDist = 2.2f;     // 平坦池底 diff~1.5m → fade~0.7 交界可见过渡
static constexpr float kWaterShoreFoamDist = 2.5f; // 需 > 池深视线差 1.5m，窄带才打开
static constexpr float kWaterShoreFoamGain = 1.0f;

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
    std::vector<float> vertexPool;                 // 8 float/顶点，跨链连续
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

        // vertexPool：整份 nm.vertices 展平成 float（8 float/顶点，与 MeshVertex 布局一致）。
        // 簇 m 的顶点在池里的起址 = meshlet.vertexOffset（不重排，局部索引直接加偏移即得全局）。
        // 11-24 多链黑洞修复：vertexPool 是跨链拼接的全局池，但 meshlet.vertexOffset
        // 是链内局部号（每链从 0 起）。链 0 局部==全局恰好没事，链 1+ 的簇全去池头
        // 错拿链 0 顶点 → 几何变垃圾坐标整链不可见（gz-drive 三链 city 链蒸发案）。
        // 与 initDag「顶点/簇/组基址跨链累计」同口径：链基址 = 本链顶点入池前的池长。
        const std::uint32_t chainVertexBase =
            static_cast<std::uint32_t>(vertexPool.size() / 8u);
        vertexPool.reserve(vertexPool.size() + nm.vertices.size() * 8);
        for (const auto& mv : nm.vertices) {
            vertexPool.push_back(mv.pos[0]); vertexPool.push_back(mv.pos[1]); vertexPool.push_back(mv.pos[2]);
            vertexPool.push_back(mv.normal[0]); vertexPool.push_back(mv.normal[1]); vertexPool.push_back(mv.normal[2]);
            vertexPool.push_back(mv.uv[0]); vertexPool.push_back(mv.uv[1]);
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
                static_cast<std::uint32_t>(vertexPool.size() / 8u);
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
                        vertexPool.push_back(0.0f);     // uv（水体分支不消费）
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
                    static_cast<std::uint32_t>(vertexPool.size() / 8u);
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
                            vertexPool.push_back(xs[i2] * 0.25f);   // uv 世界缩放（贴图重复）
                            vertexPool.push_back(zs[j] * 0.25f);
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
                                   mv.uv[0], mv.uv[1]});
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
        wcDesc.byteSize = 352;   // M-WAT3：336 → 352（wcH 岸线软化/泡沫参数）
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

// ---- M8.0（S8.0）：BLAS 预建（S8-PLAN；NVRHI 签名见该文件预研 §1 速查表）----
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

// M-GIV2a 验收证据：copy 提交两帧后一次性 map（pollTlasProbe 同窗口纪律）。
//   activeCount > 0 = compact 原子追加真跑（GPU 执行实锤）；
//   lumDeltaMax > 0 = 自适应 blend 分支真写（首帧 blend old=0/amt=1 →
//   delta = lum(new) > 0，1/8 lerp 递推非零）。
// 任一为零 = deviceError（进 regression deviceErrors 断账）。像素阶梯在收敛
// 稳态下原理性不分辨新旧链（四件套是收敛动力学优化，固定点不变）→ 执行
// 证据走回读，语义正确性走 gi-tools CPU selftest。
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

// ============================================================================
// M8.2（S8.2）：Ray Query 调试射线闭环（S8-PLAN M8.2 t1~t3）
// compute 每像素从相机发 1 条射线打 TLAS（bevy_solari trace_ray 口径：TMin
// 0.001 / mask 0xFF / FORCE_OPAQUE），命中距离灰度或 instanceId+triangleId
// 伪彩两档调试，写 RGBA32_FLOAT UAV 目标后全屏呈现。射线可视化与光栅化场景
// 深度吻合 = S8 验收（同一 viewProj、同一 TLAS 实例 transform）。
// ============================================================================

// ============================================================================
// M9.0 T5：present 初始化 / 呈现从 initRt 抽出，供 rt 与 shadow 两条链共用。
// shadow 走 initVisbuf(pulling)（initCull 链，无 TLAS），不调 initRt，但需要
// 同一张 rtTarget_ (RGBA32_FLOAT) 与 psRtPresent 把 compute 结果呈现进 framebuffer。
// 本组函数不碰 TLAS / BLAS / rtComputeSet_，只管 shader + 呈现 layout / PSO。
// 纯结构重构：M8.2 的资源格式、BindingSet 内容、帧内顺序与画面语义一字未改。
// ============================================================================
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
    // M-NL0/M-NL1：tonemap set 无条件绑 BloomConstants（b2）——volatile CB 必须
    // 在绑定前每帧全量写（未写先绑 = NVRHI validation error，M-NL0 教训）。
    // 32B = {threshold, bloomWeight, 1/halfW, 1/halfH} + {godraysWeight, 0,0,0}；
    // 旗标关 = 权重 0 → psTonemap 复合 IEEE 恒等（bytes 保形）。
    {
        const float halfW = (t0W_ > 0) ? 1.0f / static_cast<float>((t0W_ + 1u) / 2u) : 0.0f;
        const float halfH = (t0H_ > 0) ? 1.0f / static_cast<float>((t0H_ + 1u) / 2u) : 0.0f;
        const float bc[8] = {
            bloomThreshold_, bloomEnable_ ? bloomWeight_ : 0.0f,
            bloomEnable_ ? halfW : 0.0f, bloomEnable_ ? halfH : 0.0f,
            (godraysEnable_ && godLightVisible_) ? godraysWeight_ : 0.0f,
            0.0f, 0.0f, 0.0f};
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

// ============================================================================
// M9.0（S9）：--mode shadow —— compute 直光对照路径（Q4 方案 A，无阴影射线）。
// 复用面（副作用处置见 S9-PLAN「复用决策」表）：
//   * initVisbuf(pulling=true)：M7.1/7.2 全套 vis + 材质资源（槽位同源）
//   * initRtPresent：M8.2 的 vs/ps 呈现骨架 + rtPresentLayout_
//   * rtTarget_ (RGBA32_FLOAT)：M8.2 已有成员，不新建任何 GBuffer 资源
// 独立面：direct.cs compute 管线 + 自己的单一 BindingSet（§2.7），与 rt 链的
// rtComputeSet_（依赖 TLAS）完全隔离。
// ============================================================================
bool Scene::initShadow(nvrhi::IDevice* device, const char* shaderSuffix,
                       const char* vsEntry, const char* psEntry,
                       const char* nmeshFile, std::string& outError) {
    if (!initVisbuf(device, shaderSuffix, vsEntry, psEntry, nmeshFile,
                    /*pulling=*/true, outError)) return false;
    shadow_ = true;

    // T5 前置重构已把 present 从 initRt 拆出：这里只建 shader + layout，
    // 不碰 BLAS / TLAS / rtComputeSet_。
    if (!initRtPresent(device, shaderSuffix, outError)) return false;

    const std::string csPath = nl::core::paths::shaderDir() + "/direct.cs." + shaderSuffix;
    std::vector<std::uint8_t> blob;
    if (!readFileBytes(csPath.c_str(), blob)) {
        outError = "failed to load direct.cs (" + std::string(shaderSuffix) +
                   ") from " + nl::core::paths::shaderDir();
        return false;
    }
    nvrhi::ShaderDesc desc;
    desc.setShaderType(nvrhi::ShaderType::Compute).setEntryName("main");
    csDirect_ = device->createShader(desc, blob.data(), blob.size());
    if (!csDirect_) { outError = "createShader failed for direct.cs"; return false; }

    // M15.1：csDirectVsm（direct.csvsm）——--vsm 直光 pass 专用 blob。拆双入口
    // （2026-11-13 用户拍板 B）：纯净 csDirect blob 与 s9 冻结基线 bytes 一致，
    // VSM 查表代码（b6/t14/t15）隔离进 csvsm，重编译扰动不再波及关闭帧。
    const std::string csvsmPath = nl::core::paths::shaderDir() + "/direct.csvsm." + shaderSuffix;
    std::vector<std::uint8_t> csvsmBlob;
    if (!readFileBytes(csvsmPath.c_str(), csvsmBlob)) {
        outError = "failed to load direct.csvsm (" + std::string(shaderSuffix) +
                   ") from " + nl::core::paths::shaderDir();
        return false;
    }
    csDirectVsm_ = device->createShader(desc, csvsmBlob.data(), csvsmBlob.size());
    if (!csDirectVsm_) { outError = "createShader failed for direct.csvsm"; return false; }

    // b3 DirectConstants（64B）：g_clearColor（16B）+ g_shadowParams（16B：bias/tMax）
    // + M-WEA2 雾 2×float4（fogA: density/height，fogB: rgb 雾色），
    // 每帧全量覆写（volatile CB 纪律）。
    nvrhi::BufferDesc dcDesc;
    dcDesc.byteSize = 64;
    dcDesc.isConstantBuffer = true;
    dcDesc.isVolatile = true;
    dcDesc.maxVersions = 16;
    dcDesc.debugName = "DirectConstants";
    directConstants_ = device->createBuffer(dcDesc);
    if (!directConstants_) { outError = "createBuffer failed for direct constants"; return false; }

    // §2.7 单一 BindingSet：共用 resolve 槽位表 + b3 清屏色 + u0 输出 + t13 TLAS。
    // t13 = RayTracingAccelStruct（M9.1 阴影射线，照 rtComputeLayout_ 写法；t0..t12
    // 已被 resolve 槽位表占用，TLAS 落 t13 不冲突）。
    // M15.1 拆双入口（拍板 B）：纯净 csDirect 的 layout 恢复 s9 时代（不含
    // b6/t14/t15）；VSM 三槽归 directVsmLayout_（csDirectVsm 专用）。
    if (!ensureVsmTargets(device, nmeshFile, shaderSuffix, outError)) return false;
    nvrhi::BindingLayoutDesc cDesc;
    addResolveLayoutItems(cDesc);
    cDesc.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(3))
         .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(7))   // M-WAT1：水体 CB 恒绑（DX12 漏槽 = PSO 建败）
         .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0))
         .addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(13));
    directComputeLayout_ = device->createBindingLayout(cDesc);
    if (!directComputeLayout_) {
        outError = "createBindingLayout failed for direct compute"; return false;
    }
    nvrhi::BindingLayoutDesc cvDesc;
    addResolveLayoutItems(cvDesc);
    cvDesc.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(3))
          .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(7))   // M-WAT1 恒绑
          .addItem(nvrhi::BindingLayoutItem::Texture_UAV(0))
          .addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(13))
          .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(6))
          .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(14))
          .addItem(nvrhi::BindingLayoutItem::Texture_SRV(15));
    directVsmLayout_ = device->createBindingLayout(cvDesc);
    if (!directVsmLayout_) {
        outError = "createBindingLayout failed for direct vsm compute"; return false;
    }
    {
        nvrhi::ComputePipelineDesc cpDesc;
        cpDesc.setComputeShader(csDirect_).addBindingLayout(directComputeLayout_);
        directPSO_ = device->createComputePipeline(cpDesc);
    }
    if (!directPSO_) { outError = "createComputePipeline failed for direct"; return false; }
    {
        nvrhi::ComputePipelineDesc cpDesc;
        cpDesc.setComputeShader(csDirectVsm_).addBindingLayout(directVsmLayout_);
        directVsmPSO_ = device->createComputePipeline(cpDesc);
    }
    if (!directVsmPSO_) { outError = "createComputePipeline failed for direct vsm"; return false; }

    // M9.1：TLAS 在 init 链 initTlas 已建（log 顺序 blas→tlas→本行可证），故此处
    // tlasReady_ 已定；如实反映射线是否接通，避免 review 误读为 M9.0 无射线口径。
    nl::core::log::infoCh("scene", "shadow scene ready (compute direct lighting",
                        tlasReady_ ? ", 1 shadow ray/pixel via TLAS)" :
                                        ", shadow rays disabled: no TLAS)",
                        " | shader=", shaderSuffix);
    return true;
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

// T0：backend 把 scene 深度（depth_，D32 keepInitialState）注入 Scene——离屏 HDR
// framebuffer 的 depth attachment 直接复用它。场景深度留在 overlay 深度测试的
// 原位（pre-T0 语义），后端 resize 重建 depth_ 后必须重新调用（本函数置空
// hdrSceneFb_，下一帧 ensureRtTargets 按新深度整组重建）。
void Scene::setSharedDepth(nvrhi::ITexture* depth) {
    if (t0Depth_.Get() == depth) return;
    t0Depth_ = depth;
    hdrSceneFb_ = nullptr;   // 强制 ensureRtTargets 重建（闸条件含 hdrSceneFb_）
}

bool Scene::ensureRtTargets(nvrhi::IDevice* device, float viewportW, float viewportH,
                            std::string& outError) {
    const std::uint32_t w = static_cast<std::uint32_t>(viewportW + 0.5f);
    const std::uint32_t h = static_cast<std::uint32_t>(viewportH + 0.5f);
    if (w == 0 || h == 0) { outError = "rt: zero viewport"; return false; }
    // hdrSceneFb_ 在闸内：setSharedDepth 换深度句柄时置空 fb → 强制整组重建
    //（resize / 后端深度重建路径）。
    if (rtTarget_ && hdrSceneFb_ && rtW_ == w && rtH_ == h) return true;
    rtW_ = w;
    rtH_ = h;

    // M-NL1：sampler_ 懒建兜底——tonemap set 无条件绑 s0（bloom/godrays 复合采样），
    // scene 光栅路径此前不建 sampler（probe/rt 各 init 自建），首帧建 set 时为 null
    // → NVRHI「Null resource bindings are not allowed for samplers」。各 init 已建
    // 时守卫跳过（同型复用先例）。
    if (!sampler_) {
        nvrhi::SamplerDesc sDesc;
        sDesc.setAllFilters(true).setAllAddressModes(nvrhi::SamplerAddressMode::Wrap);
        sampler_ = device->createSampler(sDesc);
        if (!sampler_) { outError = "createSampler failed for post-chain"; return false; }
    }

    // 调试目标：RGBA32_FLOAT 全尺寸单 mip（DX12 typed UAV store / Vulkan mandatory
    // storage image 双后端安全）。initialState=UnorderedAccess + keepInitialState：
    // 每帧命令列表开头自动回到 UAV 态，呈现 SRV 转换由状态跟踪插 barrier
    //（hiz 金字塔 ShaderResource 初始态同款模式）。
    nvrhi::TextureDesc tDesc;
    tDesc.width = rtW_;
    tDesc.height = rtH_;
    tDesc.format = nvrhi::Format::RGBA32_FLOAT;
    tDesc.isUAV = true;
    tDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
    tDesc.keepInitialState = true;
    tDesc.debugName = "RtDebugTarget";
    rtTarget_ = device->createTexture(tDesc);
    if (!rtTarget_) { outError = "createTexture failed for rt target"; return false; }

    // T0（共享 temporal / post-chain 基建，决策 A + UE 口径）：离屏 HDR + velocity +
    // history ping-pong。随视口尺寸懒建；ping-pong 与 hdrSceneColor_ 不设 permanent，
    // 逐帧 beginTrackingTextureState 切换 RenderTarget↔ShaderResource（§2.15/§2.19）。
    // velocity_ / history0_1_ 在 T0 仅建纹理（T3 写 velocity、T4 用 history；S10/S12 消费）。
    t0W_ = w; t0H_ = h;
    {
        nvrhi::TextureDesc d;
        d.width = w; d.height = h;
        d.format = nvrhi::Format::RGBA32_FLOAT;   // 离屏 HDR 场景色：FP32 往返零量化——任意浮点管线只有 FP32 中间格式才字节精确（16F 在 8-bit 半步边界翻转，实测 5346px/±1）
        d.isRenderTarget = true;
        // M10.2：isUAV 开——csGatherCompose 同纹理 SRV 读 + UAV RMW 写（每线程
        // 只碰自己 texel；NVRHI validation 对 UAV 绑定硬查 isUAV flag，M10.2
        // 实锤）。flag 只影响资源创建，格式/内容不变——既有用例 bytes 保形。
        d.isUAV = true;
        // 创建态 = SRV（shadowMap 同款）：与帧首 beginTrackingTextureState 声明的
        // 「上一帧末态 SRV」对齐，否则首帧 DX12 debug layer 报 COMMON/SRV 布局错位。
        d.initialState = nvrhi::ResourceStates::ShaderResource;
        d.keepInitialState = true;
        // DX12 debug layer：clear 前资源必须带 clear value，否则 perf 警告计入
        // deviceErrors（shadowMap 同款纪律）；运行期 clear 色仍按帧传参。
        d.setClearValue(nvrhi::Color(0.f, 0.f, 0.f, 1.f));
        d.debugName = "HdrSceneColor";
        hdrSceneColor_ = device->createTexture(d);
        if (!hdrSceneColor_) { outError = "createTexture failed for hdrSceneColor"; return false; }
    }
    // REF-T10：透射背景副本（同格式同尺寸单 mip；copyTexture 从 hdrSceneColor_
    // 拷不透明场景色，透射 prim 采样它得到 see-through）。与 waterBg_ 同款
    // 「SceneWithoutTransmission」思路；仅 --model 带 transmission 材质时才填。
    {
        nvrhi::TextureDesc d;
        d.width = w; d.height = h;
        d.format = nvrhi::Format::RGBA32_FLOAT;
        d.isUAV = true;   // copyTexture 目标需要 CopyDest 能力，isUAV 保险
        d.initialState = nvrhi::ResourceStates::ShaderResource;
        d.keepInitialState = true;
        d.debugName = "TransmissionBg";
        transmissionBg_ = device->createTexture(d);
        if (!transmissionBg_) { outError = "createTexture failed for transmissionBg"; return false; }
        // REF-T10：真纹理就绪 → 把 model 绑定集 t10 从 dummy 换真句柄
        //（init/setEnvFile 期 transmissionBg_ 尚 null，只能先绑 dummy）。
        // resize 整组重建时同样走到这里，句柄自动更新。
        rebuildModelBindingSets(device);
    }
    {
        nvrhi::FramebufferDesc fb;
        fb.addColorAttachment(hdrSceneColor_);   // 仅含 hdrSceneColor_（blit 写点，无 depth）
        hdrColorFb_ = device->createFramebuffer(fb);
        if (!hdrColorFb_) { outError = "createFramebuffer failed for hdrColorFb"; return false; }
    }
    {
        nvrhi::TextureDesc d;
        d.width = w; d.height = h;
        d.format = nvrhi::Format::RG16_FLOAT;     // 独立 velocity（bevy 口径，比 Carrot 打包省 4×）
        d.isRenderTarget = true;
        // GIV2b velocity prepass：isUAV 开——csCityVelocity compute 以 UAV 写
        // velocity（NVRHI validation 对 UAV 绑定硬查 isUAV flag，M10.2 同款实
        // 锤）。hdrSceneColor_ 同款组合（RT+UAV+keepInitialState，每帧
        // SRV→UAV→SRV 实跑过）：flag 只影响资源创建，格式/内容不变——probe
        // raster prepass 与 filter 消费用例 bytes 保形。
        d.isUAV = true;
        // 创建态 = SRV + keepInitialState（hdrSceneColor_ 同款）：与 probe 帧首
        // beginTracking 声明的「上一帧末态 SRV」对齐，否则首帧 DX12 ECL 校验
        // fail（barrier 起点 SRV ≠ 实际 COMMON）。clear value 同理必须匹配。
        d.initialState = nvrhi::ResourceStates::ShaderResource;
        d.keepInitialState = true;
        d.setClearValue(nvrhi::Color(0.f, 0.f, 0.f, 0.f));
        d.debugName = "Velocity";
        velocity_ = device->createTexture(d);
        if (!velocity_) { outError = "createTexture failed for velocity"; return false; }
    }
    {
        nvrhi::TextureDesc d;
        d.width = w; d.height = h;
        d.format = nvrhi::Format::RGBA32_FLOAT;   // history ping-pong（FP32 同款：S12 时间累积精度 + 字节保形）
        d.isRenderTarget = true;
        // S12 M12.0：T0 至今零消费，本里程碑首次读写 → 补齐 UAV flag 与创建态
        //（gatherLinear_ 同款：initialState=SRV + **不设 keepInitialState**，
        // 逐帧 beginTrackingTextureState 如实声明上一帧末态（§2.15/§2.19））。
        // ⚠️ keepInitialState=true 会把资源锁成 permanent SRV，UAV/SRV ping-pong
        // 的跨帧 barrier 会被 DX12 ECL 判布局不符（M12.0 实跑实锤，勿顺手加回）。
        // rgb = 累积 GI，a = 已累积帧数；两张都作为 SRV/UAV 交替使用，不设 permanent。
        d.isUAV = true;
        d.initialState = nvrhi::ResourceStates::ShaderResource;
        d.setClearValue(nvrhi::Color(0.f, 0.f, 0.f, 0.f));
        d.debugName = "History0";
        history0_ = device->createTexture(d);
        d.debugName = "History1";
        history1_ = device->createTexture(d);
        if (!history0_ || !history1_) { outError = "createTexture failed for history"; return false; }
    }
    // T0 T2：离屏场景深度（D32）+ 含 depth 的 hdrSceneFb_（场景主 pass 渲点）。
    // depth 不设 permanent/keepInitialState，逐帧 beginTracking（§2.15/§2.19）。
    // T0：深度复用 backend depth_（setSharedDepth 注入，keepInitialState=DepthWrite
    // 永驻态、后端每帧先清屏）——overlay（dbgLines/particles）在 tonemap 后仍对
    // backend depth_ 做深度测试，场景深度必须留在原处，否则遮挡全失效（gl5/
    // drive-m3 全量闸实测）。不再自建 t0Depth_。
    if (!t0Depth_) {
        outError = "t0: shared scene depth not set (backend must call setSharedDepth)";
        return false;
    }
    {
        nvrhi::FramebufferDesc fb;
        fb.addColorAttachment(hdrSceneColor_);
        fb.setDepthAttachment(t0Depth_);
        hdrSceneFb_ = device->createFramebuffer(fb);
        if (!hdrSceneFb_) { outError = "createFramebuffer failed for hdrSceneFb"; return false; }
    }

    // M-NL0：bloom 半分辨率 ping-pong（RGBA16_FLOAT——模糊中间值，无 FP32 往返
    // 保形需求；不进 bytes 基线往返链）。创建态 SRV + keepInitialState（hdr 同款，
    // 与帧首 beginTracking 声明的上帧末态对齐，否则首帧 DX12 ECL 布局错位）。
    // 旗标关 = 全帧零绑定零状态变化（常驻 SRV），渲染路径零扰动。
    {
        const std::uint32_t bw = (w + 1u) / 2u;
        const std::uint32_t bh = (h + 1u) / 2u;
        nvrhi::TextureDesc bd;
        bd.width = bw; bd.height = bh;
        bd.format = nvrhi::Format::RGBA16_FLOAT;
        bd.isRenderTarget = true;
        bd.initialState = nvrhi::ResourceStates::ShaderResource;
        bd.keepInitialState = true;
        bd.setClearValue(nvrhi::Color(0.f, 0.f, 0.f, 1.f));
        bd.debugName = "BloomA";
        bloomA_ = device->createTexture(bd);
        bd.debugName = "BloomB";
        bloomB_ = device->createTexture(bd);
        if (!bloomA_ || !bloomB_) { outError = "createTexture failed for bloom"; return false; }
        nvrhi::FramebufferDesc fa;
        fa.addColorAttachment(bloomA_);
        bloomFbA_ = device->createFramebuffer(fa);
        nvrhi::FramebufferDesc fbB;
        fbB.addColorAttachment(bloomB_);
        bloomFbB_ = device->createFramebuffer(fbB);
        if (!bloomFbA_ || !bloomFbB_) { outError = "createFramebuffer failed for bloom"; return false; }
    }

    // M-NL1：godrays 纹理（无条件建——tonemap set 无条件绑 godAccum_ t3，
    // 旗标关也要资源在位；旗标关 = 全帧零状态变化 + 复合权重 0，保形同 bloom）。
    // mask = R8_UNORM（0/1 二值遮挡）；accum = RGBA16F（radial 累积 >1）；深度 =
    // D32 半分辨率（quad 写光源 NDC z，几何 LESS 区分前后）。
    {
        const std::uint32_t gw = (w + 1u) / 2u;
        const std::uint32_t gh = (h + 1u) / 2u;
        nvrhi::TextureDesc md;
        md.width = gw; md.height = gh;
        md.isRenderTarget = true;
        md.initialState = nvrhi::ResourceStates::ShaderResource;
        md.keepInitialState = true;
        md.format = nvrhi::Format::R8_UNORM;
        md.setClearValue(nvrhi::Color(0.f, 0.f, 0.f, 0.f));
        md.debugName = "GodraysMask";
        godMask_ = device->createTexture(md);
        md.format = nvrhi::Format::RGBA16_FLOAT;
        md.setClearValue(nvrhi::Color(0.f, 0.f, 0.f, 1.f));
        md.debugName = "GodraysAccum";
        godAccum_ = device->createTexture(md);
        nvrhi::TextureDesc gd;
        gd.width = gw; gd.height = gh;
        gd.format = nvrhi::Format::D32;
        gd.isRenderTarget = true;
        gd.initialState = nvrhi::ResourceStates::DepthWrite;
        gd.keepInitialState = true;
        gd.debugName = "GodraysDepth";
        godDepth_ = device->createTexture(gd);
        if (!godMask_ || !godAccum_ || !godDepth_) {
            outError = "createTexture failed for godrays";
            return false;
        }
        nvrhi::FramebufferDesc gf;
        gf.addColorAttachment(godMask_);
        gf.setDepthAttachment(godDepth_);
        godMaskFb_ = device->createFramebuffer(gf);
        nvrhi::FramebufferDesc ga;
        ga.addColorAttachment(godAccum_);
        godAccumFb_ = device->createFramebuffer(ga);
        if (!godMaskFb_ || !godAccumFb_) { outError = "createFramebuffer failed for godrays"; return false; }
    }

    // T0：raster 主路径不经 initRtPresent（那是 rt/shadow 的 init）——blit/tonemap
    // 的 shader 与 layout 在此懒建（rt/shadow 已建时 null 守卫跳过；SPIR-V 恒 main、
    // DX12 忽略 entryName，§2.4/§2.5）。raster 只用 tonemap（场景直渲 hdrSceneColor_），
    // blit 系一并备好供 rt/shadow 复用。
    if (!vsRtPresent_ || !psBlitToHdr_ || !psTonemap_ ||
        !psBloomExtract_ || !psBloomBlurH_ || !psBloomBlurV_ ||
        !psGodraysBlack_ || !vsGodraysQuad_ || !psGodraysQuad_ || !vsGodraysFull_ || !psGodraysRadial_) {
        nvrhi::ShaderDesc t0sdesc;
        auto loadT0Shader = [&](const char* artifact, nvrhi::ShaderType type,
                                nvrhi::ShaderHandle& out) -> bool {
            const std::string path = nl::core::paths::shaderDir() + "/rt." +
                                     artifact + "." + shaderSuffix_;
            std::vector<std::uint8_t> blob;
            if (!readFileBytes(path.c_str(), blob)) return false;
            t0sdesc.setShaderType(type).setEntryName("main");
            out = device->createShader(t0sdesc, blob.data(), blob.size());
            return out != nullptr;
        };
        if (!loadT0Shader("vsrtpresent", nvrhi::ShaderType::Vertex, vsRtPresent_) ||
            !loadT0Shader("psblittohdr", nvrhi::ShaderType::Pixel, psBlitToHdr_) ||
            !loadT0Shader("pstonemap", nvrhi::ShaderType::Pixel, psTonemap_) ||
            // M-NL0：bloom 三入口（artifact 名 = rt.psbloomextract/psbloomblurh/psbloomblurv）
            !loadT0Shader("psbloomextract", nvrhi::ShaderType::Pixel, psBloomExtract_) ||
            !loadT0Shader("psbloomblurh", nvrhi::ShaderType::Pixel, psBloomBlurH_) ||
            !loadT0Shader("psbloomblurv", nvrhi::ShaderType::Pixel, psBloomBlurV_)) {
            outError = "failed to load T0 blit/tonemap/bloom shaders";
            return false;
        }
        // M-NL1：godrays 五入口（独立文件 godrays.slang；黑 PS 与 model.slang
        // vsShadow 在 PSO 层配对，签名仅 SV_Position）。
        auto loadGodShader = [&](const char* artifact, nvrhi::ShaderType type,
                                 nvrhi::ShaderHandle& out) -> bool {
            const std::string path = nl::core::paths::shaderDir() + "/godrays." +
                                     artifact + "." + shaderSuffix_;
            std::vector<std::uint8_t> blob;
            if (!readFileBytes(path.c_str(), blob)) return false;
            nvrhi::ShaderDesc gsdesc;
            gsdesc.setShaderType(type).setEntryName("main");
            out = device->createShader(gsdesc, blob.data(), blob.size());
            return out != nullptr;
        };
        if (!loadGodShader("psgodraysblack", nvrhi::ShaderType::Pixel, psGodraysBlack_) ||
            !loadGodShader("vsgodraysquad", nvrhi::ShaderType::Vertex, vsGodraysQuad_) ||
            !loadGodShader("psgodraysquad", nvrhi::ShaderType::Pixel, psGodraysQuad_) ||
            !loadGodShader("vsgodraysfull", nvrhi::ShaderType::Vertex, vsGodraysFull_) ||
            !loadGodShader("psgodraysradial", nvrhi::ShaderType::Pixel, psGodraysRadial_)) {
            outError = "failed to load godrays shaders";
            return false;
        }
    }
    if (!blitLayout_ || !tonemapLayout_) {
        nvrhi::BindingLayoutDesc t0LayoutDesc;
        t0LayoutDesc.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0));
        blitLayout_ = device->createBindingLayout(t0LayoutDesc);
        // M-NL0：tonemap 扩 t2（bloomA_ 复合）+ b2（BloomConstants）+ s0（复合采样），
        // M15.0 扩槽先例；布局与 psTonemap 静态引用（t0/t2/b2/s0）严格对齐。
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
    }
    // M-NL0：bloom 布局 + volatile CB（refConstants_ 同款 16B）。
    // 布局与 shader 静态引用严格对齐（DX12 root sig 全绑定校验，漏槽 = PSO 失败
    //——M15.0 实锤；extract 引 t0/b2、blur 引 t2/b2/s0、tonemap 引 t0/t2/b2/s0）。
    if (!bloomLayout_ || !bloomExtractLayout_) {
        nvrhi::BindingLayoutDesc beLayoutDesc;
        beLayoutDesc.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(2));
        bloomExtractLayout_ = device->createBindingLayout(beLayoutDesc);
        nvrhi::BindingLayoutDesc bLayoutDesc;
        bLayoutDesc.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(2))
            .addItem(nvrhi::BindingLayoutItem::Sampler(0));
        bloomLayout_ = device->createBindingLayout(bLayoutDesc);
        if (!bloomLayout_ || !bloomExtractLayout_) {
            outError = "createBindingLayout failed for bloom";
            return false;
        }
    }
    if (!bloomConstants_) {
        nvrhi::BufferDesc bcDesc;
        // M-NL1：16→32B（g_bloom + g_gr 两 float4；CPU 每帧全量写 32B，铁律
        // 「分配 ≥ 声明」——dxc 反汇编 cbuffer Size = 32 对齐）。
        bcDesc.byteSize = 32;
        bcDesc.isConstantBuffer = true;
        bcDesc.isVolatile = true;
        bcDesc.maxVersions = 16;
        bcDesc.debugName = "BloomConstants";
        bloomConstants_ = device->createBuffer(bcDesc);
        if (!bloomConstants_) { outError = "createBuffer failed for bloom constants"; return false; }
    }

    // M-NL1：godrays 布局 + volatile CB（64B = 4×float4）。quad 引 b0；radial 引
    // b0/t0/s0——布局与 shader 静态引用严格对齐（M15.0 漏槽铁律）；occl 几何
    // pass 复用 shadowBindingLayout_（b0/t5）与 batch.shadowSet，不另建。
    if (!godQuadLayout_ || !godRadialLayout_) {
        nvrhi::BindingLayoutDesc gqLayoutDesc;
        gqLayoutDesc.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0));
        godQuadLayout_ = device->createBindingLayout(gqLayoutDesc);
        nvrhi::BindingLayoutDesc grLayoutDesc;
        grLayoutDesc.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(0));
        godRadialLayout_ = device->createBindingLayout(grLayoutDesc);
        if (!godQuadLayout_ || !godRadialLayout_) {
            outError = "createBindingLayout failed for godrays";
            return false;
        }
    }
    if (!godCB_) {
        nvrhi::BufferDesc gcDesc;
        gcDesc.byteSize = 64;
        gcDesc.isConstantBuffer = true;
        gcDesc.isVolatile = true;
        gcDesc.maxVersions = 16;
        gcDesc.debugName = "GodraysConstants";
        godCB_ = device->createBuffer(gcDesc);
        if (!godCB_) { outError = "createBuffer failed for godrays constants"; return false; }
    }

    // M9.0 T5：compute set 依赖 tlas_（M8.1 每帧 rebuild 的同一对象），只有 rt
    // 链有 TLAS；shadow 走 initVisbuf 时不能在这里建。置空让 drawRt 在
    // tlasReady_ 之后按当前 rtTarget_ 懒建——帧内顺序与改动前一致。
    rtComputeSet_ = nullptr;

    // 呈现 set（SRV 纹理重建后同步重建）——rt/shadow 链专用；raster 模式无
    // rtPresentLayout_（initRtPresent 未跑），跳过（呈现走 tonemapSet_）。
    if (rtPresentLayout_) {
        nvrhi::BindingSetDesc pd;
        pd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, rtTarget_));
        rtPresentSet_ = device->createBindingSet(pd, rtPresentLayout_);
        if (!rtPresentSet_) { outError = "createBindingSet failed for rt present set"; return false; }
    }

    // T0：blit set（t0 = rtTarget_ SRV，写进 hdrSceneColor_）；tonemap set（t0 =
    // hdrSceneColor_ SRV，写 swapchain）。每 pass 单一 BindingSet（§2.7），随纹理重建。
    {
        nvrhi::BindingSetDesc bd;
        bd.addItem(nvrhi::BindingSetItem::Texture_SRV(0, rtTarget_));
        blitSet_ = device->createBindingSet(bd, blitLayout_);
    }
    if (!blitSet_) { outError = "createBindingSet failed for T0 blit"; return false; }
    {
        // M-NL0：tonemap set 扩 t2 = bloomA_（复合源）+ b2 = BloomConstants
        //（M15.0 无条件扩槽先例；旗标关时权重 0，采样结果 ×0 不改像素）。
        // M-NL1：+t3 = godAccum_（godrays 复合源，同款无条件绑定 + 权重 0 保形）。
        nvrhi::BindingSetDesc td;
        td.addItem(nvrhi::BindingSetItem::Texture_SRV(0, hdrSceneColor_))
           .addItem(nvrhi::BindingSetItem::Texture_SRV(2, bloomA_))
           .addItem(nvrhi::BindingSetItem::Texture_SRV(3, godAccum_))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(2, bloomConstants_))
           .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_));
        tonemapSet_ = device->createBindingSet(td, tonemapLayout_);
    }
    if (!tonemapSet_) { outError = "createBindingSet failed for T0 tonemap"; return false; }
    // M-NL1：godrays set 两件——quad（b0 = godCB_）+ radial（b0/t0/s0）。
    {
        nvrhi::BindingSetDesc gq;
        gq.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, godCB_));
        godQuadSet_ = device->createBindingSet(gq, godQuadLayout_);
        nvrhi::BindingSetDesc gr;
        gr.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, godCB_))
           .addItem(nvrhi::BindingSetItem::Texture_SRV(0, godMask_))
           .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_));
        godRadialSet_ = device->createBindingSet(gr, godRadialLayout_);
    }
    if (!godQuadSet_ || !godRadialSet_) {
        outError = "createBindingSet failed for godrays";
        return false;
    }
    // M-NL0：bloom set 三件——extract（t0 = hdrSceneColor_，bloomExtractLayout_）
    // + blur 源 A/B（t2，bloomLayout_）。
    {
        nvrhi::BindingSetDesc eh;
        eh.addItem(nvrhi::BindingSetItem::Texture_SRV(0, hdrSceneColor_))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(2, bloomConstants_));
        bloomSetHdr_ = device->createBindingSet(eh, bloomExtractLayout_);
        nvrhi::BindingSetDesc sa;
        sa.addItem(nvrhi::BindingSetItem::Texture_SRV(2, bloomA_))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(2, bloomConstants_))
           .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_));
        bloomSetA_ = device->createBindingSet(sa, bloomLayout_);
        nvrhi::BindingSetDesc sb;
        sb.addItem(nvrhi::BindingSetItem::Texture_SRV(2, bloomB_))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(2, bloomConstants_))
           .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_));
        bloomSetB_ = device->createBindingSet(sb, bloomLayout_);
    }
    if (!bloomSetHdr_ || !bloomSetA_ || !bloomSetB_) {
        outError = "createBindingSet failed for bloom";
        return false;
    }

    // M9.2：reference 呈现 set（t1 SRV + b1 RefConstants），随 rtTarget_ 同步重建。
    if (reference_) {
        nvrhi::BindingSetDesc rpd;
        rpd.addItem(nvrhi::BindingSetItem::Texture_SRV(1, rtTarget_))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, refConstants_));
        refPresentSet_ = device->createBindingSet(rpd, refPresentLayout_);
        if (!refPresentSet_) {
            outError = "createBindingSet failed for ref present set"; return false;
        }
    }
    return true;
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

// M9.0：compute 8x8 dispatch → RGBA32_FLOAT UAV → 共用的 psRtPresent 全屏呈现。
// 与 draw() 的 visbuf 三段式同列表顺序：clear vis → raster → 本函数（读 vis SRV、
// 写 rtTarget_ UAV）→ present（读 rtTarget_ SRV），barrier 由 NVRHI 状态跟踪插入。
void Scene::drawShadow(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* framebuffer,
                       const nvrhi::Viewport& viewport, const FrameParams& params) {
    if (!rtDevice_ || !framebuffer || !directPSO_ || shadowFailed_) return;

    // M9.1：阴影射线打 M8 的 TLAS（粗代理几何）。TLAS 未就绪（设备不支持 RT /
    // 资产无 fallback 段）→ 本模式无法追迹，log 一次后返回（与 rt 模式同口径降级；
    // 主帧光栅 + 直光仍由其他 mode 提供，shadow 模式在此环境不可用）。
    if (!tlasReady_) {
        if (!shadowNoTlasLogged_) {
            nl::core::log::infoCh("scene", "shadow: TLAS not ready (no RT support or no fallback "
                                "geometry) -- shadow rays disabled");
            shadowNoTlasLogged_ = true;
        }
        return;
    }

    std::string err;
    const float vpW = viewport.maxX - viewport.minX;
    const float vpH = viewport.maxY - viewport.minY;
    if (!ensureRtTargets(rtDevice_, vpW, vpH, err)) {
        nl::core::log::deviceError("shadow", err);
        shadowFailed_ = true;
        return;
    }
    // visW_/visH_ 与 rtW_/rtH_ 是两次独立取整；不一致会让 b2 尺寸与 dispatch
    // 尺寸错位，直接显式报错而不是画一张错图。
    if (rtW_ != visW_ || rtH_ != visH_) {
        nl::core::log::deviceError("shadow", "rt target size != vis buffer size");
        shadowFailed_ = true;
        return;
    }

    // 尺寸版本闸：resize 时 rtTarget_ / visBuffer_ 都换对象，set 必须重建。
    // M15.1 拆双入口（拍板 B）：纯净 set（csDirect，s9 槽位）恒建；VSM set
    //（csDirectVsm，+b6/t14/t15）只在 --vsm 帧建/用。
    if (!directComputeSet_ || directW_ != rtW_ || directH_ != rtH_) {
        nvrhi::BindingSetDesc sd;
        addResolveSetItems(sd);
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(3, directConstants_))
          .addItem(nvrhi::BindingSetItem::ConstantBuffer(7, waterConstants_))   // M-WAT1 恒绑
          .addItem(nvrhi::BindingSetItem::Texture_UAV(0, rtTarget_,
                                                      nvrhi::Format::RGBA32_FLOAT))
          .addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(13, tlas_));
        directComputeSet_ = rtDevice_->createBindingSet(sd, directComputeLayout_);
        if (!directComputeSet_) {
            nl::core::log::deviceError("shadow", "createBindingSet failed for direct compute set");
            shadowFailed_ = true;
            return;
        }
        directW_ = rtW_;
        directH_ = rtH_;
    }
    if (params.vsm && vsmReady_ &&
        (!directVsmSet_ || directVsmW_ != rtW_ || directVsmH_ != rtH_)) {
        nvrhi::BindingSetDesc sd;
        addResolveSetItems(sd);
        sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(3, directConstants_))
          .addItem(nvrhi::BindingSetItem::Texture_UAV(0, rtTarget_,
                                                      nvrhi::Format::RGBA32_FLOAT))
          .addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(13, tlas_))
          // VSM 三槽（csDirectVsm blob 静态引用，布局漏槽 = PSO 失败 §2.7 口径）。
          // M15.1 b6 = 272B 采样常量（4 级 MVP）。
          .addItem(nvrhi::BindingSetItem::ConstantBuffer(6, vsmSampleConstants_))
          .addItem(nvrhi::BindingSetItem::ConstantBuffer(7, waterConstants_))   // M-WAT1 恒绑
          .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(14, vsmPageTable_))
          .addItem(nvrhi::BindingSetItem::Texture_SRV(15, vsmPagePool_));
        directVsmSet_ = rtDevice_->createBindingSet(sd, directVsmLayout_);
        if (!directVsmSet_) {
            nl::core::log::deviceError("shadow", "createBindingSet failed for direct vsm set");
            shadowFailed_ = true;
            return;
        }
        directVsmW_ = rtW_;
        directVsmH_ = rtH_;
    }

    // b1/b2 与 pulling 分支共用写入；b3 = [当帧清屏色(16B) | shadow 参数(16B)]。
    // shadow 参数：x = bias（世界尺度法线偏移，防 proxy 粗代理自遮挡）；y = tMax
    //（阴影射线有限最大距离，保精度；场景半径 ~1，50 足以覆盖全部遮挡物）。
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

    // M15.1（拍板 B）：--vsm 时先跑深度 pass（页池/页表须在 dispatch 前进 SRV 态）
    // + 写 272B b6（runVsmDepthPass 段 (7)），dispatch 选 directVsmPSO_。
    // 关闭帧：纯净 csDirect（s9 槽位，不绑 VSM 资源），无需零版 b6/状态声明
    //（M15.0 的「关闭帧零版 b6 + beginTracking」随共享 blob 拍板作废）。
    const bool useVsm = params.vsm && vsmReady_;
    if (useVsm) {
        runVsmDepthPass(cmd, params);
    }

    // M-PERF1：csDirect pass 计时（直光 compute dispatch 段）。
    const bool ptDirect = passTimers_.begin(cmd, PassTimers::kPassDirect);
    nvrhi::ComputeState cstate;
    if (useVsm) cstate.setPipeline(directVsmPSO_).addBindingSet(directVsmSet_);
    else        cstate.setPipeline(directPSO_).addBindingSet(directComputeSet_);
    cmd->setComputeState(cstate);
    cmd->dispatch((rtW_ + 7) / 8, (rtH_ + 7) / 8, 1);
    if (ptDirect) passTimers_.end(cmd, PassTimers::kPassDirect);

    if (!presentRtTarget(cmd, framebuffer, viewport, err)) {
        nl::core::log::deviceError("shadow", err);
        shadowFailed_ = true;
    }
}

// M9.2（S9）：--mode reference —— 离线参考模式（渐进式多帧累积直光真值图）。
// 与 initShadow 完全对称的独立初始化（不复用 initShadow 内部，守 M9.1 逐字节基线）：
// 几何/材质走 initVisbuf(pulling)；呈现骨架走 initRtPresent（vs/ps + rtPresentLayout_）；
// 多建 csReference compute 管线 + refConstants_（b4 累积参数）+ refPresent（÷samplesDone
// 再 gamma）。不新建任何独立 GBuffer 资源（Q4 方案 A）。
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

// ============================================================================
// M10.0（S10）：--mode probe-place —— 屏幕探针 cascade 布点（Q10-1/Q10-2 拍板
// UE 口径）。复用面（S10-PLAN「复用决策」同 shadow/reference 口径）：
//   * initVisbuf(pulling=true)：M7.1/7.2 全套 vis + 材质资源（M10.1 直光查表机器
//     已备，本里程碑只消费其几何池做 velocity prepass）
//   * velocity_：T0 已建的 RG16F 纹理（T3 写入在本里程碑落地）
// 独立面：velocity prepass（自建 probeDepth_ 深度）+ csPlace cascade 布点 +
// probe_viz 点可视化；不碰 T2 场景 PSO / 共享 depth_ / Q4 冻结面（0 新增
// GBuffer 属性资源——atlas 是探针位置，不是表面属性）。
// ============================================================================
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
                     mv.uv[0], mv.uv[1] };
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
    outError = "hot reload: unregistered texture (not watched): " + p;
    return false;
}

// ---- M-TOOL2：shadow 主 PSO 懒建化 ----
// 原为 initScene 一次性建（无重建路径，热更置空即永久失效）。抽成方法后：
// initScene 首建 + draw 位点检测 null 重建（热更置空 → 下一帧自动恢复，
// 与 blit/tonemap/bloom/god 全族同款懒建纪律）。renderState 逐字保持原样
// （cull=None + R32F MIN 混合 + 无深度测试，M-E1b.4 口径）。
bool Scene::ensureShadowPipeline(nvrhi::IDevice* device, std::string& outError) {
    if (pipelineShadow_) return true;
    if (!vsShadow_ || !psShadow_ || !shadowInputLayout_ || !shadowBindingLayout_ ||
        !shadowFb_[0]) { outError = "ensureShadowPipeline: resources not ready"; return false; }
    nvrhi::GraphicsPipelineDesc shPipeDesc;
    shPipeDesc.setPrimType(nvrhi::PrimitiveType::TriangleList)
        .setInputLayout(shadowInputLayout_)
        .setVertexShader(vsShadow_)
        .setFragmentShader(psShadow_)
        .addBindingLayout(shadowBindingLayout_);
    shPipeDesc.renderState.rasterState
        .setFrontCounterClockwise(true)
        .setFillMode(nvrhi::RasterFillMode::Solid)
        .setCullMode(nvrhi::RasterCullMode::None);
    // 阴影图无 depth attachment——显式关深度/模板（默认状态会启用深度操作，
    // 与「framebuffer 无深度格式」冲突，DX12 validation 直接拒绝建管线）。
    shPipeDesc.renderState.depthStencilState
        .disableDepthTest()
        .disableDepthWrite()
        .disableStencil();
    // M-E1b.4：nearest-depth 用 R32F MIN 混合实现（src/dst One + BlendOp::Min，
    // 语义 = 深度测试 LessEqual 但顺序无关，免建 depth attachment）。
    // D3D12 对 float32 RT 强制支持 MIN/MAX blend；Vulkan 规范同一张强制表
    // （R32_SFLOAT 要求支持 VK_BLEND_OP_MIN/MAX），双后端对称。
    // 踩坑：无深度测试 + 无混合时 psShadow 无条件写 → 后画的（地面盘覆盖
    // 整个灯视锥）冲掉先画的物体深度 → 阴影图全是地面深度 → 永远判亮。
    shPipeDesc.renderState.blendState.setRenderTarget(0,
        nvrhi::BlendState::RenderTarget()
            .setBlendEnable(true)
            .setSrcBlend(nvrhi::BlendFactor::One)
            .setDestBlend(nvrhi::BlendFactor::One)
            .setBlendOp(nvrhi::BlendOp::Min)
            .setSrcBlendAlpha(nvrhi::BlendFactor::One)
            .setDestBlendAlpha(nvrhi::BlendFactor::One)
            .setBlendOpAlpha(nvrhi::BlendOp::Min));
    pipelineShadow_ = device->createGraphicsPipeline(shPipeDesc,
                                                     shadowFb_[0]->getFramebufferInfo());
    if (!pipelineShadow_) { outError = "createGraphicsPipeline failed for shadow pass"; return false; }
    return true;
}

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
    // M0.8：2×2 组合——fill(solid/wireframe) × cull(back/none)。着色模式走 cbuffer，
    // 不进 pipeline；四套共用同一对 shader。
    for (int wire = 0; wire < 2; ++wire) {
        for (int i = 0; i < 2; ++i) {
            nvrhi::GraphicsPipelineDesc desc;
            desc.setPrimType(nvrhi::PrimitiveType::TriangleList)
                .setInputLayout(inputLayout_)
                .setVertexShader(vs_)
                .setFragmentShader(ps_)
                .addBindingLayout(bindingLayout_);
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
        .addItem(nvrhi::BindingLayoutItem::Sampler(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1));   // b1 LightConstants
    bindingLayout_ = device->createBindingLayout(layoutDesc);
    if (!bindingLayout_) { outError = "createBindingLayout failed"; return false; }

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
           .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_))
           .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, lightConstants_));
    bindingSet_ = device->createBindingSet(setDesc, bindingLayout_);
    if (!bindingSet_) { outError = "createBindingSet failed"; return false; }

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

// 左手 lookAt（D3D XMMatrixLookAtLH 口径：视线沿 +z，与 shadowOrtho 的 D3D
// z∈[0,1] 深度映射配对——右手 lookAt 会让 clip.z 全负、深度图全被近平面裁掉）。
// 列主序。
static void shadowLookAt(const float eye[3], const float center[3], const float up[3],
                         float out[16]) {
    float z[3] = { center[0] - eye[0], center[1] - eye[1], center[2] - eye[2] };
    const float zl = std::sqrt(z[0] * z[0] + z[1] * z[1] + z[2] * z[2]);
    for (float& v : z) v /= zl;
    float x[3] = {
        up[1] * z[2] - up[2] * z[1],
        up[2] * z[0] - up[0] * z[2],
        up[0] * z[1] - up[1] * z[0],
    };
    const float xl = std::sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
    for (float& v : x) v /= xl;
    const float y[3] = {
        z[1] * x[2] - z[2] * x[1],
        z[2] * x[0] - z[0] * x[2],
        z[0] * x[1] - z[1] * x[0],
    };
    out[0] = x[0]; out[1] = y[0]; out[2] = z[0]; out[3] = 0.0f;
    out[4] = x[1]; out[5] = y[1]; out[6] = z[1]; out[7] = 0.0f;
    out[8] = x[2]; out[9] = y[2]; out[10] = z[2]; out[11] = 0.0f;
    out[12] = -(x[0] * eye[0] + x[1] * eye[1] + x[2] * eye[2]);
    out[13] = -(y[0] * eye[0] + y[1] * eye[1] + y[2] * eye[2]);
    out[14] = -(z[0] * eye[0] + z[1] * eye[1] + z[2] * eye[2]);
    out[15] = 1.0f;
}

// D3D 正交投影（z 映射 [0,1]），列主序。
static void shadowOrtho(float l, float r, float b, float t, float n, float f, float out[16]) {
    const float xx = 2.0f / (r - l), yy = 2.0f / (t - b), zz = 1.0f / (f - n);
    out[0] = xx; out[1] = 0.0f; out[2] = 0.0f; out[3] = 0.0f;
    out[4] = 0.0f; out[5] = yy; out[6] = 0.0f; out[7] = 0.0f;
    out[8] = 0.0f; out[9] = 0.0f; out[10] = zz; out[11] = 0.0f;
    out[12] = -(r + l) / (r - l);
    out[13] = -(t + b) / (t - b);
    out[14] = -n / (f - n);
    out[15] = 1.0f;
}

// out = a * b（列主序 4x4）。
static void shadowMul(const float* a, const float* b, float out[16]) {
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k)
                s += a[k * 4 + r] * b[c * 4 + k];
            out[c * 4 + r] = s;
        }
}

// ============================================================================
// M15.0（S15）：VSM 资源建 + 深度 pass。页空间口径（页池 2048²/页表 256 项/entry
// 编码）见 vsm_common.slangh 头注释（唯一权威），此处对位实现。
// ============================================================================
bool Scene::ensureVsmTargets(nvrhi::IDevice* device, const char* nmeshFile,
                             const char* shaderSuffix, std::string& outError) {
    if (vsmReady_) return true;

    // ---- 场景 AABB（独立重读 nmesh，不碰 initVisbuf 基线路径）----
    // 正交灯视锥口径与 E1b.4 完全同款（AABB 放大 10% + 0.25 margin，见 runVsmDepthPass）。
    std::vector<float> vsmClusterSpheres;   // M15.2：簇球顺带收集（与 nm.bounds 一一对应）
    {
        // nmeshFile 是 assets/meshlets/ 下的裸文件名（viewer 白名单校验同口径），
        // 与 initVisbuf/lod0 回退一致补前缀；独立重读不碰基线路径。
        const std::string fullPath = std::string(nl::core::paths::meshletDir() + "/") + nmeshFile;
        nl::core::NMeshData nm;
        std::string err;
        if (!nl::core::loadNMesh(fullPath.c_str(), nm, err)) {
            outError = std::string("vsm: failed to reload nmesh for AABB: ") + err;
            return false;
        }
        bool first = true;
        for (const auto& mv : nm.vertices) {
            for (int a = 0; a < 3; ++a) {
                if (first) { vsmAabbMin_[a] = mv.pos[a]; vsmAabbMax_[a] = mv.pos[a]; }
                else {
                    vsmAabbMin_[a] = std::min(vsmAabbMin_[a], mv.pos[a]);
                    vsmAabbMax_[a] = std::max(vsmAabbMax_[a], mv.pos[a]);
                }
            }
            first = false;
        }
        // M15.2：簇包围球（Ritter 近似产物，M4.1 同源数据；cull 模式的
        // frustumCull_ 路径可能未建，VSM 独立 SSBO 自持）。
        vsmClusterSpheres.reserve(nm.bounds.size() * 4u);
        for (const auto& b : nm.bounds) {
            vsmClusterSpheres.push_back(b.sphere[0]);
            vsmClusterSpheres.push_back(b.sphere[1]);
            vsmClusterSpheres.push_back(b.sphere[2]);
            vsmClusterSpheres.push_back(b.sphere[3]);
        }
    }

    // ---- 物理页池：4096² R32F（32×32 页 × 128²，1024 页 = 64MB）----
    // M15.1：4 级 clipmap 按需分配（方案 A），池页 = 分配单元；不再整池逐帧
    // clear（缓存页深度跨帧有效，新分配页由清页 quad 覆写 1.0）。
    nvrhi::TextureDesc poolDesc;
    poolDesc.width = kVsmPoolTexels;
    poolDesc.height = kVsmPoolTexels;
    poolDesc.format = nvrhi::Format::R32_FLOAT;
    poolDesc.dimension = nvrhi::TextureDimension::Texture2D;
    poolDesc.isRenderTarget = true;
    poolDesc.initialState = nvrhi::ResourceStates::ShaderResource;
    poolDesc.setClearValue(nvrhi::Color(1.0f));   // DX12 要求资源带 clear value
    poolDesc.debugName = "VsmPagePool";
    vsmPagePool_ = device->createTexture(poolDesc);
    if (!vsmPagePool_) { outError = "createTexture failed for vsm page pool"; return false; }
    {
        nvrhi::FramebufferDesc fbDesc;
        fbDesc.addColorAttachment(vsmPagePool_);
        vsmFb_ = device->createFramebuffer(fbDesc);
        if (!vsmFb_) { outError = "createFramebuffer failed for vsm page pool"; return false; }
    }
    // M15.2：页池初值必须 1.0（最远）——HZB 构建读整池（含未分配页），垃圾初值
    // 偏近会把簇误剔、缓存页又不重画 → 永久缺块。旧路径未分配区永不采样故无此
    // 要求；clear 一次终身有效（MIN 混合语义不变，分配页先清后画照旧）。
    // （当初 if(false) 只为二分 VK AV；根因已实锤 = Scene::shutdown UAF，与此
    // 无关，2026-11-14 恢复。）
    {
        const nvrhi::TextureSubresourceSet all(
            0, nvrhi::TextureSubresourceSet::AllMipLevels,
            0, nvrhi::TextureSubresourceSet::AllArraySlices);
        nvrhi::CommandListHandle upload = device->createCommandList();
        upload->open();
        upload->beginTrackingTextureState(vsmPagePool_, all, nvrhi::ResourceStates::ShaderResource);
        upload->setTextureState(vsmPagePool_, all, nvrhi::ResourceStates::RenderTarget);
        upload->clearTextureFloat(vsmPagePool_, all, nvrhi::Color(1.0f));
        upload->setTextureState(vsmPagePool_, all, nvrhi::ResourceStates::ShaderResource);
        upload->close();
        device->executeCommandList(upload);
    }

    // ---- 页表：StructuredBuffer<uint> 1024 项 = 4 级 × 256，初始全未分配 ----
    // entry = poolPageX | poolPageY<<8（vsm_common.slangh 编码；poolPageX/Y ∈ [0,32)）。
    // M15.1 起内容归 CPU 分配器逐帧全量重写（writeBuffer，CopyDest↔SRV 动态跟踪，
    // indirectArgs_ 同款），初始全 0xFFFFFFFF = 判亮。
    {
        nvrhi::BufferDesc ptDesc;
        ptDesc.byteSize = kVsmPageTableEntries * sizeof(std::uint32_t);
        ptDesc.structStride = 4;
        ptDesc.debugName = "VsmPageTable";
        vsmPageTable_ = device->createBuffer(ptDesc);
        if (!vsmPageTable_) { outError = "createBuffer failed for vsm page table"; return false; }
        std::vector<std::uint32_t> table(kVsmPageTableEntries, 0xFFFFFFFFu);
        nvrhi::CommandListHandle upload = device->createCommandList();
        upload->open();
        upload->beginTrackingBufferState(vsmPageTable_, nvrhi::ResourceStates::CopyDest);
        upload->writeBuffer(vsmPageTable_, table.data(), table.size() * sizeof(std::uint32_t));
        // 不钉 permanent——M15.1 分配器每帧 writeBuffer 重写（CopyDest↔SRV 动态
        // 轮转，indirectArgs_ 同款）；钉死 SRV 会报 "doesn't have the right state
        // bits"（实拍踩坑）。
        upload->close();
        device->executeCommandList(upload);
    }

    // ---- M15.1：请求位图（RWStructured<uint> 32 word = 4 级 × 256 bit）----
    // 帧内 UAV（csMark InterlockedOr）→ CopySource（copyBuffer 进回读环）轮转，
    // triCounter_ 同款动态跟踪；初始全 0。
    {
        nvrhi::BufferDesc mbDesc;
        mbDesc.byteSize = kVsmLevels * (kVsmPagesPerLevel / 32) * sizeof(std::uint32_t);
        mbDesc.structStride = 4;
        mbDesc.canHaveUAVs = true;
        mbDesc.debugName = "VsmMarkBits";
        vsmMarkBits_ = device->createBuffer(mbDesc);
        if (!vsmMarkBits_) { outError = "createBuffer failed for vsm mark bits"; return false; }
        static const std::uint32_t zero[32] = {};
        nvrhi::CommandListHandle upload = device->createCommandList();
        upload->open();
        upload->beginTrackingBufferState(vsmMarkBits_, nvrhi::ResourceStates::CopyDest);
        upload->writeBuffer(vsmMarkBits_, zero, sizeof(zero));
        upload->close();
        device->executeCommandList(upload);
    }

    // ---- M15.1：回读环形（2 槽 × 128B = 32 word 位图，cullReadback_ 同款）----
    // 槽位配对的窗口原点走 CPU 环（vsmSlotOrigin_）——GPU 只回传位图本身。
    for (auto& rb : vsmReadback_) {
        nvrhi::BufferDesc rDesc;
        rDesc.byteSize = 32 * sizeof(std::uint32_t);
        rDesc.cpuAccess = nvrhi::CpuAccessMode::Read;
        rDesc.debugName = "VsmMarkReadback";
        rb = device->createBuffer(rDesc);
        if (!rb) { outError = "createBuffer failed for vsm readback"; return false; }
    }
    {
        nvrhi::CommandListHandle upload = device->createCommandList();
        upload->open();
        for (auto& rb : vsmReadback_) {
            upload->beginTrackingBufferState(rb, nvrhi::ResourceStates::CopyDest);
            upload->setPermanentBufferState(rb, nvrhi::ResourceStates::CopyDest);
        }
        upload->close();
        device->executeCommandList(upload);
    }

    // ---- M15.1：深度 pass b0 CB（80B，per-dirty-page 覆写）+ 采样常量 CB
    //      （272B，csDirect b6）+ 标页常量 CB（336B，csMark b6）----
    {
        nvrhi::BufferDesc vcDesc;
        vcDesc.byteSize = sizeof(VsmConstantsCB);
        vcDesc.isConstantBuffer = true;
        vcDesc.isVolatile = true;
        // per-dirty-page 覆写：单帧 dirty 页上限 = 4 级 × 256 页窗 = 1024，
        // × frame-in-flight 2 → maxVersions 2048 富余（每页一版，80B × 2k ≈ 160KB）。
        vcDesc.maxVersions = 2048;
        vcDesc.debugName = "VsmConstants";
        vsmConstants_ = device->createBuffer(vcDesc);
        if (!vsmConstants_) { outError = "createBuffer failed for vsm constants"; return false; }
    }
    {
        nvrhi::BufferDesc vcDesc;
        vcDesc.byteSize = sizeof(VsmSampleConstantsCB);
        vcDesc.isConstantBuffer = true;
        vcDesc.isVolatile = true;
        vcDesc.maxVersions = 16;
        vcDesc.debugName = "VsmSampleConstants";
        vsmSampleConstants_ = device->createBuffer(vcDesc);
        if (!vsmSampleConstants_) { outError = "createBuffer failed for vsm sample constants"; return false; }
    }
    {
        nvrhi::BufferDesc mcDesc;
        mcDesc.byteSize = sizeof(VsmMarkConstantsCB);
        mcDesc.isConstantBuffer = true;
        mcDesc.isVolatile = true;
        mcDesc.maxVersions = 16;
        mcDesc.debugName = "VsmMarkConstants";
        vsmMarkConstants_ = device->createBuffer(mcDesc);
        if (!vsmMarkConstants_) { outError = "createBuffer failed for vsm mark constants"; return false; }
    }

    // ---- M15.1：CPU 分配器初始态 + texel_L（init 定死）----
    // texel 尺寸帧间不漂移（UE SmallestWorldUnitsPerTexel 口径——texel 漂移会整体
    // 作废世界页键缓存）：粗级（L3）窗口 = 4 × 场景最大边（覆盖 orbit 相机 +
    // 场景余量），每细一级窗口/texel 减半（UE level radius 2^(level+1) 反向展开）。
    vsmFreePages_.resize(kVsmPoolPages);
    for (std::uint32_t i = 0; i < kVsmPoolPages; ++i) vsmFreePages_[i] = kVsmPoolPages - 1 - i;
    vsmPageCache_.clear();
    for (std::uint32_t l = 0; l < kVsmLevels; ++l) vsmDirtyPages_[l].clear();
    {
        const float ext[3] = { vsmAabbMax_[0] - vsmAabbMin_[0],
                               vsmAabbMax_[1] - vsmAabbMin_[1],
                               vsmAabbMax_[2] - vsmAabbMin_[2] };
        const float maxDim = std::max(std::max(ext[0], ext[1]), ext[2]);
        const float coarsestWindow = 4.0f * std::max(maxDim, 1.0f);
        for (std::uint32_t l = 0; l < kVsmLevels; ++l) {
            const float windowL = coarsestWindow / float(1u << (kVsmLevels - 1u - l));
            vsmTexel_[l] = windowL / float(kVsmVirtualSize);
        }
    }

    // ---- M15.2：间接阴影剔除资源（拍板 B 2026-11-14，写回 S15-PLAN）----
    // 必须先于深度 BindingSet 建（vsmDepthSet_ 的 t8 引用 vsmCullBufs_，绑空
    // 句柄必被 NVRHI 拒——mark set 懒建踩坑同款）。
    {
        // 簇球 SSBO（float4 × clusterCount；独立于 cull 模式的 clusterSpheres_）。
        if (vsmClusterSpheres.empty()) { outError = "vsm: no cluster bounds for cull"; return false; }
        nvrhi::BufferDesc spDesc;
        spDesc.byteSize = static_cast<std::uint32_t>(vsmClusterSpheres.size() * sizeof(float));
        spDesc.structStride = 16;
        spDesc.debugName = "VsmClusterSpheres";
        vsmClusterSpheres_ = device->createBuffer(spDesc);
        if (!vsmClusterSpheres_) { outError = "createBuffer failed for vsm cluster spheres"; return false; }

        // HZB：2048² 起 12 级 min 链，单 StructuredBuffer 分段（kHzbOffsets 双持）。
        nvrhi::BufferDesc hzDesc;
        hzDesc.byteSize = kVsmHzbWords * sizeof(std::uint32_t);
        hzDesc.structStride = 4;
        hzDesc.canHaveUAVs = true;
        hzDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
        hzDesc.debugName = "VsmHzb";
        vsmHzbBuf_ = device->createBuffer(hzDesc);
        if (!vsmHzbBuf_) { outError = "createBuffer failed for vsm hzb"; return false; }

        // cullBufs：count/base/cursor + list + 溢出旗标（头 3072 word 每帧清零）。
        nvrhi::BufferDesc cbDesc;
        cbDesc.byteSize = kVsmCullBufWords * sizeof(std::uint32_t);
        cbDesc.structStride = 4;
        cbDesc.canHaveUAVs = true;
        cbDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
        cbDesc.debugName = "VsmCullBufs";
        vsmCullBufs_ = device->createBuffer(cbDesc);
        if (!vsmCullBufs_) { outError = "createBuffer failed for vsm cull bufs"; return false; }

        // per-page DrawIndirectArguments（isDrawIndirectArgs；scan CS 写 instanceCount）。
        // structStride 必须 = 4：shader 侧 g_cullArgs 是 RWStructuredBuffer<uint>，
        // 绑定 view 步长取自这里（写 16 时 shader 索引错位 4 倍，args 全歪）。
        nvrhi::BufferDesc arDesc;
        arDesc.byteSize = kVsmPagesPerLevel * kVsmLevels * sizeof(nvrhi::DrawIndirectArguments);
        arDesc.structStride = 4;
        arDesc.canHaveUAVs = true;
        arDesc.isDrawIndirectArgs = true;
        arDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
        arDesc.debugName = "VsmCullArgs";
        vsmCullArgs_ = device->createBuffer(arDesc);
        if (!vsmCullArgs_) { outError = "createBuffer failed for vsm cull args"; return false; }

        // dirty 页列表（uint4 = level,px,py,pad；CPU writeBuffer 每帧覆盖前段）。
        nvrhi::BufferDesc dlDesc;
        dlDesc.byteSize = kVsmPageTableEntries * 4u * sizeof(std::uint32_t);
        dlDesc.structStride = 16;
        dlDesc.debugName = "VsmDirtyList";
        vsmDirtyList_ = device->createBuffer(dlDesc);
        if (!vsmDirtyList_) { outError = "createBuffer failed for vsm dirty list"; return false; }

        // 剔除 CB（288B volatile；csHzb 12 版/帧 + 剔除 1 版）。
        nvrhi::BufferDesc ccDesc;
        ccDesc.byteSize = sizeof(VsmCullConstantsCB);
        ccDesc.isConstantBuffer = true;
        ccDesc.isVolatile = true;
        ccDesc.maxVersions = 64;
        ccDesc.debugName = "VsmCullConstants";
        vsmCullConstants_ = device->createBuffer(ccDesc);
        if (!vsmCullConstants_) { outError = "createBuffer failed for vsm cull constants"; return false; }

        // 初始态上传：簇球（恒 SRV，钉 permanent）+ args/cullBufs 零初值
        //（不钉——每帧 CopyDest→UAV→SRV/IndirectArgument 动态轮转，indirectArgs_
        // 同款；钉死会在首次 setBufferState 报错）。
        nvrhi::CommandListHandle upload = device->createCommandList();
        upload->open();
        upload->beginTrackingBufferState(vsmClusterSpheres_, nvrhi::ResourceStates::CopyDest);
        upload->writeBuffer(vsmClusterSpheres_, vsmClusterSpheres.data(),
                            vsmClusterSpheres.size() * sizeof(float));
        upload->setPermanentBufferState(vsmClusterSpheres_, nvrhi::ResourceStates::ShaderResource);
        upload->beginTrackingBufferState(vsmCullArgs_, nvrhi::ResourceStates::CopyDest);
        {
            std::vector<std::uint32_t> azero(arDesc.byteSize / 4u, 0);
            upload->writeBuffer(vsmCullArgs_, azero.data(), arDesc.byteSize);
        }
        upload->beginTrackingBufferState(vsmCullBufs_, nvrhi::ResourceStates::CopyDest);
        {
            std::vector<std::uint32_t> zero(kVsmCullBufWords, 0);
            upload->writeBuffer(vsmCullBufs_, zero.data(), zero.size() * sizeof(std::uint32_t));
        }
        upload->close();
        device->executeCommandList(upload);
    }
    {
        // 4 个 compute PSO + 两套 layout/set（hzb set：b1+t6 页池+u1 hzb；
        // 剔除 set：b1+t4/t5/t7+u2 cullBufs+u3 args；hzbBuf 跨 set SRV/UAV 分绑）。
        struct CullEntry { const char* file; nvrhi::ComputePipelineHandle* pso; };
        const std::string entryPaths[4] = {
            nl::core::paths::shaderDir() + "/vsm.cshzb." + shaderSuffix,
            nl::core::paths::shaderDir() + "/vsm.cscullcount." + shaderSuffix,
            nl::core::paths::shaderDir() + "/vsm.cscullscan." + shaderSuffix,
            nl::core::paths::shaderDir() + "/vsm.cscullfill." + shaderSuffix,
        };
        nvrhi::ShaderHandle cullShaders[4];
        for (int i = 0; i < 4; ++i) {
            std::vector<std::uint8_t> blob;
            if (!readFileBytes(entryPaths[i].c_str(), blob)) {
                outError = "failed to load " + entryPaths[i];
                return false;
            }
            nvrhi::ShaderDesc csDesc;
            csDesc.setShaderType(nvrhi::ShaderType::Compute).setEntryName("main");
            cullShaders[i] = device->createShader(csDesc, blob.data(), blob.size());
            if (!cullShaders[i]) { outError = "createShader failed for vsm cull entry"; return false; }
        }

        nvrhi::BindingLayoutDesc hzLayout;
        hzLayout.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(6))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(1));
        vsmHzbLayout_ = device->createBindingLayout(hzLayout);
        if (!vsmHzbLayout_) { outError = "createBindingLayout failed for vsm hzb"; return false; }
        {
            nvrhi::BindingSetDesc sd;
            sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(1, vsmCullConstants_))
              .addItem(nvrhi::BindingSetItem::Texture_SRV(6, vsmPagePool_))
              .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(1, vsmHzbBuf_));
            vsmHzbSet_ = device->createBindingSet(sd, vsmHzbLayout_);
            if (!vsmHzbSet_) { outError = "createBindingSet failed for vsm hzb"; return false; }
        }
        nvrhi::BindingLayoutDesc cuLayout;
        cuLayout.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(4))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(5))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(7))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(2))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(3));
        vsmCullLayout_ = device->createBindingLayout(cuLayout);
        if (!vsmCullLayout_) { outError = "createBindingLayout failed for vsm cull"; return false; }
        {
            nvrhi::BindingSetDesc sd;
            sd.addItem(nvrhi::BindingSetItem::ConstantBuffer(1, vsmCullConstants_))
              .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(4, vsmClusterSpheres_))
              .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(5, vsmDirtyList_))
              .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(7, vsmHzbBuf_))
              .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(2, vsmCullBufs_))
              .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(3, vsmCullArgs_));
            vsmCullSet_ = device->createBindingSet(sd, vsmCullLayout_);
            if (!vsmCullSet_) { outError = "createBindingSet failed for vsm cull"; return false; }
        }
        for (int i = 0; i < 4; ++i) {
            nvrhi::ComputePipelineDesc cpDesc;
            cpDesc.setComputeShader(cullShaders[i]);
            cpDesc.addBindingLayout(i == 0 ? vsmHzbLayout_ : vsmCullLayout_);
            nvrhi::ComputePipelineHandle pso = device->createComputePipeline(cpDesc);
            if (!pso) { outError = "createComputePipeline failed for vsm cull entry"; return false; }
            switch (i) {
                case 0: vsmHzbPSO_ = pso; break;
                case 1: vsmCullCountPSO_ = pso; break;
                case 2: vsmCullScanPSO_ = pso; break;
                case 3: vsmCullFillPSO_ = pso; break;
            }
        }
    }

    // ---- 深度 pass shader（vsm.vs/ps；_ENTRIES_DEFAULT 双目标产物）----
    const std::string vsPath = nl::core::paths::shaderDir() + "/vsm.vs." + shaderSuffix;
    const std::string psPath = nl::core::paths::shaderDir() + "/vsm.ps." + shaderSuffix;
    std::vector<std::uint8_t> vsmVsBlob, vsmPsBlob;
    if (!readFileBytes(vsPath.c_str(), vsmVsBlob) ||
        !readFileBytes(psPath.c_str(), vsmPsBlob)) {
        outError = std::string("failed to load vsm shaders (") + shaderSuffix +
                   ") from " + nl::core::paths::shaderDir();
        return false;
    }
    nvrhi::ShaderDesc vsDesc;
    vsDesc.setShaderType(nvrhi::ShaderType::Vertex).setEntryName("main");
    nvrhi::ShaderDesc psDesc;
    psDesc.setShaderType(nvrhi::ShaderType::Pixel).setEntryName("main");
    nvrhi::ShaderHandle vsVsm = device->createShader(vsDesc, vsmVsBlob.data(), vsmVsBlob.size());
    nvrhi::ShaderHandle psVsm = device->createShader(psDesc, vsmPsBlob.data(), vsmPsBlob.size());
    if (!vsVsm || !psVsm) { outError = "createShader failed for vsm depth pass"; return false; }

    // 深度 pass 单一 BindingSet：b0（lightMvp + 页参数 packed + slot，per-dirty-page
    // 覆写）+ t1/t2/t3（vertexPool/indices/meta，与 vsVisRaster 同源；不读 t4
    // visibleList——相机视锥剔除列表会漏相机外遮挡体）+ t8（M15.2 cullBufs：
    // per-page 簇段 base + 簇列表，GPU 剔除产物）。
    nvrhi::BindingLayoutDesc vdLayout;
    vdLayout.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(2))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(3))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(8));
    vsmDepthLayout_ = device->createBindingLayout(vdLayout);
    if (!vsmDepthLayout_) { outError = "createBindingLayout failed for vsm depth"; return false; }
    {
        nvrhi::BindingSetDesc vdSet;
        vdSet.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, vsmConstants_))
             .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, vertexPool_))
             .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(2, localIndices_))
             .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(3, clusterMeta_))
             .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(8, vsmCullBufs_));
        vsmDepthSet_ = device->createBindingSet(vdSet, vsmDepthLayout_);
        if (!vsmDepthSet_) { outError = "createBindingSet failed for vsm depth"; return false; }
    }

    // 深度管线：E1b.4 pipelineShadow_ 同款光栅口径——无 depth attachment（显式
    // 关深度/模板）+ R32F MIN 混合（instance 顺序无关）。cull 保持 M15.0 的 None
    //（M15.1 调试期间试过 Front/Back 探针：winding 混乱裁不到关键面，两态像素
    // 零差异，弃用还原 None）。
    // 无顶点输入（SV_VertexID/InstanceID pulling），不 setInputLayout。
    {
        nvrhi::GraphicsPipelineDesc vpDesc;
        vpDesc.setPrimType(nvrhi::PrimitiveType::TriangleList)
              .setVertexShader(vsVsm)
              .setFragmentShader(psVsm)
              .addBindingLayout(vsmDepthLayout_);
        vpDesc.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setFillMode(nvrhi::RasterFillMode::Solid)
            .setCullMode(nvrhi::RasterCullMode::None);
        vpDesc.renderState.depthStencilState
            .disableDepthTest()
            .disableDepthWrite()
            .disableStencil();
        vpDesc.renderState.blendState.setRenderTarget(0,
            nvrhi::BlendState::RenderTarget()
                .setBlendEnable(true)
                .setSrcBlend(nvrhi::BlendFactor::One)
                .setDestBlend(nvrhi::BlendFactor::One)
                .setBlendOp(nvrhi::BlendOp::Min)
                .setSrcBlendAlpha(nvrhi::BlendFactor::One)
                .setDestBlendAlpha(nvrhi::BlendFactor::One)
                .setBlendOpAlpha(nvrhi::BlendOp::Min));
        pipelineVsm_ = device->createGraphicsPipeline(vpDesc, vsmFb_->getFramebufferInfo());
        if (!pipelineVsm_) { outError = "createGraphicsPipeline failed for vsm depth pass"; return false; }
    }

    // ---- M15.1：清页 quad 管线（vsm.vsclear/psclear）----
    // 同一 vsmDepthSet_（b0 + t1..t3），唯一差异 = blend 关（覆写 1.0）+ 无索引
    // 全屏三角形。新分配页先清后画——MIN 混合（min(1, stale)=stale）无法重置旧
    // 占用者深度，清页必须走覆写。
    {
        const std::string vclrPath = nl::core::paths::shaderDir() + "/vsm.vsclear." + shaderSuffix;
        const std::string pclrPath = nl::core::paths::shaderDir() + "/vsm.psclear." + shaderSuffix;
        std::vector<std::uint8_t> vclrBlob, pclrBlob;
        if (!readFileBytes(vclrPath.c_str(), vclrBlob) ||
            !readFileBytes(pclrPath.c_str(), pclrBlob)) {
            outError = std::string("failed to load vsm clear shaders (") + shaderSuffix +
                       ") from " + nl::core::paths::shaderDir();
            return false;
        }
        nvrhi::ShaderDesc vsCDesc;
        vsCDesc.setShaderType(nvrhi::ShaderType::Vertex).setEntryName("main");
        nvrhi::ShaderDesc psCDesc;
        psCDesc.setShaderType(nvrhi::ShaderType::Pixel).setEntryName("main");
        nvrhi::ShaderHandle vsClr = device->createShader(vsCDesc, vclrBlob.data(), vclrBlob.size());
        nvrhi::ShaderHandle psClr = device->createShader(psCDesc, pclrBlob.data(), pclrBlob.size());
        if (!vsClr || !psClr) { outError = "createShader failed for vsm clear quad"; return false; }
        nvrhi::GraphicsPipelineDesc vcDesc;
        vcDesc.setPrimType(nvrhi::PrimitiveType::TriangleList)
              .setVertexShader(vsClr)
              .setFragmentShader(psClr)
              .addBindingLayout(vsmDepthLayout_);
        vcDesc.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setFillMode(nvrhi::RasterFillMode::Solid)
            .setCullMode(nvrhi::RasterCullMode::None);
        vcDesc.renderState.depthStencilState
            .disableDepthTest()
            .disableDepthWrite()
            .disableStencil();
        // blend 默认关（不 setBlendEnable）= 覆写 dest。
        pipelineVsmClear_ = device->createGraphicsPipeline(vcDesc, vsmFb_->getFramebufferInfo());
        if (!pipelineVsmClear_) { outError = "createGraphicsPipeline failed for vsm clear quad"; return false; }
    }

    // ---- M15.1：标页管线（csMark）----
    // 单一 BindingSet：t0 visBuffer_（deviceZ 高位，u64/px）+ u0 位图 + b6 常量。
    {
        const std::string markPath = nl::core::paths::shaderDir() + "/vsm.cs." + shaderSuffix;
        std::vector<std::uint8_t> markBlob;
        if (!readFileBytes(markPath.c_str(), markBlob)) {
            outError = std::string("failed to load vsm.cs (") + shaderSuffix +
                       ") from " + nl::core::paths::shaderDir();
            return false;
        }
        nvrhi::ShaderDesc csDesc;
        csDesc.setShaderType(nvrhi::ShaderType::Compute).setEntryName("main");
        nvrhi::ShaderHandle csMark = device->createShader(csDesc, markBlob.data(), markBlob.size());
        if (!csMark) { outError = "createShader failed for vsm csMark"; return false; }

        nvrhi::BindingLayoutDesc mkLayout;
        mkLayout.setVisibility(nvrhi::ShaderType::All)
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(0))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(0))
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(6));
        vsmMarkLayout_ = device->createBindingLayout(mkLayout);
        if (!vsmMarkLayout_) { outError = "createBindingLayout failed for vsm mark"; return false; }
        // set 不在此建——visBuffer_ 是首帧懒建资源（ensureVisbufTargets 在 draw
        // 路径才建），init 时绑空句柄必被 NVRHI 拒（实拍踩坑）；set 由
        // runVsmDepthPass 的尺寸版本闸首帧创建（vsmMarkW_/H_ = 0 → 必重建）。

        nvrhi::ComputePipelineDesc mkPipe;
        mkPipe.setComputeShader(csMark).addBindingLayout(vsmMarkLayout_);
        vsmMarkPSO_ = device->createComputePipeline(mkPipe);
        if (!vsmMarkPSO_) { outError = "createComputePipeline failed for vsm mark"; return false; }
    }

    vsmReady_ = true;
    return true;
}

// M15.1：VSM 每帧整段（--vsm 且 vsmReady_ 时先于 csDirect dispatch 调用）。
// 方案 A（2026-11-13 用户拍板，写回 S15-PLAN）：GPU 标页 + CPU 分配器。
//   (1) 灯向变更检测 → 全缓存失效（缓存深度跨帧有效的唯一前提是光/几何不变）
//   (2) 逐级预算窗口原点（focus=params.eye 页对齐 snap）+ 光源正交 MVP
//   (3) 回读环消费 2 帧前的请求位图（cullReadback_ 同款 2 帧延迟 map）→
//       CPU 分配器（跨帧页缓存 / 空闲链表 / LRU 驱逐）→ 全量重写 1024 项页表
//   (4) csMark 标页 dispatch（吃 visBuffer_ deviceZ 反投影，本帧 MVP）
//   (5) 位图 copyBuffer 进回读环槽位（下下帧消费）
//   (6) dirty 页渲染：每页写 80B b0（页参数位型打包）→ clear quad（覆写 1.0）
//       + 全簇 pulling 几何（MIN 混合）；缓存页深度跨帧有效不重渲
//   (7) 写 272B b6 采样常量（csDirect 查表用）
// 确定性：静态相机/静态灯下 MVP、请求、分配序列逐帧可复现（bytes 基线纪律）。
void Scene::runVsmDepthPass(nvrhi::ICommandList* cmd, const FrameParams& params) {
    ++vsmFrame_;

    // ---- (1) 灯向变更 → 全缓存失效 ----
    {
        const float ld[3] = { params.lightDir[0], params.lightDir[1], params.lightDir[2] };
        if (!vsmLightInit_ ||
            std::memcmp(ld, vsmLastLightDir_, sizeof(ld)) != 0) {
            if (vsmLightInit_) {
                vsmPageCache_.clear();
                vsmFreePages_.resize(kVsmPoolPages);
                for (std::uint32_t i = 0; i < kVsmPoolPages; ++i)
                    vsmFreePages_[i] = kVsmPoolPages - 1 - i;
                for (auto& d : vsmDirtyPages_) d.clear();
                nl::core::log::infoCh("scene", "vsm: light dir changed, page cache invalidated");
            }
            std::memcpy(vsmLastLightDir_, ld, sizeof(ld));
            vsmLightInit_ = true;
        }
    }

    // ---- (2) 逐级窗口原点（页对齐 snap）+ 光源正交 MVP ----
    // focus = 相机 eye（UE view-origin 口径）；窗口原点按该级页世界尺寸 floor
    // snap（防相机微动引起采样抖动，UE page-snapped origin 同款）。
    // 正交半宽 = 窗口半宽（精确映射，uv01 ↔ 虚拟 texel ↔ 窗口的等式不许有余量）；
    // z 域按场景半径放宽（全簇直绘无逐页几何剔除，遮挡体在光轴 z 上可超窗口）。
    // clipmap 焦点 = 观察中心（viewer 填 lookAt；UE view-origin 口径的场景化落点：
    // 焦点必须是被观察区域中心，填相机眼点会让细级窗口整个偏离场景）。
    const float focus[3] = { params.eye[0], params.eye[1], params.eye[2] };
    float Ldir[3] = { params.lightDir[0], params.lightDir[1], params.lightDir[2] };
    {
        const float len = std::sqrt(Ldir[0] * Ldir[0] + Ldir[1] * Ldir[1] + Ldir[2] * Ldir[2]);
        if (len > 1e-6f) { Ldir[0] /= len; Ldir[1] /= len; Ldir[2] /= len; }
    }
    float diag = 0.0f;
    for (int a = 0; a < 3; ++a) {
        const float e = vsmAabbMax_[a] - vsmAabbMin_[a];
        diag += e * e;
    }
    const float sceneRadius = 0.5f * std::sqrt(diag);

    int wpxBase[kVsmLevels] = {}, wpyBase[kVsmLevels] = {};
    // 半窗页数：虚拟空间 2048 texel / 128 texel 页 = 16 页单边 → half = 8 页。
    const int kHalfWinPages = static_cast<int>(kVsmVirtualSize / 128u / 2u);
    for (std::uint32_t l = 0; l < kVsmLevels; ++l) {
        const float texel = vsmTexel_[l];
        const float pageWorld = 128.0f * texel;                    // 页世界尺寸
        const float half = 0.5f * float(kVsmVirtualSize) * texel;  // 窗口半宽 = 1024 texel
        // 页对齐窗口原点（floor snap 后回退半窗页数 → focus 落窗口中心）。
        // 踩坑：原实现原点=floor(focus/pageWorld)，center=origin+half → focus 卡
        // 窗口边缘，场景中心 uv01.y 全级出窗（L0 1.15 / L3 1.01 实拍），深度 pass
        // 与标页全画窗外，req=0 阴影失效。
        wpxBase[l] = static_cast<int>(std::floor(focus[0] / pageWorld)) - kHalfWinPages;
        wpyBase[l] = static_cast<int>(std::floor(focus[2] / pageWorld)) - kHalfWinPages;
        const float originX = static_cast<float>(wpxBase[l]) * pageWorld;
        const float originZ = static_cast<float>(wpyBase[l]) * pageWorld;
        // 光源 view 取窗口中心（原点 + 半宽）。clipmap 窗口是光源 view 平面 XY
        // 网格（UE Clipmap 口径：地面网格 + view 高度跟随相机）。
        const float centerX = originX + half;
        const float centerZ = originZ + half;
        const float centerY = focus[1];
        const float dist = half * 2.5f + 2.0f;
        const float nearZ = std::max(0.05f, dist - (half + sceneRadius) * 1.2f);
        const float farZ = dist + (half + sceneRadius) * 1.2f;
        const float eye[3] = { centerX + Ldir[0] * dist,
                               centerY + Ldir[1] * dist,
                               centerZ + Ldir[2] * dist };
        float up[3] = { 0.0f, 1.0f, 0.0f };
        if (std::abs(Ldir[1]) > 0.99f) { up[1] = 0.0f; up[2] = 1.0f; }
        const float target[3] = { centerX, centerY, centerZ };
        float view[16], ortho[16];
        shadowLookAt(eye, target, up, view);
        shadowOrtho(-half, half, -half, half, nearZ, farZ, ortho);
        shadowMul(ortho, view, vsmLevelMvp_[l]);
    }

    // ---- (3) 回读环消费 2 帧前位图 → CPU 分配器 ----
    std::uint32_t reqPages = 0;
    if (vsmSubmitted_ >= 2) {
        const std::uint32_t slot = (vsmSubmitted_ - 2) & 1u;
        void* p = rtDevice_->mapBuffer(vsmReadback_[slot], nvrhi::CpuAccessMode::Read);
        if (p) {
            const auto* vals = static_cast<const std::uint32_t*>(p);
            // 位图计数（MSVC 无 __builtin_popcount，nibble 查表）。
            static const int kPop[16] = {0,1,1,2,1,2,2,3,1,2,2,3,2,3,3,4};
            for (std::uint32_t l = 0; l < kVsmLevels; ++l)
                for (std::uint32_t w = 0; w < 8u; ++w) {
                    const std::uint32_t bits = vals[l * 8u + w];
                    reqPages += std::uint32_t(kPop[bits & 15u] + kPop[(bits >> 4u) & 15u] +
                                              kPop[(bits >> 8u) & 15u] + kPop[(bits >> 12u) & 15u] +
                                              kPop[(bits >> 16u) & 15u] + kPop[(bits >> 20u) & 15u] +
                                              kPop[(bits >> 24u) & 15u] + kPop[(bits >> 28u) & 15u]);
                }
            // ---- 分配：请求页 = 缓存命中续期；未命中取空闲页（空则 LRU 驱逐）----
            for (auto& d : vsmDirtyPages_) d.clear();
            for (std::uint32_t l = 0; l < kVsmLevels; ++l) {
                // 槽位配对的窗口原点（标页帧的世界页坐标）来自 CPU 环——把窗口
                // 相对页号换算回世界页号，窗口在两帧间移动时缓存键仍稳定。
                const int bx = vsmSlotOrigin_[slot][l][0];
                const int by = vsmSlotOrigin_[slot][l][1];
                for (std::uint32_t idx = 0; idx < kVsmPagesPerLevel; ++idx) {
                    const std::uint32_t word = vals[l * 8u + (idx >> 5u)];
                    if (!((word >> (idx & 31u)) & 1u)) continue;
                    const std::uint32_t px = idx & 15u, py = idx >> 4u;
                    // key 掩码纪律见 vsmPageCache_ 注释（scene.hpp）：uint32 回转的
                    // 负 wx 最高两位是 11，不掩会吞掉级位段造成跨级 key 碰撞
                    //（M15.1 漏阴影根因：四级同 (wx,wy) 共池页，dirty 只画一次）。
                    const std::uint64_t key =
                        (std::uint64_t(l) << 62u) |
                        (std::uint64_t(static_cast<std::uint32_t>(bx + static_cast<int>(px)) & 0x3FFFFFFFu) << 32u) |
                        std::uint64_t(static_cast<std::uint32_t>(by + static_cast<int>(py)));
                    auto it = vsmPageCache_.find(key);
                    if (it != vsmPageCache_.end()) {
                        it->second.lastUsed = vsmFrame_;
                        continue;
                    }
                    std::uint32_t poolPage;
                    if (!vsmFreePages_.empty()) {
                        poolPage = vsmFreePages_.back();
                        vsmFreePages_.pop_back();
                    } else {
                        // LRU 驱逐：扫描全缓存取 lastUsed 最小项（≤1024 项，O(n) 可接受）。
                        auto victim = vsmPageCache_.end();
                        std::uint32_t oldest = 0xFFFFFFFFu;
                        for (auto e = vsmPageCache_.begin(); e != vsmPageCache_.end(); ++e) {
                            if (e->second.lastUsed < oldest) {
                                oldest = e->second.lastUsed;
                                victim = e;
                            }
                        }
                        if (victim == vsmPageCache_.end()) continue;   // 全在本帧请求，放弃
                        poolPage = victim->second.poolPage;
                        vsmPageCache_.erase(victim);
                        ++vsmEvictions_;
                    }
                    vsmPageCache_.emplace(key, VsmPageCacheEntry{poolPage, vsmFrame_});
                    vsmDirtyPages_[l].push_back(VsmDirtyPage{poolPage, px, py});
                }
            }
            rtDevice_->unmapBuffer(vsmReadback_[slot]);
        }
    }

    // ---- 页表全量重写（当前帧窗口相对页号 → 世界页键 → 缓存 → 池页编码）----
    {
        std::vector<std::uint32_t> table(kVsmPageTableEntries, 0xFFFFFFFFu);
        for (std::uint32_t l = 0; l < kVsmLevels; ++l) {
            // 窗口原点页必须与本帧标页/分配端（wpxBase/wpyBase）同值——原独立
            // 重算漏掉半窗回退会造成 key 漂移（页表永远 miss 分配缓存）。
            const int bx = wpxBase[l];
            const int by = wpyBase[l];
            for (std::uint32_t idx = 0; idx < kVsmPagesPerLevel; ++idx) {
                const std::uint32_t px = idx & 15u, py = idx >> 4u;
                // key 掩码纪律同分配器（见 vsmPageCache_ 注释）：负 wx 的 uint32
                // 回转值必须掩掉最高 2 位，否则跨级 key 碰撞。
                const std::uint64_t key =
                    (std::uint64_t(l) << 62u) |
                    (std::uint64_t(static_cast<std::uint32_t>(bx + static_cast<int>(px)) & 0x3FFFFFFFu) << 32u) |
                    std::uint64_t(static_cast<std::uint32_t>(by + static_cast<int>(py)));
                auto it = vsmPageCache_.find(key);
                if (it == vsmPageCache_.end()) continue;
                const std::uint32_t poolPage = it->second.poolPage;
                table[l * kVsmPagesPerLevel + idx] =
                    (poolPage & 31u) | ((poolPage >> 5u) << 8u);
            }
        }
        cmd->beginTrackingBufferState(vsmPageTable_, nvrhi::ResourceStates::ShaderResource);
        cmd->setBufferState(vsmPageTable_, nvrhi::ResourceStates::CopyDest);
        cmd->writeBuffer(vsmPageTable_, table.data(), table.size() * sizeof(std::uint32_t));
        cmd->setBufferState(vsmPageTable_, nvrhi::ResourceStates::ShaderResource);
    }

    // ---- (4) csMark 标页 dispatch ----
    {
        VsmMarkConstantsCB mc{};
        {
            nl::math::Mat4 vp{}, invVP{};
            std::memcpy(vp.m, params.viewProj, sizeof(vp.m));
            invVP = nl::math::inverseMat4(vp);
            std::memcpy(mc.invViewProj, invVP.m, sizeof(invVP.m));
        }
        for (std::uint32_t l = 0; l < kVsmLevels; ++l)
            std::memcpy(mc.levelMvp[l], vsmLevelMvp_[l], sizeof(vsmLevelMvp_[l]));
        mc.depthSize[0] = static_cast<float>(visW_);
        mc.depthSize[1] = static_cast<float>(visH_);
        mc.depthSize[2] = static_cast<float>(kVsmVirtualSize);
        cmd->writeBuffer(vsmMarkConstants_, &mc, sizeof(mc));

        // visBuffer_ 重建（resize）后 set 里是死句柄——尺寸版本闸重建（
        // directComputeSet_ 同款口径）。
        if (!vsmMarkSet_ || vsmMarkW_ != visW_ || vsmMarkH_ != visH_) {
            nvrhi::BindingSetDesc mkSet;
            mkSet.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(0, visBuffer_))
                 .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(0, vsmMarkBits_))
                 .addItem(nvrhi::BindingSetItem::ConstantBuffer(6, vsmMarkConstants_));
            vsmMarkSet_ = rtDevice_->createBindingSet(mkSet, vsmMarkLayout_);
            if (!vsmMarkSet_) {
                nl::core::log::deviceError("scene", "vsm: createBindingSet failed for mark set");
                return;
            }
            vsmMarkW_ = visW_;
            vsmMarkH_ = visH_;
        }

        cmd->beginTrackingBufferState(vsmMarkBits_, nvrhi::ResourceStates::CopyDest);
        nvrhi::ComputeState mstate;
        mstate.setPipeline(vsmMarkPSO_).addBindingSet(vsmMarkSet_);
        cmd->setComputeState(mstate);
        cmd->dispatch((visW_ + 7) / 8, (visH_ + 7) / 8, 1);
    }

    // ---- (5) 位图 → 回读环槽位（UAV→CopySource 轮转，triCounter_ 同款）----
    // 只 copy 位图本身（32 word = 128B，= buffer 全长）；窗口原点是 CPU 值，
    // 同帧登记进 CPU 槽位环（vsmSlotOrigin_），越界读 160B 会 page fault 实拍踩坑。
    {
        const std::uint32_t slot = vsmSubmitted_ & 1u;
        for (std::uint32_t l = 0; l < kVsmLevels; ++l) {
            vsmSlotOrigin_[slot][l][0] = wpxBase[l];
            vsmSlotOrigin_[slot][l][1] = wpyBase[l];
        }
        cmd->setBufferState(vsmMarkBits_, nvrhi::ResourceStates::CopySource);
        cmd->copyBuffer(vsmReadback_[slot], 0, vsmMarkBits_, 0,
                        32 * sizeof(std::uint32_t));
        ++vsmSubmitted_;
    }

    // ---- (6) dirty 页渲染（per-dirty-page draw：viewport 恒页矩形 128²，
    // shader 把窗口子区 [ax, ax+sx] 映射进页内 NDC [-1,1]）----
    // 页池状态登记：本列表首用前声明当前态（前一帧末态 SRV；--vsm 关闭帧由
    // drawShadow 的 else 分支声明，同 M15.0 口径）。
    // 旧「放大 viewport 2048² + scissor 页矩形」方案在 VK 后端产生确定性页丢失
    // /页内 texel 丢失（DX12 正确；超界 viewport 的 guard band/光栅化行为双后
    // 端差异，页池读回 + 页映射 dump 实锤）。改为 shader remap：几何数学上子区
    // 外落到 clip space 规范盒外被裁——无 viewport 放大，双后端确定性可证。
    // 页参数（winX/winY/vertsPerCluster）走 b0 g_pageInfo 位型复用（80B 不变），
    // 每页一次 volatile 覆写（maxVersions 2048，见创建段）——替代 SM6 不支持的
    // SV_StartInstanceLocation 方案。
    const nvrhi::TextureSubresourceSet allSub(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                              0, nvrhi::TextureSubresourceSet::AllArraySlices);
    cmd->beginTrackingTextureState(vsmPagePool_, allSub, nvrhi::ResourceStates::ShaderResource);

    // ---- (6) dirty 页渲染（M15.2 间接化：簇级剔除 + HZB 遮挡 + per-page
    // drawIndirect；拍板 B 2026-11-14，UE BuildPerPageDrawCommands 窄化对位）----
    // 流：dirty 列表上传 → cullBufs 头段清零 → csHzb 12 级（页池上帧内容 = bevy
    // first-cull 上帧 HZB 语义）→ csCullCount/csCullScan/csCullFill 三 dispatch →
    // 逐 dirty 页 clear quad + volatile b0（含 slot）+ drawIndirect(args[slot])。
    // MIN 混合下正确遮挡剔除深度无损（被挡簇深度 ≥ 已有深度，MIN 不变）→ bytes
    // 预期与全簇路径逐字节同。startInstanceLocation 恒 0（D3D12 SV_InstanceID 与
    // Vulkan gl_InstanceIndex 对 first-instance 语义相反，规避）；簇段寻址走
    // cullBufs base + t8（vsMain）。
    std::uint32_t vsmDirtyCount = 0;
    for (std::uint32_t l = 0; l < kVsmLevels; ++l)
        vsmDirtyCount += static_cast<std::uint32_t>(vsmDirtyPages_[l].size());
    if (vsmDirtyCount > 0) {
        const std::uint32_t vertsPerCluster = maxTriPerCluster_ * 3u;

        // ---- (6a) dirty 页列表上传（uint4 = level,px,py,pad；序 = slot 序）----
        {
            std::vector<std::uint32_t> dl(vsmDirtyCount * 4u);
            std::uint32_t s = 0;
            for (std::uint32_t l = 0; l < kVsmLevels; ++l)
                for (const VsmDirtyPage& d : vsmDirtyPages_[l]) {
                    dl[s * 4u + 0u] = l;
                    dl[s * 4u + 1u] = d.px;
                    dl[s * 4u + 2u] = d.py;
                    dl[s * 4u + 3u] = 0u;
                    ++s;
                }
            cmd->beginTrackingBufferState(vsmDirtyList_, nvrhi::ResourceStates::CopyDest);
            cmd->setBufferState(vsmDirtyList_, nvrhi::ResourceStates::CopyDest);
            cmd->writeBuffer(vsmDirtyList_, dl.data(), dl.size() * sizeof(std::uint32_t));
            cmd->setBufferState(vsmDirtyList_, nvrhi::ResourceStates::ShaderResource);
        }
        // ---- (6b) cullBufs 头 3072 word 清零（count/base/cursor 段）----
        {
            std::vector<std::uint32_t> zero(3072u, 0);
            cmd->beginTrackingBufferState(vsmCullBufs_, nvrhi::ResourceStates::CopyDest);
            cmd->setBufferState(vsmCullBufs_, nvrhi::ResourceStates::CopyDest);
            cmd->writeBuffer(vsmCullBufs_, zero.data(), zero.size() * sizeof(std::uint32_t));
            cmd->setBufferState(vsmCullBufs_, nvrhi::ResourceStates::UnorderedAccess);
        }
        // ---- (6c) HZB 构建：12 dispatch（mip0 = 页池 2×2 min，mip1+ 递推）----
        {
            VsmCullConstantsCB cb{};
            for (std::uint32_t l = 0; l < kVsmLevels; ++l)
                std::memcpy(cb.levelMvp[l], vsmLevelMvp_[l], sizeof(vsmLevelMvp_[l]));
            cb.cullParams[0] = static_cast<float>(clusterCount_);
            cb.cullParams[2] = static_cast<float>(kVsmVirtualSize);
            cb.cullParams[3] = static_cast<float>(vertsPerCluster);
            cmd->beginTrackingBufferState(vsmHzbBuf_, nvrhi::ResourceStates::UnorderedAccess);
            cmd->setBufferState(vsmHzbBuf_, nvrhi::ResourceStates::UnorderedAccess);
            nvrhi::ComputeState cs;
            cs.setPipeline(vsmHzbPSO_).addBindingSet(vsmHzbSet_);
            for (std::uint32_t mip = 0; mip < kVsmHzbMips; ++mip) {
                const std::uint32_t dim = kVsmVirtualSize >> mip;
                const float srcMip = (mip == 0) ? -1.0f : static_cast<float>(mip - 1u);
                cb.hzbParams[0] = srcMip;
                cb.hzbParams[1] = static_cast<float>(mip);
                cb.hzbParams[2] = static_cast<float>(dim);
                cb.hzbParams[3] = static_cast<float>(kVsmPoolTexels);
                cmd->writeBuffer(vsmCullConstants_, &cb, sizeof(cb));
                cmd->setComputeState(cs);
                cmd->dispatch((dim + 7u) / 8u, (dim + 7u) / 8u, 1);
                // 下一 mip 读本 mip 产物（同 buffer UAV RAW）：乒乓强制可见。
                cmd->setBufferState(vsmHzbBuf_, nvrhi::ResourceStates::ShaderResource);
                cmd->setBufferState(vsmHzbBuf_, nvrhi::ResourceStates::UnorderedAccess);
            }
            cmd->setBufferState(vsmHzbBuf_, nvrhi::ResourceStates::ShaderResource);
        }
        // ---- (6d) 剔除三 dispatch（count → scan → fill）----
        {
            VsmCullConstantsCB cb{};
            for (std::uint32_t l = 0; l < kVsmLevels; ++l)
                std::memcpy(cb.levelMvp[l], vsmLevelMvp_[l], sizeof(vsmLevelMvp_[l]));
            cb.cullParams[0] = static_cast<float>(clusterCount_);
            cb.cullParams[1] = static_cast<float>(vsmDirtyCount);
            cb.cullParams[2] = static_cast<float>(kVsmVirtualSize);
            cb.cullParams[3] = static_cast<float>(vertsPerCluster);
            cb.hzbParams[3] = 1.0f;   // HZB 遮挡判定启用（w>0 门）
            cmd->writeBuffer(vsmCullConstants_, &cb, sizeof(cb));

            // cullArgs 状态链起手声明（scan CS 写 UAV → IndirectArgument）；
            // 缺 beginTracking 会报 Unknown prior state（NVRHI 每资源每次跨
            // 命令列表的状态变更都要显式声明，实拍 #3 帧 device removed）。
            cmd->beginTrackingBufferState(vsmCullArgs_, nvrhi::ResourceStates::UnorderedAccess);
            cmd->setBufferState(vsmCullArgs_, nvrhi::ResourceStates::UnorderedAccess);
            nvrhi::ComputeState ccs;
            ccs.setPipeline(vsmCullCountPSO_).addBindingSet(vsmCullSet_);
            cmd->setComputeState(ccs);
            cmd->dispatch((clusterCount_ + 63u) / 64u, vsmDirtyCount, 1);
            // UAV 读后写强制可见：同状态连续 dispatch 的 RAW 依赖不能赌 NVRHI
            // 自动 barrier（scan 读 count 计数 / fill 读 scan base，实拍 fill 读
            // 到陈旧 base=0 把页段写飞）。UAV→SRV→UAV 是真实状态转移，必插 barrier。
            cmd->setBufferState(vsmCullBufs_, nvrhi::ResourceStates::ShaderResource);
            cmd->setBufferState(vsmCullBufs_, nvrhi::ResourceStates::UnorderedAccess);
            ccs.setPipeline(vsmCullScanPSO_);
            cmd->setComputeState(ccs);
            cmd->dispatch(1u, 1u, 1u);
            cmd->setBufferState(vsmCullBufs_, nvrhi::ResourceStates::ShaderResource);
            cmd->setBufferState(vsmCullBufs_, nvrhi::ResourceStates::UnorderedAccess);
            ccs.setPipeline(vsmCullFillPSO_);
            cmd->setComputeState(ccs);
            cmd->dispatch((clusterCount_ + 63u) / 64u, vsmDirtyCount, 1);
            cmd->setBufferState(vsmCullBufs_, nvrhi::ResourceStates::ShaderResource);
            cmd->setBufferState(vsmCullArgs_, nvrhi::ResourceStates::IndirectArgument);
        }
        // ---- (6e) 逐 dirty 页：clear quad（覆写 1.0）+ drawIndirect ----
        // 旧「放大 viewport 2048² + scissor 页矩形」方案在 VK 后端产生确定性页丢失
        // /页内 texel 丢失（DX12 正确；超界 viewport 的 guard band/光栅化行为双后
        // 端差异，页池读回 + 页映射 dump 实锤）。改为 shader remap：几何数学上子区
        // 外落到 clip space 规范盒外被裁——无 viewport 放大，双后端确定性可证。
        // 页参数（winX/winY/vertsPerCluster/slot）走 b0 g_pageInfo 位型复用（80B
        // 不变），每页一次 volatile 覆写（maxVersions 2048）。簇号由 GPU 剔除列表
        // 提供（vsMain t8 寻址），instanceCount = 该页可见簇数（args GPU 写）。
        cmd->setTextureState(vsmPagePool_, allSub, nvrhi::ResourceStates::RenderTarget);
        std::uint32_t slot = 0;
        for (std::uint32_t l = 0; l < kVsmLevels; ++l) {
            for (const VsmDirtyPage& d : vsmDirtyPages_[l]) {
                const float x0 = static_cast<float>((d.poolPage & 31u) * 128u);
                const float y0 = static_cast<float>((d.poolPage >> 5u) * 128u);
                VsmConstantsCB vc{};
                std::memcpy(vc.lightMvp, vsmLevelMvp_[l], sizeof(vc.lightMvp));
                const std::uint32_t packed =
                    (d.px & 15u) | ((d.py & 15u) << 4u);
                std::memcpy(&vc.params[0], &packed, sizeof(packed));
                const std::uint32_t vpc = vertsPerCluster;
                std::memcpy(&vc.params[1], &vpc, sizeof(vpc));
                std::memcpy(&vc.params[2], &slot, sizeof(slot));
                cmd->writeBuffer(vsmConstants_, &vc, sizeof(vc));

                nvrhi::GraphicsState state;
                // 清页：blend 关的覆写管线，全屏三角形铺满页矩形 viewport。
                state.setPipeline(pipelineVsmClear_)
                     .setFramebuffer(vsmFb_)
                     .addBindingSet(vsmDepthSet_);
                state.viewport.addViewportAndScissorRect(
                    nvrhi::Viewport(x0, x0 + 128.0f, y0, y0 + 128.0f, 0.0f, 1.0f));
                cmd->setGraphicsState(state);
                nvrhi::DrawArguments clearArgs;
                clearArgs.setVertexCount(3);
                cmd->draw(clearArgs);
                // 几何：间接簇列表 pulling（剔除 CS 产物），MIN 混合。viewport 恒
                // 页矩形（NDC [-1,1] = 页内），shader remap 同 M15.1。
                state.bindings = {};     // 复用 state 需清空（bindings 是数组追加）
                state.setPipeline(pipelineVsm_)
                     .addBindingSet(vsmDepthSet_)
                     .setIndirectParams(vsmCullArgs_);
                cmd->setGraphicsState(state);
                cmd->drawIndirect(slot * sizeof(nvrhi::DrawIndirectArguments), 1u);
                noteDraw();  // M-TR0 K1: draw-call counter
                ++slot;
            }
        }
        cmd->setTextureState(vsmPagePool_, allSub, nvrhi::ResourceStates::ShaderResource);

        if (!vsmCullLogged_) {
            nl::core::log::infoCh("scene",
                "vsm: indirect cull live (hzb ", kVsmVirtualSize, " x", kVsmHzbMips,
                " min chain, list cap ", kVsmCullListCap, ", hzb occlusion on)");
            vsmCullLogged_ = true;
        }
    }

    // ---- (7) 272B b6 采样常量（csDirect 查表用，每帧全量覆写）----
    VsmSampleConstantsCB sc{};
    for (std::uint32_t l = 0; l < kVsmLevels; ++l)
        std::memcpy(sc.levelMvp[l], vsmLevelMvp_[l], sizeof(vsmLevelMvp_[l]));
    // fp.options[3] = --vsm-rayref：params.x=0 → csDirectVsm 走射线兜底分支（同
    // blob 射线基准，vsm-vs-ray 门的对位渲染；见 example/s15-clipmap/run.bat）。
    sc.params[0] = (params.options[3] > 0.5f) ? 0.0f : 1.0f;
    sc.params[1] = 0.003f;
    sc.params[2] = static_cast<float>(kVsmVirtualSize);
    sc.params[3] = static_cast<float>(kVsmPoolTexels);
    cmd->writeBuffer(vsmSampleConstants_, &sc, sizeof(sc));

    // ---- 统计 + 一次性日志 ----
    vsmDebug_.frame = vsmFrame_;
    vsmDebug_.poolUsed = static_cast<std::uint32_t>(vsmPageCache_.size());
    vsmDebug_.poolTotal = kVsmPoolPages;
    vsmDebug_.reqPages = reqPages;
    vsmDebug_.dirtyPages = 0;
    for (std::uint32_t l = 0; l < kVsmLevels; ++l) {
        vsmDebug_.dirtyPages += static_cast<std::uint32_t>(vsmDirtyPages_[l].size());
        std::uint32_t cnt = 0;
        for (const auto& e : vsmPageCache_)
            if ((e.first >> 62u) == std::uint64_t(l)) ++cnt;
        vsmDebug_.levelAlloc[l] = cnt;
        vsmDebug_.texelSize[l] = vsmTexel_[l];
    }
    vsmDebug_.evictions = vsmEvictions_;

    if (!vsmLogged_) {
        nl::core::log::infoCh("scene",
            "vsm clipmap live (pool ", kVsmPoolTexels, "x", kVsmPoolTexels,
            " R32F ", kVsmPoolPages, " pages, ", kVsmLevels, " levels, cpu allocator)");
        vsmLogged_ = true;
    }
}

// M15.1：HUD 统计填充（--vsm-panel 才 show；pollVsmHud 由两后端 beginFrame 段
// 调用，与 pollCullTimer 同位）。ASCII 纪律 §2.19。
void Scene::pollVsmHud(HudFrame* hud) const {
    if (!hud || !hud->vsmDebug.show) return;
    char (*lines)[96] = hud->vsmDebug.lines;
    int n = 0;
    std::snprintf(lines[n++], 96, "VSM clipmap  frame %u",
                  static_cast<unsigned>(vsmDebug_.frame));
    std::snprintf(lines[n++], 96, "pool %u / %u pages  evict %u",
                  static_cast<unsigned>(vsmDebug_.poolUsed),
                  static_cast<unsigned>(vsmDebug_.poolTotal),
                  static_cast<unsigned>(vsmDebug_.evictions));
    std::snprintf(lines[n++], 96, "req %u  dirty %u",
                  static_cast<unsigned>(vsmDebug_.reqPages),
                  static_cast<unsigned>(vsmDebug_.dirtyPages));
    for (std::uint32_t l = 0; l < kVsmLevels; ++l)
        std::snprintf(lines[n++], 96, "L%u alloc %3u  texel %.4f",
                      static_cast<unsigned>(l),
                      static_cast<unsigned>(vsmDebug_.levelAlloc[l]),
                      static_cast<double>(vsmDebug_.texelSize[l]));
    hud->vsmDebug.lineCount = n;
}

// M-LTC0：首个矩形面光（type=2）→ b3 RectLightConstants 快照（4 float4：
// [0]=(center.xyz, intensity) [1]=(rightUnit.xyz, halfW) [2]=(upUnit.xyz, halfH)
// [3]=(color.rgb, 0)）。axis 轴防御性归一化（shader 口径 = 单位轴 × 半宽）。
// 返回是否有面光；无面光时 cb 全 0（shader 分支死码，恒绑定纪律）。
static bool packRectLightCB(const SceneLightDesc* lights, std::uint32_t lightCount,
                            float* cb) {
    for (int k = 0; k < 16; ++k) cb[k] = 0.0f;
    for (std::uint32_t i = 0; i < lightCount; ++i) {
        if (lights[i].type != 2) continue;
        auto norm3 = [](const float* a, float* o) {
            const float len = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
            if (len > 1e-8f) { o[0] = a[0] / len; o[1] = a[1] / len; o[2] = a[2] / len; }
            else { o[0] = 1.0f; o[1] = 0.0f; o[2] = 0.0f; }   // 零轴兜底 = +X
        };
        cb[0] = lights[i].position[0]; cb[1] = lights[i].position[1];
        cb[2] = lights[i].position[2]; cb[3] = lights[i].intensity;
        norm3(lights[i].rectRight, cb + 4); cb[7] = lights[i].rectHalfW;
        norm3(lights[i].rectUp, cb + 8);    cb[11] = lights[i].rectHalfH;
        cb[12] = lights[i].color[0]; cb[13] = lights[i].color[1];
        cb[14] = lights[i].color[2]; cb[15] = 0.0f;
        return true;
    }
    return false;
}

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
                                   mv.uv[0], mv.uv[1] };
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

// M-E1b.5 渲染用例：每帧刷新实例数据。灯缓冲/顶点/纹理/管线全不动，只重打包
// float4 实例（矩阵 4 列 + tint + roughness/metallic）后 writeBuffer 各 batch.instances。
// upload 三步（beginTracking CopyDest → writeBuffer → setPermanent ShaderResource）
// 与 initScene 第 6 步同款；close+execute 同帧生效（renderFrame 在其后才开命令列表）。
bool Scene::updateObjects(nvrhi::IDevice* device,
                          const SceneObjectDesc* objects, std::uint32_t objectCount,
                          std::string& outError) {
    if (!device) { outError = "updateObjects: device null"; return false; }
    // 闸门不能用 ready()：四条 scene 管线在首次 renderFrame 的 ensurePipeline
    // 才建（resize 也会置空重建），initScene 之后、首帧之前 ready() 恒 false。
    // 这里只关心实例缓冲是否已建（initScene 第 5 步）。
    if (sceneMode_ == false || sceneBatches_.empty() || !sceneBatches_[0].instances) {
        outError = "updateObjects: scene instances not initialized (initScene first)";
        return false;
    }
    if (objectCount != sceneObjectCount_) {
        outError = "updateObjects: objectCount mismatch (initScene " +
                   std::to_string(sceneObjectCount_) + " vs update " +
                   std::to_string(objectCount) + ")";
        return false;
    }
    // §2.8 铁律「帧内禁开第二 cmd list」精神：所有 batch 合并进单个 upload
    // 命令列表，一次 open/close/execute（viewer 帧首调用，renderFrame 随后才开）。
    nvrhi::CommandListHandle upload = device->createCommandList();
    upload->open();
    for (std::size_t b = 0; b < sceneBatches_.size(); ++b) {
        SceneMeshBatch& batch = sceneBatches_[b];
        const std::vector<std::uint32_t>& slotMap = sceneBatchObjects_[b];
        std::vector<float> data(static_cast<std::size_t>(slotMap.size()) * 7u * 4u, 0.0f);
        std::uint32_t slot = 0;
        for (std::uint32_t i : slotMap) {
            const float* w = objects[i].world;   // 列主序 m[col*4+row]
            float* dst = data.data() + static_cast<std::size_t>(slot) * 7 * 4;
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 4; ++r)
                    dst[c * 4 + r] = w[c * 4 + r];
            dst[16] = objects[i].tint[0];
            dst[17] = objects[i].tint[1];
            dst[18] = objects[i].tint[2];
            dst[19] = 0.0f;
            // P9 V2：[5].z=normalScale、[5].w=matFlags、[6]=(emissive,occlStr)
            // batch 级材质量（initScene 固化于 SceneMeshBatch，全实例同值）。
            // [20]/[21] 同 [22..27] 口径：JSON 显式覆盖优先，否则 batch GLB 因子。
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
        // beginTrackingBufferState 参数 = **当前**状态（NVRHI 语义：informs the
        // tracker of the current state）。instances 走 tracking 不冻结（见 initScene
        // 注释），当前态由 instanceTrackSRV_ 跨列表跟踪；writeBuffer require
        // CopyDest 由 tracker 自动插 barrier，write 后末态 = CopyDest。
        upload->beginTrackingBufferState(batch.instances,
            instanceTrackSRV_ ? nvrhi::ResourceStates::ShaderResource
                              : nvrhi::ResourceStates::CopyDest);
        upload->writeBuffer(batch.instances, data.data(), data.size() * sizeof(float));
    }
    upload->close();
    device->executeCommandList(upload);
    instanceTrackSRV_ = false;   // update 列表末态 = CopyDest（writeBuffer 无转换落盘）
    return true;
}

// M-E7（Q-E7-1 拍板 A）：灯缓冲按需更新。与 updateObjects 严格同构：单 upload
// 命令列表 writeBuffer；灯缓冲 permanent 位 = ShaderResource|CopyDest（initScene
// 扩展，写路径免 barrier）。数据打包与 initScene 7597~7643 段同一规则（shadow
// 槽位重排 / sumIntensity 只算方向灯 / pointCount）——灯数不变约束下 buffer 尺寸
// 与 t6 绑定完全兼容。阴影灯方向变化不重算 shadowViewProj_（preview 场景无阴影
// 灯；阴影调参属后续范围）。viewer 在 renderFrame 之前调用（同 updateObjects 时序）。
bool Scene::updateLights(nvrhi::IDevice* device,
                         const SceneLightDesc* lights, std::uint32_t lightCount,
                         float ambient, std::string& outError) {
    if (!device) { outError = "updateLights: device null"; return false; }
    if (!sceneLights_) {
        outError = "updateLights: scene lights not initialized (initScene first)";
        return false;
    }
    if (lightCount != sceneLightCount_ || (lightCount > 0 && !lights)) {
        outError = "updateLights: lightCount mismatch (initScene " +
                   std::to_string(sceneLightCount_) + " vs update " +
                   std::to_string(lightCount) + ")";
        return false;
    }
    // M-ASG1 §2：灯缓冲布局与 initScene 同步（头 2 float4 + 每灯 4 float4，见彼处注释）。
    const std::uint32_t lightFloats = (2u + lightCount * 4u) * 4u;
    std::vector<float> lightData(lightFloats, 0.0f);
    lightData[0] = static_cast<float>(lightCount);
    lightData[1] = ambient;
    sceneAmbient_ = ambient;
    std::vector<std::int32_t> lightShadowSlot(lightCount, -1);
    std::uint32_t shadowSlotCount = 0;
    for (std::uint32_t i = 0; i < lightCount; ++i) {
        if (lights[i].type != 0 || !lights[i].shadow) continue;
        if (shadowSlotCount >= Scene::kMaxShadowLights) {
            outError = "updateLights: too many shadow-casting directional lights (max 4)";
            return false;
        }
        lightShadowSlot[i] = static_cast<std::int32_t>(shadowSlotCount++);
    }
    shadowCount_ = shadowSlotCount;
    float sumIntensity[2] = {0.0f, 0.0f};   // §2：方向灯 ΣI 按组累计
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
        if (lights[i].type == 0)
            d2[3] = static_cast<float>(lightShadowSlot[i] + 1);
        else
            d2[3] = (lights[i].range > 0.0f) ? (1.0f / lights[i].range) : 0.0f;
        d3[0] = static_cast<float>(lights[i].group < 0 ? 0 : lights[i].group);
        if (lights[i].type == 0) {
            const std::uint32_t g = (lights[i].group > 0) ? 1u : 0u;
            sumIntensity[g] += lights[i].intensity;
        }
        // M-LTC0：矩形面光（type=2）不计入 pointCount（[0].w 语义 = 点光数，
        // 面光 type 判定在 shader 走专属分支，与该 uniform 判据无关）。
        else if (lights[i].type == 1) ++pointCount;
    }
    lightData[2] = (sumIntensity[0] > 0.0f) ? (1.0f / sumIntensity[0]) : 0.0f;
    lightData[3] = static_cast<float>(pointCount);
    lightData[4] = (sumIntensity[1] > 0.0f) ? (1.0f / sumIntensity[1]) : 0.0f;
    sceneLightInvSumI_  = lightData[2];
    sceneLightInvSumI1_ = lightData[4];
    // M-LTC0：updateLights 同步矩形面光 b3 快照（状态翻转打一次日志）。
    {
        const bool hadRect = hasRectLight_;
        hasRectLight_ = packRectLightCB(lights, lightCount, rectCbData_);
        if (hasRectLight_ != hadRect)
            nl::core::log::infoCh("scene", "ltc: rect light ",
                                  hasRectLight_ ? "active" : "removed",
                                  " (updateLights)");
    }

    // §2.8 铁律同 updateObjects：单 upload 命令列表一次 open/close/execute，
    // 帧内不开第二列表（viewer 帧首调用，renderFrame 随后才开 frameCmd_）。
    nvrhi::CommandListHandle upload = device->createCommandList();
    upload->open();
    // editor 轨 M-E7 合并修正：initScene 的 permanent SRV|CopyDest 已被 M-NL2-C
    // tracking 模型 supersedes（permanent 不插 barrier 与天气链冲突）——本直刷
    // 列表须自行声明 tracking 初值 = CopyDest（writeBuffer require 覆盖；列表
    // 末态 CopyDest，draw 列表 require(SRV) 自动插 barrier。M-E7 探针
    // "Unknown prior state of buffer SceneLights" → Device Removed 实锤）。
    upload->beginTrackingBufferState(sceneLights_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(sceneLights_, lightData.data(), lightData.size() * sizeof(float));
    upload->close();
    device->executeCommandList(upload);
    return true;
}

// M-ASG1 §1：ECS 逐实例属性表上传（updateLights 同款单 upload 列表纪律）。
// attrs.size() ≤ 场景实例数（短表尾部补 0 = 全局行为）；仅 sceneMode 可用。
bool Scene::setObjectAttrs(nvrhi::IDevice* device,
                           const std::vector<std::uint32_t>& attrs, std::string& outError) {
    if (!device) { outError = "setObjectAttrs: device null"; return false; }
    if (!objAttrs_) { outError = "setObjectAttrs: obj attrs buffer not initialized (initScene first)"; return false; }
    if (attrs.size() > sceneInstanceCapacity_) {
        outError = "setObjectAttrs: attrs size " + std::to_string(attrs.size()) +
                   " exceeds instance capacity " + std::to_string(sceneInstanceCapacity_);
        return false;
    }
    std::vector<std::uint32_t> data(sceneInstanceCapacity_, 0u);
    std::copy(attrs.begin(), attrs.end(), data.begin());
    nvrhi::CommandListHandle upload = device->createCommandList();
    upload->open();
    upload->beginTrackingBufferState(objAttrs_, nvrhi::ResourceStates::CopyDest);
    upload->writeBuffer(objAttrs_, data.data(), data.size() * sizeof(std::uint32_t));
    upload->close();
    device->executeCommandList(upload);
    objAttrsTrackSRV_ = false;   // upload 列表末态 = CopyDest（draw 列表声明用）
    return true;
}

// ---- M-RD-RENDER（并链）：sceneMode_ 混合渲染的 nanite 静态城绘制 ----
// 与既有 pulling 路径的「cb → visConstants → water → clear vis → visRaster →
// writeResolveConstants → matResolve」段逐行同源（viewer 路径零改动；本入口
// 仅由 Scene::draw 的 sceneMode_ 混合段调用）。差异只有一处：mvp/eye 来自
// naniteOffset 平移副本（ECS 实体已减 cityCenter，nmesh 仍在 roadnet 空间）。
bool Scene::drawNaniteStatic(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* swapchainFb,
                             nvrhi::IFramebuffer* sceneFb,
                             const nvrhi::Viewport& viewport, const FrameParams& params,
                             std::string& outError) {
    if (!visRasterPSO_ || !matResolvePSO_) {
        outError = "visbuf/pulling pipelines not ready (init missing?)";
        return false;
    }
    if (!ensureVisbufTargets(visbufDevice_, viewport.maxX - viewport.minX,
                             viewport.maxY - viewport.minY, outError)) {
        return false;
    }

    // 坐标系平移：clip = M_ecs * (v_roadnet + offset)，offset = -cityCenter
    //（列主序：乘 T(offset) 只改第 4 列 = M_ecs.col3 + M_ecs.col0..2 · offset）。
    // eye 同步还原回 roadnet 空间（writeResolveConstants 的雾/高光消费）。
    FrameParams pull = params;
    {
        const float* o = params.naniteOffset;
        const float* m = params.mvp;
        float p[16];
        for (int c = 0; c < 3; ++c)
            for (int r = 0; r < 4; ++r) p[c * 4 + r] = m[c * 4 + r];
        for (int r = 0; r < 4; ++r)
            p[12 + r] = m[12 + r] + m[0 * 4 + r] * o[0] + m[1 * 4 + r] * o[1]
                      + m[2 * 4 + r] * o[2];
        std::memcpy(pull.mvp, p, sizeof(p));
        // M-RD-RENDER：eye 还原走独立字段（ECS→roadnet = +cityCenter；与 mesh
        // 平移是两个量——错用会把雾的 L 多算 recentre 原点偏移的 12km）。
        pull.eye[0] = params.eye[0] + params.naniteEyeShift[0];
        pull.eye[1] = params.eye[1] + params.naniteEyeShift[1];
        pull.eye[2] = params.eye[2] + params.naniteEyeShift[2];
    }

    // (1) b0 MVP（visbuf.slang / material.slang 的 b0 与 model.slang 同 160B 布局）。
    SceneConstants cb{};
    std::memcpy(cb.mvp, pull.mvp, sizeof(cb.mvp));
    std::memcpy(cb.model, pull.model, sizeof(cb.model));
    std::memcpy(cb.lightDir, pull.lightDir, sizeof(cb.lightDir));
    cb.options[0] = static_cast<float>(pull.shading);
    if (probe_ && pull.probeGather && tlasReady_) cb.options[2] = 1.0f;
    cmd->writeBuffer(constants_, &cb, sizeof(cb));

    // (2) b1 = (宽, 高, 可视化档, 未用)。
    const float vc[4] = {static_cast<float>(visW_), static_cast<float>(visH_),
                         static_cast<float>(pull.visVizMode), 0.f};
    cmd->writeBuffer(visConstants_, vc, sizeof(vc));

    // M-WAT1：水体 CB（288B）必须在 raster 之前写（vsVisRaster 首次绑定消费）。
    writeWaterConstants(cmd, pull);

    // (3) clear = max（VIS_EMPTY 哨兵，同既有路径）。
    cmd->clearBufferUInt(visBuffer_, 0xFFFFFFFFu);

    // (4) 簇光栅：PS 对 u64 做 InterlockedMin，深度测试照旧。与既有路径一致，
    // visRaster 画进 swapchain fb（PSO 按 RGBA8 info 建）；产物是 vis buffer，
    // 颜色/深度随后被 matResolve 与 presentTonemap 覆写。
    nvrhi::GraphicsState rstate;
    rstate.setPipeline(visRasterPSO_)
          .setFramebuffer(swapchainFb)
          .addBindingSet(visRasterSet_)
          .setIndexBuffer(nvrhi::IndexBufferBinding()
              .setBuffer(identityIndex_).setFormat(nvrhi::Format::R32_UINT)
              .setOffset(0));
    rstate.viewport.addViewportAndScissorRect(viewport);
    rstate.setIndirectParams(indirectArgs_);
    cmd->setGraphicsState(rstate);
    noteDraw();
    cmd->drawIndexedIndirect(0, 1);

    // (5) 材质反解：全屏大三角，逐像素 vis → 顶点拉取 → 材质着色进 HDR；
    // 空 vis 像素 discard（天穹/clear 色透出）。
    writeResolveConstants(cmd, pull);
    // M-ASG2：--gtao 走 MRT2 变体（gtaoFb_ = hdr + 法线 RT；gtao 关 = 原 fb
    // 原 PSO 一字不动——bytes 保形闸）。法线 RT 每帧清零：全零 = 「无法线」
    // 标记（VIS_EMPTY discard 不写 + ECS forward 叠画无 MRT2 → 深度 3-tap 回退）。
    bool gtaoActive = false;
    if (params.gtao) {
        std::string gErr;
        if (!ensureGtaoTargets(t0Device_, viewport.maxX - viewport.minX,
                               viewport.maxY - viewport.minY, gErr)) {
            nl::core::log::deviceError("gtao", gErr);
        } else {
            const nvrhi::TextureSubresourceSet allSub(0,
                nvrhi::TextureSubresourceSet::AllMipLevels, 0,
                nvrhi::TextureSubresourceSet::AllArraySlices);
            cmd->setTextureState(gtaoNormal_, allSub, nvrhi::ResourceStates::RenderTarget);
            cmd->clearTextureFloat(gtaoNormal_, nvrhi::AllSubresources, nvrhi::Color(0.f));
            gtaoActive = true;
        }
    }
    nvrhi::GraphicsState mstate;
    if (gtaoActive) mstate.setFramebuffer(gtaoFb_); else mstate.setFramebuffer(sceneFb);
    mstate.setPipeline(gtaoActive ? matResolveGtaoPSO_ : matResolvePSO_)
          .addBindingSet(matResolveSet_);
    mstate.viewport.addViewportAndScissorRect(viewport);
    cmd->setGraphicsState(mstate);
    nvrhi::DrawArguments margs;
    margs.setVertexCount(3);
    noteDraw();
    cmd->draw(margs);
    if (gtaoActive) {
        // matResolve 写完 → 法线 RT 转回 SRV（drawGtao csGtao 的 t1 消费态；
        // 帧末声明态与 keepInitialState 对齐）。
        const nvrhi::TextureSubresourceSet allSub(0,
            nvrhi::TextureSubresourceSet::AllMipLevels, 0,
            nvrhi::TextureSubresourceSet::AllArraySlices);
        cmd->setTextureState(gtaoNormal_, allSub, nvrhi::ResourceStates::ShaderResource);
    }
    return true;
}

void Scene::draw(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* framebuffer,
                 const nvrhi::Viewport& viewport, const FrameParams& params) {
    if (!ready() || !framebuffer) return;
    // M-NL0：bloom 帧参数成员化——presentTonemap 7 处调用点零签名改动，
    // raster/rt/shadow 全链共用（applyBloom 在 presentTonemap 内部一处生效）。
    bloomEnable_ = params.bloomEnable;
    bloomThreshold_ = params.bloomThreshold;
    bloomWeight_ = params.bloomWeight;
    // M-NL1：godrays 帧参数成员化；光源可见性每帧重算（rt/shadow 链不进
    // sceneMode_ 分支 → 恒 false → 复合权重 0，呈现路径零扰动）。
    godraysEnable_ = params.godraysEnable;
    godraysWeight_ = params.godraysWeight;
    godLightVisible_ = false;
    // M-TR0 K1: reset happens in backend recordFrame (frame start).
    // M-PERF1：--pass-timing 单向锁存（开了不关；query 由 pollPassTimers 懒建，
    // 晚一帧可接受）。开关关 = 一行都不执行 = 渲染路径零变化（Q-P5 零基线扰动）。
    if (params.passTiming) passTimingWanted_ = true;

    // ---- M-FT1（FEATURE-TOGGLES-PLAN §5/§6，2026-11-30 拍板 Q3=A）：开关过渡集中段
    //（UE PassSequence.SetEnabled / Carrot setCondition 同款的编排层 CPU 裁决位）。
    // 唯一有跨帧中间态的是时域链：filterTemporal 关掉必须单帧失效 history——
    // temporalHistoryValid_=false 使再开首帧走既有「双 history 清零 + validHistory=0」
    // 重建路（drawFilterTemporal 首帧清零闸复用，零新增 GPU 资源）；cityVelHasPrev_
    // =false 使城市 velocity 重投影回首帧恒等（hasPrev 分支复用）。关着时逐帧置
    // false 幂等无副作用（两成员只被 filterTemporal 开时的 filter/cityVel 块读）。
    // 其余开关（bloom/godrays/ssr/gtao/froxel/cityGi/filterSpatial/filterReject/
    // vsm/hiz/mirror/pip/particles）消费点既有 gate 即整跳、无跨帧中间态——关闭
    // 语义见 PLAN §6 表，此处不重复落闸（「不搬既有代码」纪律）。
    if (!params.filterTemporal) {
        temporalHistoryValid_ = false;
        cityVelHasPrev_ = false;
    }

    // ---- M-FT2（Q5=A）：r.water 每帧受控写 indirectArgs_——水簇在 identity/visbuf
    // 路径的 instance 数决定水几何是否被绘制：关 = shrink 到网格簇数（几何从根上
    // 消失 = 等价无水体基线），开 = 全量。仅水场景走此路（非水场景 args 钉
    // permanent、零改动零开销；水场景不钉 permanent，CopyDest→IndirectArgument
    // 受控三态与 cull 分支同口径）。水场景恒拉取本帧值，无过渡态。
    if (waterClusterCount_ > 0) {
        nvrhi::DrawIndexedIndirectArguments a = visbufArgsFull_;
        if (!waterEnable_)
            a.instanceCount = visbufArgsFull_.instanceCount - waterClusterCount_;
        cmd->beginTrackingBufferState(indirectArgs_, nvrhi::ResourceStates::CopyDest);
        cmd->writeBuffer(indirectArgs_, &a, sizeof(a));
        cmd->setBufferState(indirectArgs_, nvrhi::ResourceStates::IndirectArgument);
    }

    // M8.2：rt 模式——不走光栅化路径，compute RayQuery 调试射线 + 全屏呈现
    //（buildTlasFrame 已在 recordFrame 里先记录，同列表顺序保证射线打本帧 TLAS）。
    if (rt_) {
        drawRt(cmd, framebuffer, viewport, params);
        return;
    }

    // T0 T2：raster 主路径（sceneMode/cull/lod/hiz/skin）渲到离屏 HDR——懒建
    // ensureRtTargets（rt/shadow 在各自分支懒建、reference 在 initReference 建，
    // 均自管呈现，不在此列）。管线按 R11G11B10+D32 fbInfo 重建（hdrInfo，见
    // ensurePipelines），故 raster 各模式必须走 HDR 帧缓冲——直渲 RGBA8 swapchain
    // 会因 PSO 格式失配报 validation 错。建失败则回落直渲（t0Active=false）。
    std::string t0Err;
    bool t0Active = false;
    nvrhi::IFramebuffer* sceneFb = framebuffer;
    if (!rt_ && !shadow_ && !reference_ && framebuffer) {
        if (!hdrSceneColor_) {
            if (!t0Device_) {
                nl::core::log::deviceError("t0", "device not captured yet");
            } else {
                const float vpW = viewport.maxX - viewport.minX;
                const float vpH = viewport.maxY - viewport.minY;
                if (ensureRtTargets(t0Device_, vpW, vpH, t0Err))
                    nl::core::log::infoCh("scene", "t0: offscreen HDR scene targets ready (raster path)");
                else
                    nl::core::log::deviceError("t0", t0Err);
            }
        }
        t0Active = hdrSceneFb_ && t0Depth_ && hdrSceneColor_;
        if (t0Active) sceneFb = hdrSceneFb_;
        if (t0Active && !beginHdrSceneTarget(cmd, params.clearColor, t0Err)) {
            t0Active = false;
            sceneFb = framebuffer;
            nl::core::log::deviceError("t0", t0Err);
        }
    }

    // M-E1b.1：ECS 场景路径——逐 batch 绑定各自的 set/VB/IB/t5 实例缓冲，
    // drawIndexed 的 SV_InstanceID 从 0 起，直接按 id*5 寻址本 batch 实例数据。
    // 不设 startInstanceLocation：DX12 不把 StartInstanceLocation 计入 SV_InstanceID，
    // 旧实现多 batch 时所有批次都读实例槽 0（详见第 5 步与 MILESTONES 踩坑）。
    if (sceneMode_) {
        // ---- M-CITY-LIT：--gi 城市探针 GI。渲染前 ensure（ambient 置零闸需要
        // cityGiActive_ 提前就位）；渲染后 runCityGi 四连（compose 在 tonemap 前，
        // probe gather 同款契约）。t0Active = 离屏 HDR 目标就绪（velocity_ 同批建）。
        if (params.cityGi && !cityGiFailed_ && t0Active && cityTlasReady_) {
            std::string giErr;
            const std::uint32_t giW = static_cast<std::uint32_t>(viewport.maxX - viewport.minX);
            const std::uint32_t giH = static_cast<std::uint32_t>(viewport.maxY - viewport.minY);
            if (!ensureCityGi(t0Device_, giW, giH, params, giErr)) {
                nl::core::log::deviceError("city-gi", giErr);
                cityGiFailed_ = true;   // 一次性报错，后续帧静默降级纯直光
            }
        }
        // ---- M-NL1：最强点光源屏幕投影（单光源首版，草案 §M-NL1 拍板口径）。
        // 得分 = intensity × 亮度权重（Rec.709）；clip = mvp·p（列主序，
        // vsScene 的 mul(g_mvp, float4(world,1)) 同式）。视锥外/相机后 → 当帧
        // 不可见 = 复合权重 0（radial 结果不作数）。
        if (godraysEnable_ && !sceneLightDescs_.empty()) {
            const SceneLightDesc* best = nullptr;
            float bestScore = -1.0f;
            for (const SceneLightDesc& l : sceneLightDescs_) {
                if (l.type != 1) continue;
                const float lum = 0.2126f * l.color[0] + 0.7152f * l.color[1]
                                + 0.0722f * l.color[2];
                const float score = l.intensity * lum;
                if (score > bestScore) { bestScore = score; best = &l; }
            }
            if (best) {
                const float* m = params.mvp;   // 列主序 m[col*4+row]
                const float x = best->position[0], y = best->position[1], z = best->position[2];
                const float cx = m[0]*x + m[4]*y + m[8]*z + m[12];
                const float cy = m[1]*x + m[5]*y + m[9]*z + m[13];
                const float cz = m[2]*x + m[6]*y + m[10]*z + m[14];
                const float cw = m[3]*x + m[7]*y + m[11]*z + m[15];
                if (cw > 1e-6f) {
                    const float nx = cx / cw, ny = cy / cw, nz = cz / cw;
                    // NDC z ∈ (0,1)（0=近 1=远，D3D 口径）；xy 留 0.3 出屏余量
                    //（光源略出屏仍有光束贡献）。
                    if (nz > 0.0f && nz < 1.0f &&
                        std::fabs(nx) < 1.3f && std::fabs(ny) < 1.3f) {
                        // M-NL2 诊断：首帧光源入选快照（uv/ndc/半径），定位
                        // 「--godrays 静默无效」族（后续项：放宽出屏余量拍板）。
                        static bool godDiagLogged_ = false;
                        if (!godDiagLogged_) {
                            // writeCh 是 stream 风格（os << ...），禁 printf 格式串。
                            std::ostringstream godOs;
                            godOs << "light picked: pos=(" << x << "," << y << "," << z
                                  << ") ndc=(" << nx << "," << ny << "," << nz << ")";
                            nl::core::log::infoCh("godrays", godOs.str());
                            godDiagLogged_ = true;
                        }
                        godLightNdc_[0] = nx; godLightNdc_[1] = ny; godLightNdc_[2] = nz;
                        godLightUv_[0] = nx * 0.5f + 0.5f;
                        godLightUv_[1] = 0.5f - ny * 0.5f;
                        const float dx = x - params.eye[0], dy = y - params.eye[1],
                                    dz = z - params.eye[2];
                        const float dist = std::sqrt(dx*dx + dy*dy + dz*dz);
                        // 角半径：光源发射体是小灯珠（range 是衰减半径不是发光
                        // 面尺寸）——按 range/dist 的 1/6 缩放并 clamp 到小带
                        //（0.06 上限实测仍过大：方形核心淹没模型，二次收敛）；
                        // x 轴按视口纵横比换算保屏幕圆。
                        float radY = (dist > 1e-4f)
                            ? best->range * params.projYScale / dist * 0.1667f : 0.02f;
                        radY = std::min(std::max(radY, 0.008f), 0.03f);
                        const float vpW = viewport.maxX - viewport.minX;
                        const float vpH = viewport.maxY - viewport.minY;
                        const float radX = (vpW > 1e-4f) ? radY * (vpH / vpW) : radY;
                        godLightRadNdc_[0] = radX; godLightRadNdc_[1] = radY;
                        godLightColor_[0] = best->color[0];
                        godLightColor_[1] = best->color[1];
                        godLightColor_[2] = best->color[2];
                        // 当帧相机 mvp 快照（occl 几何 pass 的 b0；applyGodRays 消费）
                        std::memcpy(godViewProj_, params.mvp, sizeof(godViewProj_));
                        godLightVisible_ = true;
                    } else {
                        // M-NL2 诊断：拒绝原因首帧一次（NDC 出界族定位）。
                        static bool godRejLogged_ = false;
                        if (!godRejLogged_) {
                            std::ostringstream godOs;
                            godOs << "light rejected: pos=(" << x << "," << y << "," << z
                                  << ") cw=" << cw << " ndc=(" << nx << "," << ny << "," << nz << ")";
                            nl::core::log::infoCh("godrays", godOs.str());
                            godRejLogged_ = true;
                        }
                    }
                }
            }
        }
        // ---- M-E1b.5：instances 状态如实登记（不设 permanent，见 initScene 注释）。
        // 跟踪态不跨命令列表（NVRHI commandListSubmitted 清空），每个新列表必须在
        // 首次绑定前声明当前态；SRV 绑定的 require 由 tracker 插 barrier，列表
        // 末态 = SRV。
        const nvrhi::ResourceStates instState = instanceTrackSRV_
            ? nvrhi::ResourceStates::ShaderResource
            : nvrhi::ResourceStates::CopyDest;
        for (const SceneMeshBatch& batch : sceneBatches_)
            cmd->beginTrackingBufferState(batch.instances, instState);

        // ---- M-SC-SH（缓解包③）：影锥跟眼。init 视锥包全场 AABB——城市 2~3km
        // 尺度下 1024² 阴影图 ≈ 0.3 texel/m，楼影糊成雾（M-CITY-LIT 实拍）。场景
        // 半径 >500m（城市场景）时每帧按 eye 重算正交视锥：半宽 clamp 到
        // min(init half, 180m)，深度范围沿用 init AABB（局部子域必在其中），灯眼
        // = eye - dir×initDist。小场景（ecs-e1b 基线，半径个位数）门控不触发 →
        // shadowViewProj_ 保持 init 值 bytes 保形。shadow pass 与下方 b2 同源同帧。
        if (shadowCount_ > 0 && sceneShadowHalf_ > 500.0f) {
            const float half = std::min(sceneShadowHalf_, 180.0f);
            float ortho[16];
            shadowOrtho(-half, half, -half, half, sceneShadowNear_, sceneShadowFar_, ortho);
            for (std::uint32_t s = 0; s < shadowCount_; ++s) {
                const float* dir = sceneShadowDir_[s];
                const float eyeL[3] = { params.eye[0] - dir[0] * sceneShadowDist_,
                                        params.eye[1] - dir[1] * sceneShadowDist_,
                                        params.eye[2] - dir[2] * sceneShadowDist_ };
                float up[3] = { 0.0f, 1.0f, 0.0f };
                if (std::fabs(dir[1]) > 0.99f) { up[1] = 0.0f; up[2] = 1.0f; }
                float view[16];
                shadowLookAt(eyeL, params.eye, up, view);
                shadowMul(ortho, view, shadowViewProj_[s]);
            }
        }

        // ---- M-E1b.4：b2 阴影常量 + 阴影图状态登记（无条件做——主 pass 恒绑定
        // b2/t7，无阴影场景也要写零版 b2（enabled=0 → psScene 阴影分支不进、
        // factor 恒 1.0）并登记纹理状态，否则 volatile CB 未写即用 = NVRHI 报错）。
        ShadowConstantsCB sc{};
        // M-ASG0：params.w = 硬件比较 PCF 旗标（仅 dxil 树置 1——SPIR-V 产物
        // 无 SampleCmp 分支；Vulkan 侧恒 0 = 回落手工 3×3，Q2 拍板）。
        const bool shadowHwPcf = params.shadowHw && (shaderSuffix_ == "dxil");
        for (std::uint32_t s = 0; s < shadowCount_; ++s) {
            std::memcpy(sc.viewProj[s], shadowViewProj_[s], sizeof(sc.viewProj[s]));
            sc.params[s][0] = 1.0f;
            sc.params[s][1] = shadowBias_[s];
            sc.params[s][2] = 1024.0f;   // 与 shadowMap_ 尺寸一致
            sc.params[s][3] = shadowHwPcf ? 1.0f : 0.0f;
        }
        cmd->writeBuffer(shadowConstants_, &sc, sizeof(sc));
        // 本命令列表先登记阴影图初始状态（NVRHI 校验：未知 prior state 报错）。
        cmd->beginTrackingTextureState(shadowMap_,
            nvrhi::TextureSubresourceSet(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                         0, nvrhi::TextureSubresourceSet::AllArraySlices),
            nvrhi::ResourceStates::ShaderResource);

        // M-TOOL2：热更置空 pipelineShadow_ 后此处懒建重建（失败只报一次，
        // 本帧跳过阴影 pass，与 mirror/pip 失败锁存同款纪律）。
        if (shadowCount_ > 0 && !pipelineShadow_ && !shadowPsoFailed_) {
            std::string shErr;
            if (!ensureShadowPipeline(t0Device_, shErr)) {
                shadowPsoFailed_ = true;
                nl::core::log::deviceError("shadow", shErr);
            }
        }
        // ---- shadow passes（先于主 pass；clear 在任何 setGraphicsState 之前——
        // 与 visbuf clearBufferUInt 同款 Vulkan render pass 纪律）。
        // 每阴影灯一层 R32F：clear=1.0（最远）→ 渲染深度 → 状态切回 SRV 供 psScene。
        if (shadowCount_ > 0 && pipelineShadow_) {
            for (std::uint32_t s = 0; s < shadowCount_; ++s) {
                cmd->clearTextureFloat(shadowMap_,
                    nvrhi::TextureSubresourceSet(0, 1, s, 1), nvrhi::Color(1.0f));
            }
            cmd->setTextureState(shadowMap_,
                nvrhi::TextureSubresourceSet(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                             0, nvrhi::TextureSubresourceSet::AllArraySlices),
                nvrhi::ResourceStates::RenderTarget);

            SceneConstants lcb{};   // b0 g_mvp = lightViewProj（shadow pass 语义）
            // G6.6：g_mvp 在 slang 侧按行主序解释（vsScene 同款；游戏相机矩阵
            // 也按转置组合）——列主序的 shadowViewProj_ 必须转置后写入，否则
            // 阴影图深度整体错乱（接收侧 b2 已声明 column_major，两侧口径一致）。
            for (std::uint32_t s = 0; s < shadowCount_; ++s) {
                for (int c = 0; c < 4; ++c)
                    for (int r = 0; r < 4; ++r)
                        lcb.mvp[r * 4 + c] = shadowViewProj_[s][c * 4 + r];
                cmd->writeBuffer(shadowLightCB_, &lcb, sizeof(lcb));
                for (const SceneMeshBatch& b : sceneBatches_) {
                    if (b.alphaBlend) continue;   // G8：网面深度图=实心阴影板，不进 shadow pass
                    nvrhi::GraphicsState state;
                    state.setPipeline(pipelineShadow_)
                         .setFramebuffer(shadowFb_[s])
                         .addBindingSet(b.shadowSet)
                         .addVertexBuffer(nvrhi::VertexBufferBinding()
                             .setBuffer(b.vb).setSlot(0).setOffset(0))
                         .setIndexBuffer(nvrhi::IndexBufferBinding()
                             .setBuffer(b.ib).setFormat(nvrhi::Format::R32_UINT).setOffset(0));
                    state.viewport.addViewportAndScissorRect(
                        nvrhi::Viewport(1024.0f, 1024.0f));
                    cmd->setGraphicsState(state);
                    nvrhi::DrawArguments args;
                    args.setVertexCount(b.indexCount)
                        .setInstanceCount(b.instanceCount);
                    noteDraw();  // M-TR0 K1: draw-call counter
                    cmd->drawIndexed(args);
                }
            }
            cmd->setTextureState(shadowMap_,
                nvrhi::TextureSubresourceSet(0, nvrhi::TextureSubresourceSet::AllMipLevels,
                                             0, nvrhi::TextureSubresourceSet::AllArraySlices),
                nvrhi::ResourceStates::ShaderResource);
        }

        SceneConstants cb{};
        std::memcpy(cb.mvp, params.mvp, sizeof(cb.mvp));
        const float identity[16] = { 1.f, 0.f, 0.f, 0.f,   // model = 单位阵
                                     0.f, 1.f, 0.f, 0.f,   //（世界矩阵在 vsScene 里乘）
                                     0.f, 0.f, 1.f, 0.f,
                                     0.f, 0.f, 0.f, 1.f };
        std::memcpy(cb.model, identity, sizeof(cb.model));
        std::memcpy(cb.lightDir, params.lightDir, sizeof(cb.lightDir));  // w = ambient（viewer 透传）
        // M-ASG1 §0：psScene 读 g_options.x（mode 6 = 场景 toon；缺省 0 = 与旧
        // 写死 0.0f 逐字节一致——保形条款）。描边宽度走 g_options.w 符号位编码
        //（与 glTF draw 12613 同式；缺省 outlineWidth=0 不写 = 原值 0）。
        cb.options[0] = static_cast<float>(params.shading);
        if (params.outlineWidth > 0.0f)
            cb.options[3] = params.outlineScreen ? -params.outlineWidth : params.outlineWidth;
        cmd->writeBuffer(constants_, &cb, sizeof(cb));   // volatile CB 每帧写一版（maxVersions=16）

        // M-NL2 后续（拍板 B）：sceneLights_ 不设 permanent（E1b.5 instances 同款
        // 教训）——跟踪态不跨命令列表，每个新列表在首次绑定前声明当前态。
        cmd->beginTrackingBufferState(sceneLights_,
            sceneLightsSRV_ ? nvrhi::ResourceStates::ShaderResource
                            : nvrhi::ResourceStates::CopyDest);
        // M-ASG1 §1：objAttrs_ 同款声明（setObjectAttrs/init 末态 CopyDest、
        // draw 后 SRV，序列由 objAttrsTrackSRV_ 完全确定）。
        cmd->beginTrackingBufferState(objAttrs_,
            objAttrsTrackSRV_ ? nvrhi::ResourceStates::ShaderResource
                              : nvrhi::ResourceStates::CopyDest);
        // 天气激活时 scene 链 ambient 随昼因子调制——灯缓冲头 [0].y =
        // sceneAmbient_ × scale（psScene 的 g_lights[0].y 唯一 ambient 源）。
        // scale==1（非天气/白天全量）时零写入：灯缓冲保持 init upload 值，历史
        // 用例 bytes 保形。writeBuffer 对非 hostAccessible buffer 走 NVRHI 内部
        // upload 暂存 + CopyBufferRegion（require CopyDest 插 barrier）——最初
        // 直接报错是 init 设了 permanent 拦截 require，非 writeBuffer 能力问题。
        if (shouldCityGi(params)) {  // M-FT2：集中裁决（原 params.cityGi && cityGiActive_）
            // M-CITY-LIT：GI 接管间接光——psScene ambient 置零（g_lights[0].y
            // 唯一 ambient 源；probe gather「真替换」Q13-2 同款口径）。
            // M-ASG1 §2：头部 8 floats（+组 1 归一化因子快照）。
            const float head[8] = { static_cast<float>(sceneLightCount_), 0.0f,
                                    sceneLightInvSumI_,
                                    static_cast<float>(sceneLightPointCount_),
                                    sceneLightInvSumI1_, 0.0f, 0.0f, 0.0f };
            cmd->writeBuffer(sceneLights_, head, sizeof(head));
        } else if (params.weatherAmbientScale != 1.0f) {
            const float head[8] = { static_cast<float>(sceneLightCount_),
                                    sceneAmbient_ * params.weatherAmbientScale,
                                    sceneLightInvSumI_,
                                    static_cast<float>(sceneLightPointCount_),
                                    sceneLightInvSumI1_, 0.0f, 0.0f, 0.0f };
            cmd->writeBuffer(sceneLights_, head, sizeof(head));
        }
        sceneLightsSRV_ = true;   // 本列表末态 = SRV（绑定 require / 显式转换已插 barrier）

        // M-E1b.3：b1 每帧写相机世界坐标（psScene 视向量 V 来源）。
        // M-ASG1 §0：toon 场景参数同版写入（shadeToonScene 消费 g_toonP/g_toonP2，
        // 与 glTF 路径 draw() 的 b1 写点同源字段）。缺省全 0 = 与旧写法逐字节一致。
        LightConstants lc{};
        // M-EXT0：glTF 模型探针模式（非 reference/shadow/pulling 分支）的唯一 b1
        // 写点——此前只填 camera/toon，lightColor 恒 {0}（零初始化）→ 模型模式
        // 永远无直射光、--sun 覆写无效（2026-11-27 --sun 5 哈希不变实锤）。
        // 补 lightDirW/lightColor（writeResolveConstants 10056 同源字段）；
        // 城市路径 drawShadow→writeResolveConstants 后写覆盖，最终值不变零回归。
        lc.lightDirW[0] = params.lightDir[0];
        lc.lightDirW[1] = params.lightDir[1];
        lc.lightDirW[2] = params.lightDir[2];
        lc.lightDirW[3] = params.lightDir[3];     // w = scene.ambient（shader sceneAmb）
        lc.lightColor[0] = params.weatherSunCol[0];
        lc.lightColor[1] = params.weatherSunCol[1];
        lc.lightColor[2] = params.weatherSunCol[2];
        lc.lightColor[3] = 2.5f * params.weatherSunIntensity;
        lc.cameraPos[0] = params.eye[0];
        lc.cameraPos[1] = params.eye[1];
        lc.cameraPos[2] = params.eye[2];
        lc.toonParams[0] = params.toonSoft;
        lc.toonParams[1] = params.toonTint[0];
        lc.toonParams[2] = params.toonTint[1];
        lc.toonParams[3] = params.toonTint[2];
        lc.toonP2[0] = params.toonTintStrength;
        lc.toonP2[1] = params.toonRamp ? 1.0f : 0.0f;
        lc.toonP2[2] = static_cast<float>(toonRampWidth_);
        cmd->writeBuffer(lightConstants_, &lc, sizeof(lc));

        // M-LTC0：b3 矩形面光 CB 每帧写一版（volatile 恒绑定纪律；无面光 =
        // rectCbData_ 全 0 快照，shader 分支死码，输出与 E1b.3 逐字节一致）。
        cmd->writeBuffer(rectLightCB_, rectCbData_, sizeof(rectCbData_));

        // M-NL2 后续（拍板 B）：sceneLights_ 不设 permanent（E1b.5 instances 同款
        // 教训）——跟踪态不跨命令列表，每个新列表在首次绑定前声明当前态。
        cmd->beginTrackingBufferState(sceneLights_,
            sceneLightsSRV_ ? nvrhi::ResourceStates::ShaderResource
                            : nvrhi::ResourceStates::CopyDest);
        // M-LTC0：LUT 同款声明——首个场景列表声明 CopyDest（init upload 末态），
        // 绑定 require 转 SRV；ltcLutSRV_ 置位后恒 SRV（零转换）。
        cmd->beginTrackingBufferState(ltcLutBuf_,
            ltcLutSRV_ ? nvrhi::ResourceStates::ShaderResource
                       : nvrhi::ResourceStates::CopyDest);
        ltcLutSRV_ = true;   // 本列表 batch set 绑定 require(SRV) 后末态 = SRV

        nvrhi::GraphicsPipelineHandle pipeline = params.wireframe
            ? (params.cullBack ? pipelineSceneWireBack_ : pipelineSceneWireNone_)
            : (params.cullBack ? pipelineSceneBack_ : pipelineSceneNone_);
        if (!pipeline) return;

        // ---- M-NL2-C：--sky-bg 天穹背景（clear 之后、几何之前；Q14-4 probe 链
        // 同口径：远平面反投影 → skyGradientParams → applyHeightFog，直写不调
        // gamma）。仅 t0Active（HDR 离屏链）生效——直渲 swapchain 回落态跳过
        //（PSO 与 hdr 格式锁定）。缺省关 = 整块不执行，历史基线一像素不动。
        if (t0Active && params.sceneSkyBg && pipelineSkyBg_) {
            // 一次性条件锚（只在 pass 实跑时打——缺省关的用例日志零变化）。
            static bool skyCondLogged = false;
            if (!skyCondLogged) {
                skyCondLogged = true;
                nl::core::log::infoCh("scene", "skybg pass on: t0=1 pso=1");
            }
            nl::math::Mat4 vp{};
            std::memcpy(vp.m, params.mvp, sizeof(vp.m));   // scene 链 g_mvp = viewProj
            const nl::math::Mat4 invVP = nl::math::inverseMat4(vp);
            float skySc[36] = {};
            std::memcpy(skySc, invVP.m, sizeof(invVP.m));     // [0..15]
            skySc[16] = params.eye[0]; skySc[17] = params.eye[1]; skySc[18] = params.eye[2];   // [16..19]
            skySc[20] = params.weatherZenith[0]; skySc[21] = params.weatherZenith[1];
            skySc[22] = params.weatherZenith[2];                                          // [20..23]
            skySc[24] = params.weatherHorizon[0]; skySc[25] = params.weatherHorizon[1];
            skySc[26] = params.weatherHorizon[2];                                         // [24..27]
            skySc[28] = params.weatherFogDensity; skySc[29] = params.weatherFogHeight;       // [28..31]
            skySc[32] = viewport.maxX - viewport.minX;
            skySc[33] = viewport.maxY - viewport.minY;                                    // [32..35]
            cmd->writeBuffer(skyBgCB_, skySc, sizeof(skySc));
            nvrhi::GraphicsState sstate;
            sstate.setPipeline(pipelineSkyBg_)
                  .setFramebuffer(sceneFb)
                  .addBindingSet(skyBgSet_);
            sstate.viewport.addViewportAndScissorRect(viewport);
            cmd->setGraphicsState(sstate);
            nvrhi::DrawArguments sargs;
            sargs.setVertexCount(3);   // 全屏大三角（matResolve 同款）
            noteDraw();  // M-TR0 K1: draw-call counter
            cmd->draw(sargs);
        }

        // ---- M-RD-RENDER（并链）：--nanite-city 混合渲染。nanite 静态城先画
        // （visbuf/pulling 段：visRaster 写深度 → matResolve 着色进本 HDR，空
        // vis 像素 discard 让天穹透出），ECS batch（车/玩家/灯/车道线）随后用
        // 共享 t0Depth_ 深度测试叠加——楼群/地形对动态实体自然遮挡。资产由
        // backend init 在 sceneMode+pulling 组合下经 initVisbuf(pulling) 建立；
        // 未启用（visbuf_/pulling_ 之一为 false）时整块不执行，零扰动。
        if (visbuf_ && pulling_) {
            std::string naniteErr;
            if (!drawNaniteStatic(cmd, framebuffer, sceneFb, viewport, params, naniteErr))
                nl::core::log::deviceError("nanite-static", naniteErr);
            // drawNaniteStatic 覆写了两个共享 volatile CB（b0 constants_ 的 MVP 抄
            // nmesh 平移副本、b1 lightConstants_ 的 cameraPos 抄 nmesh eye）；下方
            // ECS batch（车/玩家/灯/车道线）几何在 ECS 空间，两个都要还原回
            // params 口径再画动态实体（volatile CB maxVersions=16，每帧 3 写富余）。
            SceneConstants cb{};
            std::memcpy(cb.mvp, params.mvp, sizeof(cb.mvp));
            const float identity[16] = { 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f,
                                         0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f };
            std::memcpy(cb.model, identity, sizeof(cb.model));
            std::memcpy(cb.lightDir, params.lightDir, sizeof(cb.lightDir));
            // M-ASG1 §0：与主写点同口径（mode + 描边宽符号编码；缺省全 0 保形）。
            cb.options[0] = static_cast<float>(params.shading);
            if (params.outlineWidth > 0.0f)
                cb.options[3] = params.outlineScreen ? -params.outlineWidth : params.outlineWidth;
            cmd->writeBuffer(constants_, &cb, sizeof(cb));
            writeResolveConstants(cmd, params);
        }

        // M-ASG1 §0：ECS 描边壳 pass——先画壳写深度（CullMode::Front 背面外扩），
        // 正常面后画盖掉内侧只露轮廓（绘制顺序契约同 glTF draw 12679 段）。
        // outlineWidth>0 闸门（缺省 0 = 整块不进，逐字节保形）；nanite 混合模式
        // 下壳在静态城之后、动态实体之前画（深度测试自然遮挡）。
        if (params.outlineWidth > 0.0f && pipelineOutlineScene_) {
            const float outlineColor[4] = { params.outlineColor[0], params.outlineColor[1],
                                            params.outlineColor[2], 1.0f };
            cmd->writeBuffer(outlineColorCB_, outlineColor, sizeof(outlineColor));
            for (const SceneMeshBatch& b : sceneBatches_) {
                if (b.alphaBlend) continue;   // G8：半透明网面外扩实心壳轮廓无意义，跳过
                nvrhi::GraphicsState ostate;
                ostate.setPipeline(pipelineOutlineScene_)
                     .setFramebuffer(sceneFb)
                     .addBindingSet(b.outlineSet)
                     .addVertexBuffer(nvrhi::VertexBufferBinding()
                         .setBuffer(b.vb).setSlot(0).setOffset(0))
                     .setIndexBuffer(nvrhi::IndexBufferBinding()
                         .setBuffer(b.ib).setFormat(nvrhi::Format::R32_UINT).setOffset(0));
                ostate.viewport.addViewportAndScissorRect(viewport);
                cmd->setGraphicsState(ostate);
                nvrhi::DrawArguments oargs;
                oargs.setVertexCount(b.indexCount)
                    .setInstanceCount(b.instanceCount);
                noteDraw();  // M-TR0 K1: draw-call counter
                cmd->drawIndexed(oargs);
            }
        }

        // G8 足球：opaque batch 先画（写深度），alpha BLEND batch（球网）追加在
        // 后——blend 管线深度只测不写，网面前后互透不排序直接叠加；无 blend
        // batch 时第二段循环零体（历史用例 bytes 保形）。
        for (int pass = 0; pass < 2; ++pass) {
            for (const SceneMeshBatch& b : sceneBatches_) {
                if (pass == 0 ? b.alphaBlend : !b.alphaBlend) continue;
                nvrhi::GraphicsState state;
                state.setPipeline(pass == 1 ? pipelineSceneBlend_ : pipeline)
                     .setFramebuffer(sceneFb)   // T0 T2：场景渲到离屏 HDR（t0Active=false 回落 swapchain）
                     .addBindingSet(b.set)
                     .addVertexBuffer(nvrhi::VertexBufferBinding()
                         .setBuffer(b.vb).setSlot(0).setOffset(0))
                     .setIndexBuffer(nvrhi::IndexBufferBinding()
                         .setBuffer(b.ib).setFormat(nvrhi::Format::R32_UINT).setOffset(0));
                state.viewport.addViewportAndScissorRect(viewport);
                cmd->setGraphicsState(state);
                nvrhi::DrawArguments args;
                args.setVertexCount(b.indexCount)          // drawIndexed 复用 vertexCount 表示索引数
                    .setInstanceCount(b.instanceCount);
                noteDraw();  // M-TR0 K1: draw-call counter
                cmd->drawIndexed(args);
            }
        }
        instanceTrackSRV_ = true;   // 本列表末态 = SRV（所有绑定 require 已插 barrier）
        objAttrsTrackSRV_ = true;   // M-ASG1 §1：objAttrs_ 末态同步 SRV（下帧声明用）
        // M-RT0：后视镜二次绘制——主 pass 已用 constants_ 画完，这里以 mirrorMvp
        // 覆写同一 CB 把 sceneBatches_ 再画一遍到半分辨率 mirrorFb_（旗标关 = 整块
        // 不进，逐字节保形）。present 阶段由 backend 调 presentMirror 贴角落。
        // ---- M-CITY-LIT：城市探针 GI 四连（place→trace→gather→compose），
        // compose RMW hdrSceneColor_，presentTonemap 前完成。
        if (shouldCityGi(params)) {  // M-FT2：集中裁决（原 params.cityGi && cityGiActive_）
            std::string giErr;
            if (!runCityGi(cmd, params, viewport, giErr))
                nl::core::log::deviceError("city-gi", giErr);
        }
        if (params.mirrorEnable) {
            std::string mirrorErr;
            drawMirror(cmd, params, viewport.maxX - viewport.minX,
                       viewport.maxY - viewport.minY, mirrorErr);
            if (!mirrorErr.empty()) nl::core::log::deviceError("mirror", mirrorErr);
        }
        // M-GAME2：固定机位画中画二次绘制（mirror 之后覆写同一 constants_，
        // 本帧不再画 mirror/主 pass；tonemap 前完成，present 阶段贴右上角）。
        if (params.pipEnable) {
            std::string pipErr;
            drawPip(cmd, params, viewport.maxX - viewport.minX,
                    viewport.maxY - viewport.minY, pipErr);
            if (!pipErr.empty()) nl::core::log::deviceError("pip", pipErr);
        }
        // M-ASG2：GTAO 全链（--gtao；ECS forward 叠画/cityGi 之后、tonemap 之前，
        // 深度瞬态拷贝含本帧全部几何）。仅 nanite deferred 链（visbuf_ && pulling_）
        // 消费；非 pulling 组合一次性报错（不做 forward GTAO——用户拍板口径）。
        // 关（缺省）= 一行不执行 = 冻结基线 bytes。
        if (params.gtao && !(visbuf_ && pulling_)) {
            if (!gtaoFailed_) {
                nl::core::log::deviceError("gtao",
                    "requires nanite deferred chain (--scene-nanite in viewer / --nanite-city in game)");
                gtaoFailed_ = true;
            }
        } else if (params.gtao && t0Active) {
            std::string gtaoErr;
            if (!drawGtao(cmd, params, viewport, gtaoErr))
                nl::core::log::deviceError("gtao", gtaoErr);
        }
        // M-GIV0：froxel 体积雾全链（--froxel-density > 0；GTAO 之后、tonemap
        // 之前；判定 4=α 串联介质 RMW 串接）。关（缺省 density=0）= 一行不执行
        // = 冻结基线 bytes。
        if (params.froxeDensity > 0.0f && t0Active) {
            std::string froxeErr;
            if (!drawFroxe(cmd, params, viewport, froxeErr))
                nl::core::log::deviceError("froxe", froxeErr);
        }
        // T0 T2：HDR 场景色 → swapchain 直通合成（HUD/overlay 在其后叠加）。
        if (t0Active) {
            std::string tmErr;
            if (!presentTonemap(cmd, framebuffer, viewport, tmErr))
                nl::core::log::deviceError("t0", tmErr);
        }
        return;   // sceneMode_ 分支必须 return，不走既有路径
    }

    // M4.0（S4.0）：vertex pulling 路径——无顶点缓冲，几何由 VS 从 SSBO 拉取，
    // 单 drawIndexedIndirect（instanceCount=总簇数）全簇全画。
    if (cull_) {
        // ---- M7.0（S7.0）：vis buffer 三段式（Carrot 的 clear → rasterize → debug
        // 编排；M7.1 把 debug 换成 material pass）。frustum 恒关 = 全簇全画，
        // 遮挡由硬件深度测试 + 64 位 atomicMin 共同决定。----
        if (visbuf_) {
            if (!visbufFailed_) {
                std::string visErr;
                if (!ensureVisbufTargets(visbufDevice_, viewport.maxX - viewport.minX,
                                         viewport.maxY - viewport.minY, visErr)) {
                    nl::core::log::deviceError("visbuf", visErr);
                    visbufFailed_ = true;   // 只报一次，后续帧跳过 vis 段
                }
            }
            if (!visbufFailed_ && visRasterPSO_ &&
                (shadow_ ? (directPSO_ != nullptr)
                         : (pulling_ ? (matResolvePSO_ != nullptr)
                                     : (visVizPSO_ != nullptr)))) {
                // (1) b0 只写 MVP（visbuf.slang / material.slang 的 b0 与 model.slang
                // 同 160B 布局；material.slang 的 g_options.x = 着色模式 = params.shading）。
                SceneConstants cb{};
                std::memcpy(cb.mvp, params.mvp, sizeof(cb.mvp));
                std::memcpy(cb.model, params.model, sizeof(cb.model));
                std::memcpy(cb.lightDir, params.lightDir, sizeof(cb.lightDir));
                cb.options[0] = static_cast<float>(params.shading);
                // M10.2（Q13-2）：probe gather 态把直光管线 ambient 置零
                //（model.slang psMain ambientScale 开关读 g_options.z——
                //  g_options.y 被 frustumCull clusterCount / pbr-naive 开关占用，
                //  首版误占 g_options.y 全量回归实锤后挪位）。
                if (probe_ && params.probeGather && tlasReady_)
                    cb.options[2] = 1.0f;
                cmd->writeBuffer(constants_, &cb, sizeof(cb));

                // (2) b1 = (宽, 高, 可视化档, 未用)。宽高用 float 传递，像素数
                // ≤2^24 时无损；shader 侧 uint() 还原。
                const float vc[4] = {static_cast<float>(visW_), static_cast<float>(visH_),
                                     static_cast<float>(params.visVizMode), 0.f};
                cmd->writeBuffer(visConstants_, vc, sizeof(vc));

                // M-WAT1：水体 CB（288B）——必须在 raster 之前写（vsVisRaster
                // 的 Gerstner 位移是该 CB 的首次绑定消费；写晚了 NVRHI 报
                // 「volatile constant buffer before it was written」实锤）。
                writeWaterConstants(cmd, params);

                // (3) clear = max。clearBufferUInt 把整块 buffer 的每个 u32 写成
                // 0xFFFFFFFF → 每个 u64 = 0xFFFFFFFFFFFFFFFF = VIS_EMPTY；
                // 任意真实写入的打包值都小于它，故不需要 UE 的 cluster+1 空哨兵。
                // 必须在首个 setGraphicsState 之前（Vulkan 实现会 endRenderPass）。
                cmd->clearBufferUInt(visBuffer_, 0xFFFFFFFFu);

                // (4) 簇光栅：PS 对 u64 做 InterlockedMin，深度测试照旧。
                // M-PERF1：visRaster pass 计时（--pass-timing 关 = begin 直返 false）。
                const bool ptVisRaster = passTimers_.begin(cmd, PassTimers::kPassVisRaster);
                // M-MS0：--mesh-raster 开 = 硬件 mesh shader 光栅分支（与软件路径
                // 同帧同 vis buffer，对拍口径见 visbuf_ms.slang 头注）。特性不支持
                // / 管线建败 → visMeshFailed_ 一次锁存回落软件光栅（工具语义，
                // 不 fatal）。缺省关 = 本分支整块不进，软件路径逐字节保形。
                bool meshRasterActive = false;
                if (params.meshRaster && !visMeshFailed_) {
                    if (!visbufDevice_->queryFeatureSupport(nvrhi::Feature::Meshlets)) {
                        nl::core::log::deviceError("vis-mesh",
                            "Feature::Meshlets unsupported on this device; falling back to software raster");
                        visMeshFailed_ = true;
                    } else {
                        std::string meshErr;
                        if (!ensureVisMeshRaster(framebuffer, viewport.maxX - viewport.minX,
                                                 viewport.maxY - viewport.minY, meshErr)) {
                            nl::core::log::deviceError("vis-mesh", meshErr);
                            visMeshFailed_ = true;
                        } else {
                            nvrhi::MeshletState mstate;
                            mstate.setPipeline(meshVisPipeline_)
                                  .setFramebuffer(framebuffer)
                                  .addBindingSet(visRasterSet_);
                            mstate.viewport.addViewportAndScissorRect(viewport);
                            cmd->setMeshletState(mstate);
                            noteDraw();  // M-TR0 K1: draw-call counter
                            // 每 group = 1 簇（visibleList 身份表，visbuf 路径 frustum
                            // 恒关 = 全簇全画）。DX12 DispatchMesh 单维上限 65535；
                            // 簇数超限截断并报警（对拍场景均在限内）。
                            const std::uint32_t meshGroups =
                                std::min<std::uint32_t>(clusterCount_, 65535u);
                            if (clusterCount_ > meshGroups)
                                nl::core::log::deviceError("vis-mesh",
                                    "cluster count exceeds 65535 dispatch limit; clamped");
                            cmd->dispatchMesh(meshGroups, 1, 1);
                            meshRasterActive = true;
                            // 正向证据锚（首帧一次）：对拍卡 expectLog 依赖本行。
                            if (!visMeshLogged_) {
                                nl::core::log::infoCh("scene", "vis-mesh: hardware mesh raster active (",
                                                      meshGroups, " groups, ",
                                                      clusterCount_, " clusters)");
                                visMeshLogged_ = true;
                            }
                        }
                    }
                }
                if (!meshRasterActive) {
                    nvrhi::GraphicsState rstate;
                    rstate.setPipeline(visRasterPSO_)
                          .setFramebuffer(framebuffer)
                          .addBindingSet(visRasterSet_)
                          .setIndexBuffer(nvrhi::IndexBufferBinding()
                              .setBuffer(identityIndex_).setFormat(nvrhi::Format::R32_UINT)
                              .setOffset(0));
                    rstate.viewport.addViewportAndScissorRect(viewport);
                    rstate.setIndirectParams(indirectArgs_);
                    cmd->setGraphicsState(rstate);
                    noteDraw();  // M-TR0 K1: draw-call counter
                    cmd->drawIndexedIndirect(0, 1);
                }
                if (ptVisRaster) passTimers_.end(cmd, PassTimers::kPassVisRaster);

                // (5) reference ? 离线参考 : shadow ? compute 直光 : pulling ? 材质反解 : 全屏 viz。
                if (reference_) {
                    // M9.2 优先于 shadow：渐进式多帧累积直光真值图（裁判 M9.1 阴影射线）。
                    drawReference(cmd, framebuffer, viewport, params);
                } else if (shadow_) {
                    // b1/b2 与 pulling 共用写入（逐像素一致的前提）；b3 清屏色、
                    // dispatch、present 都在 drawShadow 内。
                    drawShadow(cmd, framebuffer, viewport, params);
                } else if (pulling_) {
                    writeResolveConstants(cmd, params);

                    // M-ASG2：--gtao 走 MRT2 变体（gtaoFb_ = hdr + 法线 RT；
                    // gtao 关 = 原 fb 原 PSO 一字不动——bytes 保形闸）。法线 RT
                    // 每帧清零（全零 = 无法线标记，深度 3-tap 回退）。
                    bool gtaoActive = false;
                    if (params.gtao) {
                        std::string gErr;
                        if (!ensureGtaoTargets(t0Device_, viewport.maxX - viewport.minX,
                                               viewport.maxY - viewport.minY, gErr)) {
                            nl::core::log::deviceError("gtao", gErr);
                        } else {
                            const nvrhi::TextureSubresourceSet allSub(0,
                                nvrhi::TextureSubresourceSet::AllMipLevels, 0,
                                nvrhi::TextureSubresourceSet::AllArraySlices);
                            cmd->setTextureState(gtaoNormal_, allSub,
                                                 nvrhi::ResourceStates::RenderTarget);
                            cmd->clearTextureFloat(gtaoNormal_, nvrhi::AllSubresources,
                                                   nvrhi::Color(0.f));
                            gtaoActive = true;
                        }
                    }

                    // 全屏三角形覆盖整屏：每像素反解 vis → 顶点拉取 → 材质着色。
                    // M-PERF1：matResolve pass 计时。
                    const bool ptMat = passTimers_.begin(cmd, PassTimers::kPassMaterial);
                    nvrhi::GraphicsState mstate;
                    if (gtaoActive) mstate.setFramebuffer(gtaoFb_);
                    else mstate.setFramebuffer(sceneFb);   // T0 T2：场景渲到离屏 HDR（t0Active=false 回落 swapchain）
                    mstate.setPipeline(gtaoActive ? matResolveGtaoPSO_ : matResolvePSO_)
                          .addBindingSet(matResolveSet_);
                    mstate.viewport.addViewportAndScissorRect(viewport);
                    cmd->setGraphicsState(mstate);
                    nvrhi::DrawArguments margs;
                    margs.setVertexCount(3);   // 覆盖屏的大三角形
                    noteDraw();  // M-TR0 K1: draw-call counter
                    cmd->draw(margs);
                    if (ptMat) passTimers_.end(cmd, PassTimers::kPassMaterial);
                    if (gtaoActive) {
                        // matResolve 写完 → 法线 RT 转回 SRV（drawGtao t1 消费态）。
                        const nvrhi::TextureSubresourceSet allSub(0,
                            nvrhi::TextureSubresourceSet::AllMipLevels, 0,
                            nvrhi::TextureSubresourceSet::AllArraySlices);
                        cmd->setTextureState(gtaoNormal_, allSub,
                                             nvrhi::ResourceStates::ShaderResource);
                    }
                    // M10.0：probe-place 的 velocity prepass + cascade 布点
                    //（matResolve 之后——布点读的是本帧几何已经画完的状态；
                    // tonemap 之前——布点与本帧 HDR 输出同帧）。
                    if (probe_) drawProbeFrame(cmd, viewport, params);
                    // S11 M11.2（Q11-2a）：帧序保持 trace→cache→gather 不动。csTrace
                    // 读上一帧收敛缓存（bevy 同款时域滞后），drawCacheFrame 在本帧
                    // trace 之后填表供下一帧命中。前移填表会破坏 csCacheFill 依赖本帧
                    // probeDepth_ 的契约（probeDepth_ 在 drawProbeFrame 的 velocity
                    // prepass 才写好），故缓存填表必须落在 drawProbeFrame 之后。
                    if (probe_ && (params.cacheViz || params.probeCacheBounce || restirMode_))
                        drawCacheFrame(cmd, viewport, params);
                    // M11.2 验收（--probe-atlas-dump）：跳过 gather，把 irradAtlas_[0]
                    // 直出到画面做开关开/关自比（合成图在该场景读不到 M11.2 增量）。
                    if (probe_ && params.probeAtlasDump && tlasReady_) {
                        std::string adErr;
                        if (!drawIrradDump(cmd, viewport, params, adErr))
                            nl::core::log::deviceError("irrad-dump", adErr);
                    }
                    // M14B1（S14-B）：restir 模式在 gather 同槽跑 ReSTIR GI 两 pass
                    //（reservoir 时空重用 + RMW 合成；Q-B1~B3 拍板）。
                    if (probe_ && restirMode_ && tlasReady_) {
                        std::string rErr;
                        if (!drawRestirFrame(cmd, viewport, params, rErr))
                            nl::core::log::deviceError("restir", rErr);
                    }
                    // M10.2（Q13-3）：gather 态 = 全屏探针插值 + 直光合成（hdr 同
                    // 纹理 RMW，ambient 已置零）；无点叠加。非 gather 态保持
                    // M10.0/M10.1 点可视化保形。
                    if (probe_ && params.probeGather && !params.probeAtlasDump
                        && !restirMode_ && tlasReady_) {
                        std::string gErr;
                        if (!drawProbeGather(cmd, viewport, params, gErr))
                            nl::core::log::deviceError("probe-gather", gErr);
                    }
                    // S11 M11.0：cache-viz 伪彩（hdr UAV 全替换，gather 同款呈现
                    // 链口径；presentTonemap 自己转回 SRV）。
                    if (probe_ && params.cacheViz) {
                        std::string cvErr;
                        if (!drawCacheViz(cmd, viewport, params, cvErr))
                            nl::core::log::deviceError("cache-viz", cvErr);
                    }
                    // M-WAT0（water 轨）：SSR 反射全链——合成叠加写回
                    // hdrSceneColor_（UAV 全替换），presentTonemap 转回 SRV。
                    // 关（缺省）= 一行不执行 = 冻结基线 bytes。
                    if (params.ssr) {
                        std::string sErr;
                        if (!drawSSR(cmd, viewport, params, sErr))
                            nl::core::log::deviceError("ssr", sErr);
                    }
                    // M-ASG2：GTAO 全链（SSR 之后、tonemap 之前；深度含本帧
                    // 全部几何）。关（缺省）= 一行不执行 = 冻结基线 bytes。
                    if (params.gtao) {
                        std::string gErr;
                        if (!drawGtao(cmd, params, viewport, gErr))
                            nl::core::log::deviceError("gtao", gErr);
                    }
                    // M-GIV0：froxel 体积雾全链（SSR/GTAO 之后、tonemap 之前；
                    // 判定 4=α 串联介质 RMW 串接）。关（缺省）= 一行不执行。
                    if (params.froxeDensity > 0.0f) {
                        std::string frErr;
                        if (!drawFroxe(cmd, params, viewport, frErr))
                            nl::core::log::deviceError("froxe", frErr);
                    }
                    // T0 T2：HDR → swapchain 直通合成（reference/shadow 走自己的
                    // 呈现路径，tonemap 只挂在本分支，避免双重呈现）。
                    if (t0Active) {
                        std::string tmErr;
                        if (!presentTonemap(cmd, framebuffer, viewport, tmErr))
                            nl::core::log::deviceError("t0", tmErr);
                    }
                    // M10.0：探针点可视化（tonemap 之后画在 swapchain 上，
                    // 深度关——全探针可见，布点覆盖性证据优先于遮挡正确性）。
                    // M10.2：gather 态跳过（Q13-3 无点叠加）。
                    // S11 M11.0：cache-viz 无点叠加（伪彩即最终画面）。
                    if (probe_ && !params.cacheViz && !restirMode_ &&
                        !(params.probeGather && tlasReady_) && !params.probeAtlasDump)
                        drawProbeDots(cmd, framebuffer, viewport, params);
                } else {
                    // 全屏 viz：读同一块 buffer 的 SRV 视角，解包 → 簇色/三角色。
                    // 深度测试/写入关，整屏覆盖 (4) 的占位输出。
                    nvrhi::GraphicsState vstate;
                    vstate.setPipeline(visVizPSO_)
                          .setFramebuffer(sceneFb)   // T0 T2：场景渲到离屏 HDR（t0Active=false 回落 swapchain）
                          .addBindingSet(visVizSet_);
                    vstate.viewport.addViewportAndScissorRect(viewport);
                    cmd->setGraphicsState(vstate);
                    nvrhi::DrawArguments vargs;
                    vargs.setVertexCount(3);   // 覆盖屏的大三角形
                    noteDraw();  // M-TR0 K1: draw-call counter
                    cmd->draw(vargs);
                    // T0 T2：HDR → swapchain 直通合成（同 pulling 分支口径）。
                    if (t0Active) {
                        std::string tmErr;
                        if (!presentTonemap(cmd, framebuffer, viewport, tmErr))
                            nl::core::log::deviceError("t0", tmErr);
                    }
                }
            }
            return;
        }

        SceneConstants cb{};
        std::memcpy(cb.mvp, params.mvp, sizeof(cb.mvp));
        std::memcpy(cb.model, params.model, sizeof(cb.model));
        std::memcpy(cb.lightDir, params.lightDir, sizeof(cb.lightDir));
        cb.options[0] = static_cast<float>(params.shading);   // g_options.x = 着色模式
        std::memcpy(cb.options + 1, params.options, sizeof(cb.options) - sizeof(float));
        // M4.1：cull.slang 从 g_options.y 读总簇数（整数 ≤2^24 float 精确无损）。
        if (frustumCull_) cb.options[1] = static_cast<float>(clusterCount_);
        // M10.2（Q13-2）：probe gather 态 ambient 置零开关读 g_options.z
        //（g_options.y 被 clusterCount / pbr-naive 开关双重占用，禁复用）。
        if (probe_ && params.probeGather && tlasReady_)
            cb.options[2] = 1.0f;
        cmd->writeBuffer(constants_, &cb, sizeof(cb));

        nvrhi::GraphicsPipelineHandle pipeline = params.wireframe
            ? (params.cullBack ? pipelineCullWireBack_ : pipelineCullWireNone_)
            : (params.cullBack ? pipelineCullBack_ : pipelineCullNone_);

        // M4.1：剔除 compute pass（bevy cull_clusters.wesl 蓝本）。每帧：
        //   1) CPU 整体重写 args（instanceCount=0，静态字段不变——atomicAdd 从 0 累加）；
        //   2) 静态 dispatch ceil(簇数/128)，每线程 1 簇 5 平面球测试，通过者
        //      atomicAdd(args[1]) + append 簇号到可见列表；
        //   3) copyBuffer 把 args[1] 拷进回读环形（pollCullStats 延迟两帧消费）；
        //      M5.2 起再拷 triCounter[0] 到槽位偏移 4（同帧同环形）；
        //   4) graphics 读 args + 可见列表，一次 drawIndexedIndirect。
        // UAV→SRV/IndirectArgument 的状态转换由 NVRHI 状态跟踪插入（validation 实测）。
        // M4.2：cull pass 单独计时——begin/end 只包剔除段（args 重写 + dispatch +
        // 回读拷贝），整帧计时仍由 backend 的 gpuTimer_ 负责。query 未建（--no-hud）
        // 时 begin 返回 false，本帧不计时、不报错（与整帧计时同款静默降级）。
        if (frustumCull_) {
            const bool cullTiming = cullTimer_.begin(cmd);
            // M-PERF1：csCull pass 计时（与 cullTimer_ 独立——cullTimer_ 保持
            // M4.2「剔除+回读」既有覆盖不变；本计时只包剔除 dispatch + 回读拷贝，
            // hizBuild 单独一槽，把 M4.2 的合并口径拆开成逐 pass 细分）。
            const bool ptCull = passTimers_.begin(cmd, PassTimers::kPassCull);
            cmd->writeBuffer(indirectArgs_, &cullArgsReset_, sizeof(cullArgsReset_));
            // M5.2：三角计数器每帧清零（GPU atomicAdd 从 0 累加，与 args[1] 同款）。
            // M6.2：dag 模式两个槽（tris + occluded）一起清；cull 模式 buffer 仍
            // 1 uint 只清 [0]。
            const std::uint32_t triZero[2] = {0, 0};
            cmd->writeBuffer(triCounter_, &triZero,
                             dag_ ? sizeof(triZero) : sizeof(std::uint32_t));

            // M5.1：dag 遍历换 dag.slang csDag（显式栈）+ 自己的绑定/常量；
            // M4.1 路径保持原样。输出接口（visibleList + args）两者完全一致。
            if (dag_) {
                // M6.1：DagConstants 扩到 128B（4×float4 + view 矩阵）。
                // hizCullActive = hiz 模式且金字塔已就绪且用户开关开（M6.2，
                // FrameParams.hizEnable：关 = 只做视锥/误差遍历，退化可验证）——
                // 遍历消费的是**上一帧**金字塔（本帧金字塔在下面的预通道段才建，
                // 一帧延迟，S6-PLAN 明文接受；UE OCCLUSION_MAIN / bevy first pass
                // 同口径）。
                const bool hizCullActive = hiz_ && !hizFailed_ && hizReady_
                                           && params.hizEnable;
                const float dc[32] = {
                    params.projYScale, params.viewportHeight, params.nearPlane,
                    params.cutThresholdPx,
                    params.eye[0], params.eye[1], params.eye[2],
                    static_cast<float>(dagRootCount_),
                    // 根簇全局基址 = 总簇数 − 最粗层簇数（最粗层拼在最后）。
                    static_cast<float>(clusterCount_ - dagRootCount_), 0.f, 0.f, 0.f,
                    hizCullActive ? 1.f : 0.f,                    // [12] g_dagHiz.x 开关
                    static_cast<float>(viewport.maxX - viewport.minX),  // [13] 视口宽
                    0.f, 0.f,
                    // [16..31] g_dagView = world→view（Mara&Morgan 球投影；与
                    // camera.view() 同源，viewer 每帧填 FrameParams.view）。
                    params.view[0],  params.view[1],  params.view[2],  params.view[3],
                    params.view[4],  params.view[5],  params.view[6],  params.view[7],
                    params.view[8],  params.view[9],  params.view[10], params.view[11],
                    params.view[12], params.view[13], params.view[14], params.view[15]};
                cmd->writeBuffer(dagConstants_, dc, sizeof(dc));
                // 组展开声明标志每帧清零（遍历 compute 的 atomicExchange 从干净态出发）。
                std::uint32_t zeros[64] = {};
                std::uint32_t cleared = 0;
                while (cleared < dagGroupCount_) {
                    const std::uint32_t n = std::min<std::uint32_t>(64u, dagGroupCount_ - cleared);
                    cmd->writeBuffer(dagGroupExpanded_, zeros, n * sizeof(std::uint32_t),
                                     cleared * sizeof(std::uint32_t));
                    cleared += n;
                }
            }

            nvrhi::ComputeState cstate;
            {
                const bool hizCullActive = hiz_ && !hizFailed_ && hizReady_
                                           && params.hizEnable;   // M6.2 开关同口径
                cstate.setPipeline(dag_ ? dagComputePSO_ : cullComputePSO_)
                      .addBindingSet(dag_ ? (hizCullActive ? dagHizSet_ : dagComputeSet_)
                                          : cullComputeSet_);
            }
            cmd->setComputeState(cstate);
            const std::uint32_t threads = dag_ ? dagRootCount_ : clusterCount_;
            cmd->dispatch((threads + 127u) / 128u, 1, 1);

            // 回读拷贝：槽位 [0]=args[1]（可见簇数，offset 4 字节处）、[4]=triCounter[0]
            // （可见三角数）；M6.2 起 dag 模式再加 [8]=triCounter[1]（被 Hi-Z 剔除
            // 簇节点数）。pollCullStats 延迟两帧一起消费。cull 模式回读环形仍 2 uint
            // （initCull 建的），第三段只 dag 模式拷。
            cmd->copyBuffer(cullReadback_[cullSubmitted_ & 1u], 0,
                            indirectArgs_, sizeof(std::uint32_t), sizeof(std::uint32_t));
            cmd->copyBuffer(cullReadback_[cullSubmitted_ & 1u], sizeof(std::uint32_t),
                            triCounter_, 0, sizeof(std::uint32_t));
            if (dag_) {
                cmd->copyBuffer(cullReadback_[cullSubmitted_ & 1u],
                                2 * sizeof(std::uint32_t), triCounter_,
                                sizeof(std::uint32_t), sizeof(std::uint32_t));
            }
            // M13.1（拍板 A）：可见簇列表整表拷入回读环形（尾部 4B = args[1] 可见
            // 数）。pollClusterVisible 延迟两帧消费（pollCullStats 同窗口纪律）。
            // visibleList_ compute 末态 UAV → CopySource 由 NVRHI 跟踪插转换（与
            // indirectArgs_ 同款）；后续 VS 读 SRV 再插回，同帧三态轮转既有口径。
            if (clusterBlasRequested_ && vlReadback_[0]) {
                cmd->copyBuffer(vlReadback_[cullSubmitted_ & 1u], 0,
                                visibleList_, 0, vlListBytes_);
                cmd->copyBuffer(vlReadback_[cullSubmitted_ & 1u],
                                vlListBytes_, indirectArgs_,
                                sizeof(std::uint32_t), sizeof(std::uint32_t));
            }
            if (ptCull) passTimers_.end(cmd, PassTimers::kPassCull);

            // ---- M6.0：Hi-Z 深度预通道 + 金字塔（hiz 模式）----
            // 顺序：遍历 compute（上面，消费**上一帧**金字塔做遮挡测试）→ 深度
            // 预通道（mip0 = 视点径向距离）→ 逐级 2x2 max（M6.1 拍板：最远表面
            // 口径）→ 最高 mip 落 4B 计数器。全部发生在主绘制之前；本段产出的
            // 金字塔供下一帧遍历使用（一帧延迟，S6-PLAN 明文接受）。
            if (hiz_ && !hizFailed_) {
                // M-PERF1：hizBuild pass 计时（深度预通道 + 金字塔逐级 + top 整段；
                // M4.2 的 cullTimer_ 合并口径不动，本行把 hiz 段单独拆出来）。
                const bool ptHiz = passTimers_.begin(cmd, PassTimers::kPassHizBuild);
                std::string hizErr;
                if (!ensureHizTargets(hizDevice_, viewport.maxX - viewport.minX,
                                      viewport.maxY - viewport.minY, hizErr)) {
                    nl::core::log::deviceError("hiz", hizErr);
                    hizFailed_ = true;   // 只报一次，后续帧跳过 hiz 段（主绘制不受影响）
                } else {
                    // farRange：可视化对比度参考 = 相机到资产中心距离 + 半径。
                    const float ecx = params.eye[0] - assetSphere_[0];
                    const float ecy = params.eye[1] - assetSphere_[1];
                    const float ecz = params.eye[2] - assetSphere_[2];
                    hizFarRange_ = std::sqrt(ecx * ecx + ecy * ecy + ecz * ecz) +
                                   std::max(assetSphere_[3], 1.0f);
                    const float w = static_cast<float>(hizW_);
                    const float h = static_cast<float>(hizH_);

                    // M6.1：金字塔刚（重）建 → 帧内 cmd 补全 mip 清 1e9（保守缺省，
                    // 防下一帧遍历读到未定义数据假剔除）。mip0 的常规清屏在下面。
                    if (hizJustCreated_) {
                        cmd->clearTextureFloat(hizPyramid_,
                            nvrhi::TextureSubresourceSet(0, hizMipCount_, 0,
                                                         nvrhi::TextureSubresourceSet::AllArraySlices),
                            nvrhi::Color(1e9f, 1e9f, 1e9f, 1e9f));
                        hizJustCreated_ = false;
                    }

                    // 预通道常量：viewMip=0，dims=mip0 尺寸。
                    {
                        const float hc[12] = {
                            params.eye[0], params.eye[1], params.eye[2], hizFarRange_,
                            0.f, 0.f, 0.f, 0.f,
                            w, h, w, h};
                        cmd->writeBuffer(hizConstants_, hc, sizeof(hc));
                    }
                    // 空 mip0 像素 = 大值 = 不遮挡任何东西（保守方向的正确缺省）；
                    // 预通道深度清 1.0（far）。
                    cmd->clearTextureFloat(hizPyramid_,
                        nvrhi::TextureSubresourceSet(0, 1, 0,
                                                     nvrhi::TextureSubresourceSet::AllArraySlices),
                        nvrhi::Color(1e9f, 1e9f, 1e9f, 1e9f));
                    cmd->clearDepthStencilTexture(hizDepth_, nvrhi::TextureSubresourceSet(),
                                                  true, 1.0f, false, 0);

                    nvrhi::GraphicsState pstate;
                    pstate.setPipeline(prepassPSO_)
                          .setFramebuffer(prepassFramebuffer_)
                          .addBindingSet(hizPrepassSet_)
                          .setIndexBuffer(nvrhi::IndexBufferBinding()
                              .setBuffer(identityIndex_).setFormat(nvrhi::Format::R32_UINT)
                              .setOffset(0));
                    pstate.viewport.addViewportAndScissorRect(viewport);
                    pstate.setIndirectParams(indirectArgs_);
                    cmd->setGraphicsState(pstate);
                    noteDraw();  // M-TR0 K1: draw-call counter
                    cmd->drawIndexedIndirect(0, 1);

                    // 金字塔逐级 min：每级一版 HizConstants（src/tgt 尺寸）+ 一组绑定。
                    {
                        const std::uint32_t topZero = 0xFFFFFFFFu;
                        cmd->writeBuffer(hizTop_, &topZero, sizeof(topZero));
                    }
                    for (std::uint32_t L = 1; L < hizMipCount_; ++L) {
                        const float sw = static_cast<float>(std::max(1u, hizW_ >> (L - 1)));
                        const float sh = static_cast<float>(std::max(1u, hizH_ >> (L - 1)));
                        const float tw = static_cast<float>(std::max(1u, hizW_ >> L));
                        const float th = static_cast<float>(std::max(1u, hizH_ >> L));
                        const float hcL[12] = {
                            params.eye[0], params.eye[1], params.eye[2], hizFarRange_,
                            static_cast<float>(L), 0.f, 0.f, 0.f,
                            sw, sh, tw, th};
                        cmd->writeBuffer(hizConstants_, hcL, sizeof(hcL));
                        nvrhi::ComputeState cst;
                        cst.setPipeline(chainPSO_).addBindingSet(chainSets_[L]);
                        cmd->setComputeState(cst);
                        const std::uint32_t tgw = std::max(1u, hizW_ >> L);
                        const std::uint32_t tgh = std::max(1u, hizH_ >> L);
                        cmd->dispatch((tgw + 7u) / 8u, (tgh + 7u) / 8u, 1);
                    }

                    // 最高 mip（1 texel）→ 计数器 → 回读环形槽位偏移 12
                    //（M6.2 起 [12]；[8] 让位给 occluded 计数）。
                    {
                        const float hcT[12] = {
                            params.eye[0], params.eye[1], params.eye[2], hizFarRange_,
                            static_cast<float>(hizMipCount_ - 1), 0.f, 0.f, 0.f,
                            1.f, 1.f, 1.f, 1.f};
                        cmd->writeBuffer(hizConstants_, hcT, sizeof(hcT));
                        nvrhi::ComputeState tst;
                        tst.setPipeline(topPSO_).addBindingSet(topSet_);
                        cmd->setComputeState(tst);
                        cmd->dispatch(1, 1, 1);
                    }
                    cmd->copyBuffer(cullReadback_[cullSubmitted_ & 1u],
                                    3 * sizeof(std::uint32_t), hizTop_, 0,
                                    sizeof(std::uint32_t));
                }
                if (ptHiz) passTimers_.end(cmd, PassTimers::kPassHizBuild);
            }
            if (cullTiming) cullTimer_.end(cmd);
            ++cullSubmitted_;
        }

        // M-PERF1：mainDraw pass 计时（非 visbuf 路径的主绘制 indirect draw）。
        const bool ptMain = passTimers_.begin(cmd, PassTimers::kPassMainDraw);
        nvrhi::GraphicsState state;
        state.setPipeline(pipeline)
             .setFramebuffer(sceneFb)   // T0 T2：场景渲到离屏 HDR（t0Active=false 回落 swapchain）
             .addBindingSet(cullBindingSet_)
             .setIndexBuffer(nvrhi::IndexBufferBinding()
                 .setBuffer(identityIndex_).setFormat(nvrhi::Format::R32_UINT).setOffset(0));
        state.viewport.addViewportAndScissorRect(viewport);
        state.setIndirectParams(indirectArgs_);
        cmd->setGraphicsState(state);
        noteDraw();  // M-TR0 K1: draw-call counter
        cmd->drawIndexedIndirect(0, 1);
        if (ptMain) passTimers_.end(cmd, PassTimers::kPassMainDraw);

        // M6.0：右下角 160x160 层级可视化覆盖层（只读金字塔，近亮远暗）。
        // 画在主绘制之后、HUD 之前——截图基线里可见 = 层级可视化的验收证据。
        if (hiz_ && !hizFailed_ && prepassPSO_ && vizPSO_) {
            // vsHizViz/psHizViz 从 g_hizViz.y/z（[1].y/[1].z）读视口宽高、
            // g_hizViz.x 读 mip 号——viz 路径 dims 必须放 [1]，不能放 [2]。
            const float hcV[12] = {
                params.eye[0], params.eye[1], params.eye[2], hizFarRange_,
                static_cast<float>(std::clamp(params.hizViewMip, 0,
                                              static_cast<int>(hizMipCount_) - 1)),
                static_cast<float>(hizW_), static_cast<float>(hizH_), 0.f,
                0.f, 0.f, 0.f, 0.f};
            cmd->writeBuffer(hizConstants_, hcV, sizeof(hcV));
            nvrhi::GraphicsState vstate;
            vstate.setPipeline(vizPSO_)
                  .setFramebuffer(sceneFb)   // T0 T2：overlay 合成进 HDR（tonemap 统一输出）
                  .addBindingSet(vizSet_);
            vstate.viewport.addViewportAndScissorRect(viewport);
            cmd->setGraphicsState(vstate);
            nvrhi::DrawArguments vargs;
            vargs.setVertexCount(4);   // triangle-strip 覆盖四边形
            noteDraw();  // M-TR0 K1: draw-call counter
            cmd->draw(vargs);
        }
        // M-GIV0：froxel 体积雾（缺省 density=0 一行不执行；tonemap 前串接）。
        if (params.froxeDensity > 0.0f && t0Active) {
            std::string frErr;
            if (!drawFroxe(cmd, params, viewport, frErr))
                nl::core::log::deviceError("froxe", frErr);
        }
        // T0 T2：HDR 场景色 → swapchain 直通合成（HUD/overlay 在其后叠加）。
        if (t0Active) {
            std::string tmErr;
            if (!presentTonemap(cmd, framebuffer, viewport, tmErr))
                nl::core::log::deviceError("t0", tmErr);
        }
        return;
    }

    // ---- M-IBL0：--env HDR 天空盒背景（clear 之后、几何之前；sky_bg 惯例：
    // 仅 t0Active 生效——PSO 与 RGBA32F+D32 锁定，直渲回落态跳过；缺省关 =
    // 整块不执行，历史基线一像素不动）。远平面反投影 → 视线方向 → equirect
    // 采样，显示变换在 shader 内（pow 1/2.2，与 model 链输出端一致）。----
    if (t0Active && envOn_ && envReady_ && envBgVisible_ && pipelineEnvBg_) {
        static bool envCondLogged = false;
        if (!envCondLogged) {
            envCondLogged = true;
            nl::core::log::infoCh("scene", "env bg pass on: t0=1 pso=1");
        }
        nl::math::Mat4 evp{};
        std::memcpy(evp.m, params.mvp, sizeof(evp.m));   // model 链 g_mvp = viewProj
        const nl::math::Mat4 invVP = nl::math::inverseMat4(evp);
        float eb[24] = {};
        std::memcpy(eb, invVP.m, sizeof(invVP.m));        // [0..15]
        eb[16] = params.eye[0]; eb[17] = params.eye[1]; eb[18] = params.eye[2];  // [16..19]
        eb[20] = viewport.maxX - viewport.minX;                                  // [20..21]
        eb[21] = viewport.maxY - viewport.minY;
        eb[22] = envIntensity_;                                                  // [22]
        eb[23] = exposure_;                                                      // [23] --exposure 同乘背景（官方 Babylon 全帧作用口径）
        cmd->writeBuffer(envBgCb_, eb, sizeof(eb));
        nvrhi::GraphicsState estate;
        estate.setPipeline(pipelineEnvBg_)
              .setFramebuffer(sceneFb)
              .addBindingSet(envBgSet_);
        estate.viewport.addViewportAndScissorRect(viewport);
        cmd->setGraphicsState(estate);
        nvrhi::DrawArguments eargs;
        eargs.setVertexCount(3);   // 全屏大三角（skyBg 同款）
        noteDraw();
        cmd->draw(eargs);
    }

    // M-A5：CPU 蒙皮——采样 clip[0] → FK → 调色板(model*IBM) → LBS → 动态 VB。
    // VB 是 CopyDest+keepInitialState（hud.cpp 同款）：每帧命令列表开头自动回到
    // CopyDest，writeBuffer 可反复执行，无需手工状态跟踪。
    if (skinMode_) {
        const nl::anim::AnimClip& clip = skinClips_[0];
        const float t = nl::anim::wrapTime(params.animTime, clip.duration);
        if (!nl::anim::sampleClip(clip, t, skinLocal_) ||
            !nl::anim::localToModel(skinLocal_, skinSkeleton_, skinModel_))
            return;
        nl::anim::computePalette(skinPalette_, skinModel_, skinBinding_.inverseBind);
        nl::anim::skinPositions(skinPos_, skinBasePos_, skinPalette_, skinBinding_);
        nl::anim::skinNormals(skinNrm_, skinBaseNrm_, skinPalette_, skinBinding_);
        for (std::size_t i = 0; i < skinVertices_.size(); ++i) {
            skinVertices_[i].px = skinPos_[i].x - skinCenter_.x;   // 后蒙皮平移居中
            skinVertices_[i].py = skinPos_[i].y - skinCenter_.y;
            skinVertices_[i].pz = skinPos_[i].z - skinCenter_.z;
            skinVertices_[i].nx = skinNrm_[i].x;
            skinVertices_[i].ny = skinNrm_[i].y;
            skinVertices_[i].nz = skinNrm_[i].z;
        }
        cmd->writeBuffer(vertexBuffer_, skinVertices_.data(),
                         skinVertices_.size() * sizeof(SceneVertex));
    }

    SceneConstants cb{};
    std::memcpy(cb.mvp, params.mvp, sizeof(cb.mvp));
    std::memcpy(cb.model, params.model, sizeof(cb.model));
    std::memcpy(cb.lightDir, params.lightDir, sizeof(cb.lightDir));
    cb.options[0] = static_cast<float>(params.shading);   // M0.8：g_options.x = 着色模式
    std::memcpy(cb.options + 1, params.options, sizeof(cb.options) - sizeof(float));
    // toon 穿插项：outlineWidth>0 时把描边宽度写进 g_options.w（vsOutline 消费）。
    // 0 = 描边关，g_options.w 原样带过（--vsm-rayref 的 fp.options[3] 不受影响）。
    // toon 全做扩充：符号位编码描边模式——w>0 等世界宽（tag `toon` 原语义），
    // w<0 等屏宽（--outline-clip，shader abs 取宽、NDC 偏移恒定）。
    if (params.outlineWidth > 0.0f)
        cb.options[3] = params.outlineScreen ? -params.outlineWidth : params.outlineWidth;
    cmd->writeBuffer(constants_, &cb, sizeof(cb));   // volatile CB 每帧写一版（maxVersions=16）

    // pbr-direct：b1 LightConstants 同款 volatile 每帧写。M7.2：per-prim 批次
    // 各写各的 b1（光照/相机同值，因子按批不同）。只有 init/initSkin 的绑定集
    // 携带 b1（psMain 引用）；initCluster 场景（lod 模式同样走这里）没有 b1
    // 槽位、modelBatches_ 为空，绝不能碰——写空句柄 = NVRHI 内部空指针段错误。
    if (skinMode_) {
        // M8.2 修漏（pbr-direct merge 起的既有回归）：initSkin 的绑定集同样
        // 携带 b1（psMain 引用），但 skin 不走 per-prim 批次（modelBatches_
        // 为空）——下面的循环写不到 skin 绑定的 lightConstants_ 成员，NVRHI
        // 每帧报「volatile CB before written into」（gl1 双卡 120/100 帧各
        // 计 1 次 deviceError，验收闸直接挂）。skin 补写成员句柄，口径与
        // 批次路径一致（rigged 资产无 PBR 材质 → 因子用 dummy MR 值）。
        LightConstants lc{};
        lc.lightDirW[0] = params.lightDir[0];
        lc.lightDirW[1] = params.lightDir[1];
        lc.lightDirW[2] = params.lightDir[2];
        lc.lightColor[0] = 1.0f; lc.lightColor[1] = 1.0f; lc.lightColor[2] = 1.0f;
        lc.lightColor[3] = 2.5f;
        lc.cameraPos[0] = params.eye[0];
        lc.cameraPos[1] = params.eye[1];
        lc.cameraPos[2] = params.eye[2];
        lc.mrFactor[1] = 1.0f;   // roughness=1 / metallic=0（skin dummy MR 同款）
        lc.mrFactor[2] = params.options[0];
        lc.toonParams[0] = params.toonSoft;   // toon 软过渡半宽（psMain mode6 消费）
        // M-ASG0：暗部偏色 + ramp LUT（psMain mode6 消费；缺省 = 恒等保形）
        lc.toonParams[1] = params.toonTint[0];
        lc.toonParams[2] = params.toonTint[1];
        lc.toonParams[3] = params.toonTint[2];
        lc.toonP2[0] = params.toonTintStrength;
        lc.toonP2[1] = params.toonRamp ? 1.0f : 0.0f;
        lc.toonP2[2] = static_cast<float>(toonRampWidth_);
        cmd->writeBuffer(lightConstants_, &lc, sizeof(lc));
    }
    std::size_t primIdx = 0;
    for (const ModelPrimBatch& b : modelBatches_) {
        LightConstants lc{};
        lc.lightDirW[0] = params.lightDir[0];   // 方向沿用 b0 g_lightDir 的口径与缺省值
        lc.lightDirW[1] = params.lightDir[1];
        lc.lightDirW[2] = params.lightDir[2];
        lc.lightColor[0] = 1.0f; lc.lightColor[1] = 1.0f; lc.lightColor[2] = 1.0f;
        lc.lightColor[3] = 2.5f * params.weatherSunIntensity;   // M-E7：--sun 显式调光（缺省 1.0 = 原值保形）                // 白光强度 2.5：金属体无 IBL 只剩直射高光
        lc.cameraPos[0] = params.eye[0];
        lc.cameraPos[1] = params.eye[1];
        lc.cameraPos[2] = params.eye[2];
        // M7.2：因子按批取各自材质（建批时从 glTF 提取存进批次）；mrFactor.z =
        // --pbr-naive 对照开关。
        std::memcpy(lc.baseColorFactor, b.baseColorFactor, sizeof(lc.baseColorFactor));
        lc.mrFactor[0] = b.metallicFactor;
        lc.mrFactor[1] = b.roughnessFactor;
        lc.mrFactor[2] = params.options[0];
        lc.mrFactor[3] = b.transmissionFactor;  // REF-T10：薄壁透射因子（0=关保形）
        lc.toonParams[0] = params.toonSoft;   // toon 软过渡半宽（psMain mode6 消费）
        // M-ASG0：暗部偏色 + ramp LUT（psMain mode6 消费；缺省 = 恒等保形）
        lc.toonParams[1] = params.toonTint[0];
        lc.toonParams[2] = params.toonTint[1];
        lc.toonParams[3] = params.toonTint[2];
        lc.toonP2[0] = params.toonTintStrength;
        lc.toonP2[1] = params.toonRamp ? 1.0f : 0.0f;
        lc.toonP2[2] = static_cast<float>(toonRampWidth_);
        // M-ASG1 §1：逐 prim 着色模式覆盖（psMain 读 toonP2.w；0 = 跟随全局）。
        lc.toonP2[3] = (primIdx < primShadingModes_.size())
                           ? static_cast<float>(primShadingModes_[primIdx]) : 0.0f;
        // M-IBL0：IBL 环境开关/强度（shadePbr env 分支闸；off = 逐字节保形）。
        // M-FT2：params.iblEnable（r.ibl）与 envOn_（--env 装载）同闸——缺省
        // true = 恒等；关 = envP.x=0，shader env 分支不进（退缺省常数环境光）。
        lc.envP[0] = (envOn_ && params.iblEnable) ? 1.0f : 0.0f;
        lc.envP[1] = envIntensity_;
        lc.envP[2] = b.baseColorUVScale;  // M-IBL1：baseColor KHR_texture_transform UV 平铺
        lc.envP[3] = b.hasCcTex ? 1.0f : 0.0f;  // M-IBL1：clearcoatTexture 遮罩启用
        // M-EXT0：清漆层/normal 参数（shadePbr 第二镜面瓣 + 扰动分支）。
        lc.ccP[0] = b.clearcoatFactor;
        lc.ccP[1] = b.ccRoughnessFactor;
        lc.ccP[2] = b.normalScale;
        lc.ccP[3] = b.normalUVScale;
        // M-IBL1：sheen 因子（ToyCar Fabric 红绒布；0 = 无 sheen 保形）。
        lc.sheenP[0] = b.sheenColorFactor[0];
        lc.sheenP[1] = b.sheenColorFactor[1];
        lc.sheenP[2] = b.sheenColorFactor[2];
        lc.sheenP[3] = b.sheenRoughnessFactor;
        // P0-1：tonemap 模式 + exposure（默认 0=NONE 仅 gamma，官方口径）。
        lc.tonemapP[0] = static_cast<float>(toneMapMode_);
        lc.tonemapP[1] = exposure_;
        lc.tonemapP[2] = 1.0f;  // C3：槽位保留（CB 布局不变），shader 起不再读取。
        lc.tonemapP[3] = envRotRad_;    // 效果对齐：环境旋转弧度（官方 90°）
        // IBL 链参数化（2026-11-29）：家族/lodGenScale/最大 lod 跟 env 资产走。
        // w 槽保留（未消费）。
        lc.iblChainP[0] = envIblNative_ ? 2.0f : (envIblBabylon_ ? 1.0f : 0.0f);
        lc.iblChainP[1] = envIblLodGenScale_;
        lc.iblChainP[2] = static_cast<float>(
            envIblBabylon_ ? (envIblMipCount_ - 1) : (kIblMipLevels - 1));
        // P0-4：emissive factor + occlusion strength（逐 prim）。
        lc.emissiveP[0] = b.emissiveFactor[0];
        lc.emissiveP[1] = b.emissiveFactor[1];
        lc.emissiveP[2] = b.emissiveFactor[2];
        lc.emissiveP[3] = b.occlStrength;
        // M-E1b.3 同源：模型路径 b1 补 cameraPos（此前漏写 = 零初始化原点 →
        // shader v = normalize(origin−worldPos) 全错 → NdotV/掠射 fresnel/eho/
        // sheen LUT 采样全链歪（2026-11-29 dm6 探针实锤 roof n.y=0.978 而
        // dot(n,v)=0.005）。writeResolveConstants 10911 同字段对齐。
        lc.cameraPos[0] = params.eye[0];
        lc.cameraPos[1] = params.eye[1];
        lc.cameraPos[2] = params.eye[2];
        ++primIdx;
        cmd->writeBuffer(b.lightConstants, &lc, sizeof(lc));
    }

    // toon 穿插项：描边壳先画并写深度（CullMode::Front 背面壳，世界空间等宽外扩），
    // 正常面后画盖掉内侧，只露轮廓（TOON-PLAN §2 绘制顺序契约）。单批兜底与
    // per-prim 批次两路都覆盖；cull/pulling 模式没有 pipelineOutline_，自然跳过。
    if (params.outlineWidth > 0.0f && pipelineOutline_) {
        // M-ASG0：描边色 volatile CB 先写后绑（缺省 = tag toon 写死的近黑，
        // FrameParams.outlineColor 缺省值同源 → 不传旗标 bytes 保形）。
        const float outlineColor[4] = { params.outlineColor[0], params.outlineColor[1],
                                        params.outlineColor[2], 1.0f };
        cmd->writeBuffer(outlineColorCB_, outlineColor, sizeof(outlineColor));
        nvrhi::GraphicsState ostate;
        ostate.setPipeline(pipelineOutline_)
             .setFramebuffer(sceneFb)   // T0 T2：与正常面同帧同 RT（先画占深度）
             .addBindingSet(outlineBindingSet_)
             .addVertexBuffer(nvrhi::VertexBufferBinding()
                 .setBuffer(vertexBuffer_).setSlot(0).setOffset(0))
             .setIndexBuffer(nvrhi::IndexBufferBinding()
                 .setBuffer(indexBuffer_).setFormat(nvrhi::Format::R32_UINT).setOffset(0));
        ostate.viewport.addViewportAndScissorRect(viewport);
        cmd->setGraphicsState(ostate);
        nvrhi::DrawArguments oargs;
        if (modelBatches_.empty()) {
            oargs.setVertexCount(indexCount_);
            noteDraw();
            cmd->drawIndexed(oargs);
        } else {
            for (const ModelPrimBatch& b : modelBatches_) {
                oargs.setVertexCount(b.indexCount)
                    .setStartIndexLocation(b.startIndex);
                noteDraw();
                cmd->drawIndexed(oargs);
            }
        }
    }

    // M0.8：pipeline 按 (fill × cull) 四套里选一套，shader 不变。
    nvrhi::GraphicsPipelineHandle pipeline = params.wireframe
        ? (params.cullBack ? pipelineWireBack_ : pipelineWireNone_)
        : (params.cullBack ? pipelineBack_ : pipelineNone_);
    // Babylon 对齐：doubleSided 材质 → backFaceCulling=false（PBRMaterial
    // doubleSided setter 原文 backFaceCulling=!e）。非线框时按批覆盖：
    // doubleSided 批强制 cull=none，其余保持全局 cull 口径。
    nvrhi::GraphicsPipelineHandle pipelineDS = params.wireframe
        ? pipelineWireNone_
        : pipelineNone_;

    // initCluster 场景（lod/dag/s5 层次遍历等）modelBatches_ 为空：走老单批
    // 路径（initCluster 自己的 b0-only 绑定集 + 全量索引）。M7.2 重写时曾把
    // 这条兜底丢掉 → lod/dag/s5 三模式空画面（回归实测 s2.0/s3.2/s5.0 HUD
    // 基线 6.4 万 px diff 才抓出来）。
    if (modelBatches_.empty()) {
        nvrhi::GraphicsState state;
        state.setPipeline(pipeline)
             .setFramebuffer(sceneFb)   // T0 T2：场景渲到离屏 HDR（t0Active=false 回落 swapchain）
             .addBindingSet(bindingSet_)
             .addVertexBuffer(nvrhi::VertexBufferBinding()
                 .setBuffer(vertexBuffer_).setSlot(0).setOffset(0))
             .setIndexBuffer(nvrhi::IndexBufferBinding()
                 .setBuffer(indexBuffer_).setFormat(nvrhi::Format::R32_UINT).setOffset(0));
        state.viewport.addViewportAndScissorRect(viewport);
        cmd->setGraphicsState(state);
        nvrhi::DrawArguments args;
        args.setVertexCount(indexCount_);   // drawIndexed 复用 vertexCount 字段表示索引数
        noteDraw();  // M-TR0 K1: draw-call counter
        cmd->drawIndexed(args);
        // M-GIV0：froxel 体积雾（缺省 density=0 一行不执行；tonemap 前串接）。
        if (params.froxeDensity > 0.0f && t0Active) {
            std::string frErr;
            if (!drawFroxe(cmd, params, viewport, frErr))
                nl::core::log::deviceError("froxe", frErr);
        }
        // T0 T2：HDR 场景色 → swapchain 直通合成（单批兜底路径出口）。
        if (t0Active) {
            std::string tmErr;
            if (!presentTonemap(cmd, framebuffer, viewport, tmErr))
                nl::core::log::deviceError("t0", tmErr);
        }
        return;
    }

    // M7.2：每 prim 一批（共享 VB/IB，按 startIndex 区间画）；单 prim 资产 =
    // 1 批，与 M0.4 逐字节一致。本 NVRHI 无逐 draw setBindingSet，照 M-E1b
    // sceneBatch 先例每批重建 GraphicsState（含 addBindingSet）。
    // REF-T10：透射两趟绘制。官方 pass 顺序 = 不透明 → 场景色副本 → 透射物体采样副本。
    // 无透射材质时 passTwo 恒 false，第一趟画全部 prim = 原逐字节行为（零回归）。
    bool hasTransmission = false;
    for (const ModelPrimBatch& b : modelBatches_)
        if (b.transmissionFactor > 0.0f) { hasTransmission = true; break; }
    for (int passTwo = 0; passTwo < (hasTransmission ? 2 : 1); ++passTwo) {
        if (passTwo == 1) {
            // 第一趟（不透明 + 天空）已写入 hdrSceneColor_ → copyTexture 到独立副本。
            // 严格照 waterBg_ 状态切换口径：src 先 SRV / dst CopyDest，copy 后 dst SRV。
            cmd->setTextureState(hdrSceneColor_, nvrhi::TextureSubresourceSet(),
                                 nvrhi::ResourceStates::ShaderResource);
            cmd->setTextureState(transmissionBg_, nvrhi::TextureSubresourceSet(),
                                 nvrhi::ResourceStates::CopyDest);
            cmd->copyTexture(transmissionBg_, nvrhi::TextureSlice(),
                             hdrSceneColor_, nvrhi::TextureSlice());
            cmd->setTextureState(transmissionBg_, nvrhi::TextureSubresourceSet(),
                                 nvrhi::ResourceStates::ShaderResource);
        }
        for (const ModelPrimBatch& b : modelBatches_) {
            // 第一趟跳透射 prim（它自己不能出现在被采样的背景里），第二趟只画透射。
            const bool transmissive = b.transmissionFactor > 0.0f;
            if (transmissive != (passTwo == 1)) continue;
            nvrhi::GraphicsState state;
            state.setPipeline(b.doubleSided ? pipelineDS : pipeline)
                 .setFramebuffer(sceneFb)   // T0 T2：场景渲到离屏 HDR（t0Active=false 回落 swapchain）
                 .addBindingSet(b.set)
                 .addVertexBuffer(nvrhi::VertexBufferBinding()
                     .setBuffer(vertexBuffer_).setSlot(0).setOffset(0))
                 .setIndexBuffer(nvrhi::IndexBufferBinding()
                     .setBuffer(indexBuffer_).setFormat(nvrhi::Format::R32_UINT).setOffset(0));
            state.viewport.addViewportAndScissorRect(viewport);
            cmd->setGraphicsState(state);
            nvrhi::DrawArguments args;
            args.setVertexCount(b.indexCount)   // drawIndexed 复用 vertexCount 表示索引数
                .setStartIndexLocation(b.startIndex);
            noteDraw();  // M-TR0 K1: draw-call counter
            cmd->drawIndexed(args);
        }
    }
    // M-GIV0：froxel 体积雾（缺省 density=0 一行不执行；tonemap 前串接）。
    if (params.froxeDensity > 0.0f && t0Active) {
        std::string frErr;
        if (!drawFroxe(cmd, params, viewport, frErr))
            nl::core::log::deviceError("froxe", frErr);
    }
    // T0 T2：HDR 场景色 → swapchain 直通合成（per-prim 批次路径出口）。
    if (t0Active) {
        std::string tmErr;
        if (!presentTonemap(cmd, framebuffer, viewport, tmErr))
            nl::core::log::deviceError("t0", tmErr);
    }
}

// ---- M-P3：物理调试线框叠加管线（LINE_LIST）----
// 固定容量动态 VB：ensure 时一次建足（kDebugLineCap 顶点），每帧 writeBuffer 重写
// 当前帧的线段顶点流，绝不中途重建——规避 frame-in-flight 期间重建 VB 的隐患。
namespace {
constexpr std::uint32_t kDebugLineCap = 262144u;  // 顶点数（= 131072 段线），调试够用
}

bool DebugLines::ensure(nvrhi::IDevice* device, const nvrhi::FramebufferInfo& info,
                        const char* shaderSuffix, const char* vsEntry, const char* psEntry,
                        std::string& outError) {
    if (pipeline_) return true;

    // 加载 debug_line 双目标字节码（同一份 .slang 出 spv/dxil）。
    auto path = [shaderSuffix](const char* stage) {
        return nl::core::paths::shaderDir() + "/debug_line." + stage + "." + shaderSuffix;
    };
    std::vector<std::uint8_t> vsBlob, psBlob;
    if (!readFileBytes(path("vs").c_str(), vsBlob) ||
        !readFileBytes(path("ps").c_str(), psBlob)) {
        outError = std::string("failed to load debug_line shader (") + shaderSuffix + ")";
        return false;
    }
    nvrhi::ShaderDesc vsDesc;
    vsDesc.setShaderType(nvrhi::ShaderType::Vertex).setEntryName(vsEntry);
    nvrhi::ShaderDesc psDesc;
    psDesc.setShaderType(nvrhi::ShaderType::Pixel).setEntryName(psEntry);
    vs_ = device->createShader(vsDesc, vsBlob.data(), vsBlob.size());
    ps_ = device->createShader(psDesc, psBlob.data(), psBlob.size());
    if (!vs_ || !ps_) { outError = "createShader failed for debug_line"; return false; }

    // volatile CB：mvp（float4x4 = 64 B）
    nvrhi::BufferDesc cbDesc;
    cbDesc.byteSize = 64;
    cbDesc.isConstantBuffer = true;
    cbDesc.isVolatile = true;
    cbDesc.maxVersions = 16;
    cbDesc.debugName = "DebugLineConstants";
    constants_ = device->createBuffer(cbDesc);
    if (!constants_) { outError = "createBuffer failed for debug line constants"; return false; }

    // 固定容量动态 VB（LINE_LIST 顶点流：6 float/顶点 = 24 B）
    nvrhi::BufferDesc vbDesc;
    vbDesc.byteSize = kDebugLineCap * 24u;
    vbDesc.isVertexBuffer = true;
    vbDesc.debugName = "DebugLineVB";
    vbDesc.initialState = nvrhi::ResourceStates::CopyDest;
    vbDesc.keepInitialState = true;   // 每帧命令列表开头回 CopyDest → 可反复 writeBuffer
    vertexBuffer_ = device->createBuffer(vbDesc);
    if (!vertexBuffer_) { outError = "createBuffer failed for debug line VB"; return false; }
    capacity_ = kDebugLineCap;

    // 绑定布局：只有 b0（volatile CB）
    nvrhi::BindingLayoutDesc layoutDesc;
    layoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0));
    bindingLayout_ = device->createBindingLayout(layoutDesc);
    if (!bindingLayout_) { outError = "createBindingLayout failed for debug lines"; return false; }

    nvrhi::BindingSetDesc setDesc;
    setDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_));
    bindingSet_ = device->createBindingSet(setDesc, bindingLayout_);
    if (!bindingSet_) { outError = "createBindingSet failed for debug lines"; return false; }

    // 输入布局：POSITION(float3) + COLOR(float3)，stride 24
    nvrhi::VertexAttributeDesc attrs[2] = {
        nvrhi::VertexAttributeDesc().setName("POSITION").setFormat(nvrhi::Format::RGB32_FLOAT)
            .setOffset(0).setBufferIndex(0).setElementStride(24),
        nvrhi::VertexAttributeDesc().setName("COLOR").setFormat(nvrhi::Format::RGB32_FLOAT)
            .setOffset(12).setBufferIndex(0).setElementStride(24),
    };
    inputLayout_ = device->createInputLayout(attrs, 2, vs_);
    if (!inputLayout_) { outError = "createInputLayout failed for debug lines"; return false; }

    nvrhi::GraphicsPipelineDesc desc;
    desc.setPrimType(nvrhi::PrimitiveType::LineList)
        .setVertexShader(vs_).setFragmentShader(ps_)
        .setInputLayout(inputLayout_).addBindingLayout(bindingLayout_);
    desc.renderState.rasterState
        .setFrontCounterClockwise(true)
        .setFillMode(nvrhi::RasterFillMode::Solid)
        .setCullMode(nvrhi::RasterCullMode::None);
    // 叠加层：depth test 开、depth write 关——被实体遮挡的线段不显示，但不写深度。
    desc.renderState.depthStencilState.enableDepthTest().disableDepthWrite();
    pipeline_ = device->createGraphicsPipeline(desc, info);
    if (!pipeline_) { outError = "createGraphicsPipeline failed for debug lines"; return false; }
    return true;
}

void DebugLines::draw(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* framebuffer,
                      const nvrhi::Viewport& viewport, const FrameParams& params) {
    if (!pipeline_ || !params.debugLineData || params.debugLineVertexCount == 0) return;
    std::uint32_t n = params.debugLineVertexCount;
    if (n > capacity_) {
        // 超出固定容量（调试用途通常不会）：截断并告警一次，避免越界写。
        nl::core::log::deviceError("DebugLines",
            std::string("line vertex count ")
                + std::to_string(n) + " exceeds fixed capacity "
                + std::to_string(capacity_) + "; clamped");
        n = capacity_;
    }
    // 每帧重写 mvp（volatile CB）+ 线段顶点流（动态 VB，CopyDest+keepInitialState）。
    cmd->writeBuffer(constants_, params.mvp, 64);
    cmd->writeBuffer(vertexBuffer_, params.debugLineData, n * 24u);

    nvrhi::GraphicsState state;
    state.setPipeline(pipeline_)
         .setFramebuffer(framebuffer)
         .addBindingSet(bindingSet_)
         .addVertexBuffer(nvrhi::VertexBufferBinding()
             .setBuffer(vertexBuffer_).setSlot(0).setOffset(0));
    state.viewport.addViewportAndScissorRect(viewport);
    cmd->setGraphicsState(state);
    nvrhi::DrawArguments args;
    args.setVertexCount(n);   // LINE_LIST：顶点数即绘制顶点数
    cmd->draw(args);
}

void DebugLines::invalidate() {
    pipeline_     = nullptr;
    inputLayout_  = nullptr;
    bindingLayout_ = nullptr;
    bindingSet_   = nullptr;
    vs_ = nullptr;
    ps_ = nullptr;
    constants_    = nullptr;
    vertexBuffer_ = nullptr;
    capacity_     = 0;
}

void DebugLines::shutdown() {
    invalidate();
}

void Scene::drawDebugLines(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* framebuffer,
                           const nvrhi::Viewport& viewport, const FrameParams& params) {
    // M-P3：仅当显式开启且数据非空才绘制（缺省零开销，S7.0 基线不变）。
    if (!params.debugLines) return;
    dbgLines_.draw(cmd, framebuffer, viewport, params);
}

// ---- M-PT0：粒子叠加层（CPU 固定步长模拟 + instanced billboard）----

namespace {

// 与 M1.3 clusterColor 同族的 pcg 整数 hash——粒子参数从发射序列号推导，
// 无时间/时钟输入：run-to-run 与跨后端逐位一致（截图确定性前提）。
std::uint32_t particleHash(std::uint32_t v) {
    v = v * 747796405u + 2891336453u;
    v = ((v >> ((v >> 28u) + 4u)) ^ v) * 277803737u;
    v = (v >> 22u) ^ v;
    return v;
}
// [0,1) 均匀（24 位精度）。
float particleRand01(std::uint32_t v) {
    return static_cast<float>(v & 0xFFFFFFu) / 16777215.0f;
}

// M-PT4 E2：分段线性关键帧采样（端点 clamp；退化段 area==0 取左键——
// 与 Effekseer Gradient::GetColorAndIntensity/GetAlpha 同构：lower_bound 找段
// → 线性插值；keys 按 t 非降序，loadNfx 从严校验）。keys 每键 = {t, v...}。
float particleSampleKey1(const std::vector<std::array<float, 2>>& keys, float t) {
    if (t <= keys.front()[0]) return keys.front()[1];
    if (t >= keys.back()[0])  return keys.back()[1];
    std::size_t i = 1;
    while (i < keys.size() && keys[i][0] < t) ++i;
    if (i >= keys.size()) return keys.back()[1];
    const float area = keys[i][0] - keys[i - 1][0];
    if (area <= 0.0f) return keys[i - 1][1];
    const float a = (t - keys[i - 1][0]) / area;
    return keys[i][1] * a + keys[i - 1][1] * (1.0f - a);
}
void particleSampleKey3(const std::vector<std::array<float, 4>>& keys, float t, float out[3]) {
    if (t <= keys.front()[0]) {
        out[0] = keys.front()[1]; out[1] = keys.front()[2]; out[2] = keys.front()[3];
        return;
    }
    if (t >= keys.back()[0]) {
        out[0] = keys.back()[1]; out[1] = keys.back()[2]; out[2] = keys.back()[3];
        return;
    }
    std::size_t i = 1;
    while (i < keys.size() && keys[i][0] < t) ++i;
    if (i >= keys.size()) {
        out[0] = keys.back()[1]; out[1] = keys.back()[2]; out[2] = keys.back()[3];
        return;
    }
    const float area = keys[i][0] - keys[i - 1][0];
    if (area <= 0.0f) {
        out[0] = keys[i - 1][1]; out[1] = keys[i - 1][2]; out[2] = keys[i - 1][3];
        return;
    }
    const float a = (t - keys[i - 1][0]) / area;
    for (int c = 0; c < 3; ++c)
        out[c] = keys[i][c + 1] * a + keys[i - 1][c + 1] * (1.0f - a);
}

// 喷泉发射器常数：M-PT1 起参数面进 Particles::Params（scene.hpp），此处只留
// legacy 锚点使用的发射点与固定步长（nfx 路径经 params_ 覆写）。
constexpr float kParticleStepDt  = 1.0f / 60.0f;  // 固定逻辑步长（M-GL 物理同款纪律）
constexpr float kEmitterPos[3] = {0.0f, -0.55f, 0.0f};

// CB 布局（与 particles.slang 的 cbuffer b0 逐字节对应，128 B）。
struct ParticleConstantsCB {
    float mvp[16];
    float camRight[4];
    float camUp[4];
    float params[4];   // x = billboard 整体尺寸倍率；y = 贴图开关；z = Y/X 比；w = flipbook 开关
    float uvRect[4];   // M-PT3：flipbook UV 区域（xy=offset zw=cell；非 flipbook = 0,0,1,1）
};
static_assert(sizeof(ParticleConstantsCB) == 128, "particle cbuffer layout must match shader");

} // namespace

bool Particles::ensure(nvrhi::IDevice* device, const nvrhi::FramebufferInfo& info,
                       const char* shaderSuffix, std::string& outError) {
    // M-PT2：贴图惰性建（loadNfx 存 basename 后首帧触发；失败回退软圆盘不炸帧）。
    // 纹理只在这里建（device 可用）；像素上传推迟到 draw 里（writeTexture 需要
    // cmd list，DX12/Vulkan 走 upload buffer 内部 copy）。
    if (textureDirty_) {
        textureDirty_ = false;
        std::string texErr;
        if (!ensureTexture(device, texErr)) {
            nl::core::log::deviceError("Particles", texErr + " (soft-disc fallback)");
            texture_ = nullptr;
        }
    }
    if (pipeline_) return true;

    // 加载 particles 双目标字节码（同一份 .slang 出 spv/dxil）。
    auto path = [shaderSuffix](const char* stage) {
        return nl::core::paths::shaderDir() + "/particles." + stage + "." + shaderSuffix;
    };
    std::vector<std::uint8_t> vsBlob, psBlob;
    if (!readFileBytes(path("vs").c_str(), vsBlob) ||
        !readFileBytes(path("ps").c_str(), psBlob)) {
        outError = std::string("failed to load particles shader (") + shaderSuffix + ")";
        return false;
    }
    // SPIR-V 恒 main、DXIL 入口由 -entry 定（NVRHI 忽略 DX12 entryName）——
    // 两个后端统一传 "main"（debug_line 同款，§2.4）。
    nvrhi::ShaderDesc vsDesc;
    vsDesc.setShaderType(nvrhi::ShaderType::Vertex).setEntryName("main");
    nvrhi::ShaderDesc psDesc;
    psDesc.setShaderType(nvrhi::ShaderType::Pixel).setEntryName("main");
    vs_ = device->createShader(vsDesc, vsBlob.data(), vsBlob.size());
    ps_ = device->createShader(psDesc, psBlob.data(), psBlob.size());
    if (!vs_ || !ps_) { outError = "createShader failed for particles"; return false; }

    // volatile CB：128 B（mvp + 相机基向量 + 预留），每帧全量覆写（§2.7 纪律）。
    nvrhi::BufferDesc cbDesc;
    cbDesc.byteSize = sizeof(ParticleConstantsCB);
    cbDesc.isConstantBuffer = true;
    cbDesc.isVolatile = true;
    cbDesc.maxVersions = 16;
    cbDesc.debugName = "ParticleConstants";
    constants_ = device->createBuffer(cbDesc);
    if (!constants_) { outError = "createBuffer failed for particle constants"; return false; }

    // 实例数据 SSBO：每实例 64 B（float4×4，M-PT5 扩 misc2 spare 段；v0~v2
    // 成员偏移不变），structStride 必须与 shader 视角一致。每帧 CopyDest 起步
    // （writeBuffer）→ 帧内 SRV 动态晋升（visibleList 同款状态纪律，§2.15）。
    nvrhi::BufferDesc instDesc;
    instDesc.byteSize = kMaxParticles * sizeof(ParticleGpu);
    instDesc.structStride = sizeof(ParticleGpu);
    instDesc.initialState = nvrhi::ResourceStates::CopyDest;
    instDesc.keepInitialState = true;
    instDesc.debugName = "ParticleInstances";
    instanceData_ = device->createBuffer(instDesc);
    if (!instanceData_) { outError = "createBuffer failed for particle instances"; return false; }

    // 绑定布局：b0 volatile CB + t0 StructuredBuffer + t1 贴图 + s0 采样器
    // （M-PT2；§2.7：单管线单一 set）。
    nvrhi::BindingLayoutDesc layoutDesc;
    layoutDesc.setVisibility(nvrhi::ShaderType::All)
        .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
        .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(0))
        .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
        .addItem(nvrhi::BindingLayoutItem::Sampler(0));
    bindingLayout_ = device->createBindingLayout(layoutDesc);
    if (!bindingLayout_) { outError = "createBindingLayout failed for particles"; return false; }

    // M-PT2：1x1 白 dummy（无贴图占位，引擎空纹理槽先例，过 NVRHI 校验）+ Linear
    // clamp 采样器。像素上传走 draw 里的 writeTexture（dummyPendingUpload_ 门控）。
    if (!dummyTex_) {
        nvrhi::TextureDesc d;
        d.setWidth(1).setHeight(1);
        d.setFormat(nvrhi::Format::RGBA8_UNORM);
        d.setInitialState(nvrhi::ResourceStates::CopyDest);
        d.keepInitialState = true;
        d.debugName = "ParticleTexDummy";
        dummyTex_ = device->createTexture(d);
        if (!dummyTex_) { outError = "createTexture failed for particle dummy"; return false; }
        dummyPendingUpload_ = true;
    }
    if (!sampler_) {
        nvrhi::SamplerDesc sDesc;
        sDesc.setAllFilters(true)   // bool 语义：true = Linear（nvrhi.h 惯例）
            .setMipFilter(true)     // M-PT3：mip 线性（纹理带全 mip 链；dummy 1x1 无 mip 不受影响）
            .setAllAddressModes(nvrhi::SamplerAddressMode::Clamp);
        sampler_ = device->createSampler(sDesc);
        if (!sampler_) { outError = "createSampler failed for particles"; return false; }
    }

    nvrhi::BindingSetDesc setDesc;
    setDesc.addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_));
    setDesc.addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(0, instanceData_));
    setDesc.addItem(nvrhi::BindingSetItem::Texture_SRV(1, texture_ ? texture_ : dummyTex_));
    setDesc.addItem(nvrhi::BindingSetItem::Sampler(0, sampler_));
    bindingSet_ = device->createBindingSet(setDesc, bindingLayout_);
    if (!bindingSet_) { outError = "createBindingSet failed for particles"; return false; }

    // 管线：TriangleList + 无 input layout（VS 用 SV_VertexID/SV_InstanceID 顶点
    // 拉取，cull 路径同款）。alpha blend + depth test 开 / write 关 + cull None
    // （billboard 两面可见）。不写深度 → 不遮挡后续 HUD。
    // M-PT1：additive 变体管线懒建（同一份 shader/绑定布局，仅混合方程不同；
    // §2.7 单管线单一 BindingSet——两条管线共享同一 bindingLayout_/bindingSet_）。
    auto makePipeline = [&](nvrhi::BlendFactor srcColor, nvrhi::BlendFactor dstColor) {
        nvrhi::GraphicsPipelineDesc desc;
        desc.setPrimType(nvrhi::PrimitiveType::TriangleList)
            .setVertexShader(vs_).setFragmentShader(ps_)
            .addBindingLayout(bindingLayout_);
        desc.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setFillMode(nvrhi::RasterFillMode::Solid)
            .setCullMode(nvrhi::RasterCullMode::None);
        desc.renderState.depthStencilState.enableDepthTest().disableDepthWrite();
        nvrhi::BlendState::RenderTarget rt;
        rt.setBlendEnable(true);
        rt.setSrcBlend(srcColor);
        rt.setDestBlend(dstColor);
        rt.setSrcBlendAlpha(nvrhi::BlendFactor::One);
        rt.setDestBlendAlpha(nvrhi::BlendFactor::InvSrcAlpha);
        desc.renderState.blendState.setRenderTarget(0, rt);
        return device->createGraphicsPipeline(desc, info);
    };
    pipeline_ = makePipeline(nvrhi::BlendFactor::SrcAlpha, nvrhi::BlendFactor::InvSrcAlpha);
    if (!pipeline_) { outError = "createGraphicsPipeline failed for particles"; return false; }
    return true;
}

// M-PT2：nfx 贴图惰性建。读 <repo>/assets/efx/textures/<basename> → stbi 解码
// （强制 4 通道 RGBA8）→ 建空 RGBA8_UNORM 纹理 + 像素暂存（draw 里 writeTexture
// 上传——建纹时无 cmd list 可用）。颜色口径：原样采样不做 sRGB 转换，与引擎粒子
// 颜色线性直接算的既有口径一致（M-PT0 起全链无 gamma）。
// 注意 nl::core::paths::assetDir() 注入的是 assets/models（M0.7 model 白名单口径），粒子资产
// 在 assets/efx——取其父目录拼 efx/textures。
bool Particles::ensureTexture(nvrhi::IDevice* device, std::string& outError) {
    const std::string path = std::string(nl::core::paths::assetDir() + "/../efx/textures/") + textureBasename_;
    std::vector<std::uint8_t> buf;
    if (!readFileBytes(path.c_str(), buf)) {
        outError = "nfx texture not found: " + path;
        return false;
    }
    int w = 0, h = 0, comp = 0;
    stbi_uc* pixels = stbi_load_from_memory(buf.data(), static_cast<int>(buf.size()),
                                            &w, &h, &comp, 4);
    if (!pixels || w <= 0 || h <= 0) {
        outError = "nfx texture decode failed: " + textureBasename_;
        return false;
    }
    const std::uint32_t uW = static_cast<std::uint32_t>(w);
    const std::uint32_t uH = static_cast<std::uint32_t>(h);
    texturePixels_.assign(reinterpret_cast<const std::uint8_t*>(pixels),
                          reinterpret_cast<const std::uint8_t*>(pixels) + uW * uH * 4u);
    stbi_image_free(pixels);
    texW_ = uW;
    texH_ = uH;

    // M-PT3：CPU box-filter mip 链（逐层 2×2 均值下采样，纯整数/加法运算
    // = 跨次运行逐位确定；奇数尺寸层取 floor，右/下边缘用 clamp 取样）。
    // 全链存进 texturePixels_ 平铺（层 0 = W×H，层 n = (W>>n)×(H>>n)，
    // 每层行距 = 层宽×4 无 padding），上传时按层 writeTexture。
    {
        const std::uint32_t maxDim = (uW > uH) ? uW : uH;
        std::uint32_t levels = 1;
        while ((maxDim >> levels) > 0) ++levels;   // log2(maxDim)+1（1x1 封底）
        texMipCount_ = levels;
        std::vector<std::uint8_t> chain = texturePixels_;  // 层 0
        std::uint32_t pw = uW, ph = uH;
        for (std::uint32_t l = 1; l < levels; ++l) {
            const std::uint32_t nw = (pw > 1) ? (pw >> 1) : 1;
            const std::uint32_t nh = (ph > 1) ? (ph >> 1) : 1;
            std::vector<std::uint8_t> nl(size_t(nw) * nh * 4u);
            for (std::uint32_t y = 0; y < nh; ++y) {
                for (std::uint32_t x = 0; x < nw; ++x) {
                    // 2×2 均值；pw/ph 为 1 时采样越界 → clamp 到 0（同像素）
                    const std::uint32_t x1 = (x * 2u + 1u < pw) ? x * 2u + 1u : x * 2u;
                    const std::uint32_t y1 = (y * 2u + 1u < ph) ? y * 2u + 1u : y * 2u;
                    const std::uint8_t* s00 = &chain[(size_t(y * 2u) * pw + x * 2u) * 4u];
                    const std::uint8_t* s01 = &chain[(size_t(y * 2u) * pw + x1) * 4u];
                    const std::uint8_t* s10 = &chain[(size_t(y1) * pw + x * 2u) * 4u];
                    const std::uint8_t* s11 = &chain[(size_t(y1) * pw + x1) * 4u];
                    std::uint8_t* dst = &nl[(size_t(y) * nw + x) * 4u];
                    for (int c = 0; c < 4; ++c)
                        dst[c] = std::uint8_t((s00[c] + s01[c] + s10[c] + s11[c]) >> 2);
                }
            }
            chain.swap(nl);
            texturePixels_.insert(texturePixels_.end(), chain.begin(), chain.end());
            pw = nw; ph = nh;
        }
    }

    nvrhi::TextureDesc d;
    d.setWidth(uW).setHeight(uH);
    d.setFormat(nvrhi::Format::RGBA8_UNORM);
    d.setMipLevels(texMipCount_);   // M-PT3：全 mip 链（远处粒子抗闪烁）
    d.setInitialState(nvrhi::ResourceStates::CopyDest);   // writeTexture 后转 ShaderResource
    d.keepInitialState = true;
    d.debugName = "ParticleTexture";
    texture_ = device->createTexture(d);
    if (!texture_) {
        texturePixels_.clear();
        texMipCount_ = 1;
        outError = "createTexture failed for " + textureBasename_;
        return false;
    }
    texturePendingUpload_ = true;
    nl::core::log::infoCh("scene", "[Particles] nfx texture: ", textureBasename_,
                        " (", w, "x", h, ")");
    return true;
}

void Particles::step(float dt) {
    // 1. 积分 + 摘除死亡（swap-remove；换上来的元素 continue 重进本帧积分，
    //    数组序 = spawn 序保持稳定，确定性不受摘除方式影响）。
    //    M-PT1：加速度走 params_.accel（nfx 折算的常加速度；legacy = -y 重力）。
    for (std::size_t i = 0; i < pool_.size(); ) {
        Sim& p = pool_[i];
        p.life -= dt;
        if (p.life <= 0.0f) {
            p = pool_.back();
            pool_.pop_back();
            continue;
        }
        p.vel[0] += params_.accel[0] * dt;
        p.vel[1] += params_.accel[1] * dt;
        p.vel[2] += params_.accel[2] * dt;
        p.pos[0] += p.vel[0] * dt;
        p.pos[1] += p.vel[1] * dt;
        p.pos[2] += p.vel[2] * dt;
        // M-PT5 E5：角度积分（Effekseer rotation velocity 同口径，无旋转恒
        // angVel=0 → angle += 0.0f*dt = angle IEEE 精确不变）。
        p.angle += p.angVel * dt;
        ++i;
    }
    // 2. 发射：发射率积分 + floor 取整（固定 dt 下每步发射数确定）。
    //    M-PT4 E1：nfx 路径 rate 区间驱动——每帧从 rate 专用 pcg 序列（rateSeq_，
    //    与粒子 spawnSeq_ 流完全独立，新占位禁复用纪律）抽 [rateMin, rateMin+rateSpan]。
    //    rateSpan=0 时 rRate = rateMin + rnd*0 = rateMin（IEEE 精确恒等），存量
    //    定值 .nfx 与旧均值口径逐位同 → pt1~pt3 基线零漂移。legacy 路径逐字保留。
    float rateThisFrame = params_.rate;
    if (nfxActive_) {
        const float rRate = particleRand01(particleHash(rateSeq_ * 11u + 0x5EED1u));
        rateThisFrame = params_.rateMin + rRate * params_.rateSpan;
        ++rateSeq_;
    }
    spawnAccum_ += rateThisFrame * dt;
    std::uint32_t spawn = static_cast<std::uint32_t>(spawnAccum_);
    spawnAccum_ -= static_cast<float>(spawn);
    for (std::uint32_t k = 0; k < spawn && pool_.size() < kMaxParticles; ++k) {
        const std::uint32_t s = spawnSeq_++;
        Sim p;
        if (!nfxActive_) {
            // ---- M-PT0 legacy 喷泉（逐位不动：M-PT0 基线字节复现的前提）----
            const float rx = particleRand01(particleHash(s * 5u + 0u)) * 2.0f - 1.0f;
            const float rz = particleRand01(particleHash(s * 5u + 1u)) * 2.0f - 1.0f;
            const float rSpd = particleRand01(particleHash(s * 5u + 2u));
            const float rLife = particleRand01(particleHash(s * 5u + 3u));
            const float rSize = particleRand01(particleHash(s * 5u + 4u));
            p.pos[0] = kEmitterPos[0]; p.pos[1] = kEmitterPos[1]; p.pos[2] = kEmitterPos[2];
            // 锥形初速：向上为主 + 水平散布，归一化后乘幅值。
            const float dx = rx * params_.spread, dy = 1.0f, dz = rz * params_.spread;
            const float invLen = 1.0f / std::sqrt(dx * dx + dy * dy + dz * dz);
            const float speed = params_.speedMin + rSpd * params_.speedSpan;
            p.vel[0] = dx * invLen * speed;
            p.vel[1] = dy * invLen * speed;
            p.vel[2] = dz * invLen * speed;
            p.maxLife = params_.lifeMin + rLife * params_.lifeSpan;
            p.life = p.maxLife;
            p.size = params_.sizeMin + rSize * params_.sizeSpan;
            // M-PT5：legacy 恒无旋转/方形（VS 恒等链的 CPU 侧锚点）。
            p.angle = 0.0f; p.angVel = 0.0f; p.ratioY = 1.0f;
        } else {
            // ---- M-PT1 .nfx：box 初速 min/max 逐轴 lerp + 定长寿命/尺寸 ----
            const float rv0 = particleRand01(particleHash(s * 5u + 0u));
            const float rv1 = particleRand01(particleHash(s * 5u + 1u));
            const float rv2 = particleRand01(particleHash(s * 5u + 2u));
            const float rLife = particleRand01(particleHash(s * 5u + 3u));
            p.pos[0] = params_.spawn[0];
            p.pos[1] = params_.spawn[1];
            p.pos[2] = params_.spawn[2];
            p.vel[0] = params_.velMin[0] + rv0 * (params_.velMax[0] - params_.velMin[0]);
            p.vel[1] = params_.velMin[1] + rv1 * (params_.velMax[1] - params_.velMin[1]);
            p.vel[2] = params_.velMin[2] + rv2 * (params_.velMax[2] - params_.velMin[2]);
            p.maxLife = params_.lifeMin + rLife * params_.lifeSpan;
            p.life = p.maxLife;
            p.size = params_.sizeMin;
            // M-PT5 E5/R1：新随机槽（s*7u+0x100u+{0,1,2}，输入空间与旧 5 槽
            // s*5u+{0..4} 永不相交——2s=slot-256 无解——存量字段公式一字不动
            // = 逐位零漂移）。span=0 时 min + rnd*0 = min（IEEE 恒等，与 M-PT4
            // E1 rate span=0 论证同构）：无旋转资产 angle 恒 0、无 sizeYRange
            // 资产 ratioY 逐粒子复制 params_.ratioY（与 CB 标量同值同位模式）。
            const float rAng   = particleRand01(particleHash(s * 7u + 0x100u + 0u));
            const float rAngV  = particleRand01(particleHash(s * 7u + 0x100u + 1u));
            const float rSizeY = particleRand01(particleHash(s * 7u + 0x100u + 2u));
            p.angle  = params_.angMin + rAng * params_.angSpan;
            p.angVel = params_.angVelMin + rAngV * params_.angVelSpan;
            p.ratioY = params_.sizeYRangeEnabled
                     ? (params_.sizeYAbsMin + rSizeY * params_.sizeYAbsSpan) / params_.sizeMin
                     : params_.ratioY;
        }
        pool_.push_back(p);
    }
    // 3. 填 GPU 绘制流：颜色/alpha 生命周期曲线在 CPU 端算好（shader 只画）。
    gpuData_.clear();
    gpuData_.reserve(pool_.size());
    for (const Sim& p : pool_) {
        const float t = 1.0f - p.life / p.maxLife;   // 0 = 新生，1 = 死亡
        ParticleGpu g;
        g.posSize[0] = p.pos[0];
        g.posSize[1] = p.pos[1];
        g.posSize[2] = p.pos[2];
        g.posSize[3] = p.size * (0.6f + 0.4f * (1.0f - t));   // 随寿命略收缩
        if (!nfxActive_) {
            // legacy：黄 → 橙红；alpha：出生快速淡入 × 死亡淡出（乘积曲线，无开关跳变）。
            g.colorAlpha[0] = 1.0f;
            g.colorAlpha[1] = 0.85f - 0.55f * t;
            g.colorAlpha[2] = 0.35f - 0.27f * t;
            const float aIn  = std::min(1.0f, t * 8.0f);
            const float aOut = std::min(1.0f, (1.0f - t) * 3.0f);
            g.colorAlpha[3] = aIn * aOut;
        } else if (params_.colorCurve.enabled) {
            // M-PT4 E2：colorCurve 关键帧采样（RGB 三键 + alpha 键；fadeIn/fadeOut
            // 乘在曲线上，与线性路径同口径）。CPU 采样零 shader 改动。
            float rgb[3];
            particleSampleKey3(params_.colorCurve.colorKeys, t, rgb);
            g.colorAlpha[0] = rgb[0];
            g.colorAlpha[1] = rgb[1];
            g.colorAlpha[2] = rgb[2];
            float aIn = 1.0f, aOut = 1.0f;
            if (params_.fadeIn > 0.0f)
                aIn = std::min(1.0f, (1.0f - p.life / p.maxLife) * p.maxLife / params_.fadeIn);
            if (params_.fadeOut > 0.0f)
                aOut = std::min(1.0f, p.life / params_.fadeOut);
            g.colorAlpha[3] = particleSampleKey1(params_.colorCurve.alphaKeys, t) * aIn * aOut;
        } else {
            // nfx：colorStart→colorEnd 线性 lerp（M-PT1 原式逐字保留，基线字节复现前提）；
            // fadeIn/fadeOut（秒）乘积曲线。
            g.colorAlpha[0] = params_.colorStart[0] + (params_.colorEnd[0] - params_.colorStart[0]) * t;
            g.colorAlpha[1] = params_.colorStart[1] + (params_.colorEnd[1] - params_.colorStart[1]) * t;
            g.colorAlpha[2] = params_.colorStart[2] + (params_.colorEnd[2] - params_.colorStart[2]) * t;
            float aIn = 1.0f, aOut = 1.0f;
            if (params_.fadeIn > 0.0f)
                aIn = std::min(1.0f, (1.0f - p.life / p.maxLife) * p.maxLife / params_.fadeIn);
            if (params_.fadeOut > 0.0f)
                aOut = std::min(1.0f, p.life / params_.fadeOut);
            g.colorAlpha[3] = params_.colorStart[3] * aIn * aOut;
        }
        // M-PT3：flipbook 帧号 CPU 折算（Effekseer GetUV 同式，纯整数运算确定性
        // 无碍）。elapsed 恢复出生起算秒数后 ×60 = LivingTime（Efke 帧单位），
        // +0.5f 取整消除逐帧浮点减法累积误差的截断抖动。loop 折算三式与
        // Effekseer UVFunctions::GetUV 逐式对应。非 flipbook 恒 (0,0)（配合
        // CB uvRect=(0,0,1,1)，VS 统一公式恒等于 M-PT2 texUv）。
        if (params_.flipbook.enabled) {
            const float elapsed = p.maxLife - p.life;   // 出生起算秒数
            const int livingFrames = int(elapsed * 60.0f + 0.5f);
            int frameNum = int(float(livingFrames) / params_.flipbook.frameLength);
            const int fc = params_.flipbook.countX * params_.flipbook.countY;
            if (params_.flipbook.loopType == 0) {          // once：末帧驻留
                if (frameNum >= fc) frameNum = fc - 1;
            } else if (params_.flipbook.loopType == 1) {   // loop
                frameNum %= fc;
            } else {                                       // reverse（来回循环）
                const bool rev = (frameNum / fc) % 2 == 1;
                frameNum %= fc;
                if (rev) frameNum = fc - 1 - frameNum;
            }
            g.progressMisc[0] = float(frameNum % params_.flipbook.countX);
            g.progressMisc[1] = float(frameNum / params_.flipbook.countX);
        } else {
            g.progressMisc[0] = 0.0f; g.progressMisc[1] = 0.0f;
        }
        // M-PT5：z = 该粒子角度（弧度，无旋转恒 0 → VS cos/sin IEEE 恒等），
        // w = 该粒子 Y/X 比（定值 = params_.ratioY 精确复制 → 与旧 CB 标量
        // g_params.z 同值，VS cy*w 逐位同 cy*z）。misc2 = spare 恒 0。
        g.progressMisc[2] = p.angle;
        g.progressMisc[3] = p.ratioY;
        g.misc2[0] = 0.0f; g.misc2[1] = 0.0f; g.misc2[2] = 0.0f; g.misc2[3] = 0.0f;
        gpuData_.push_back(g);
    }
    aliveCount_ = static_cast<std::uint32_t>(gpuData_.size());
}

void Particles::draw(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* framebuffer,
                     const nvrhi::Viewport& viewport, const FrameParams& params,
                     const char* shaderSuffix) {
    // 懒建（随视口格式一次建好；失败不炸整帧，本帧跳过下帧重试——hizFailed_ 同款口径）。
    if (!pipeline_) {
        std::string err;
        if (!ensure(cmd->getDevice(), framebuffer->getFramebufferInfo(), shaderSuffix, err)) {
            nl::core::log::deviceError("Particles", err + " (skipping this frame)");
            return;
        }
    }
    // M-PT1：additive 管线懒建（仅 nfx blend=additive 时需要；同 shader/绑定布局）。
    nvrhi::GraphicsPipelineHandle activePipeline = pipeline_;
    if (nfxActive_ && params_.additive && !pipelineAdditive_) {
        nvrhi::GraphicsPipelineDesc desc;
        desc.setPrimType(nvrhi::PrimitiveType::TriangleList)
            .setVertexShader(vs_).setFragmentShader(ps_)
            .addBindingLayout(bindingLayout_);
        desc.renderState.rasterState
            .setFrontCounterClockwise(true)
            .setFillMode(nvrhi::RasterFillMode::Solid)
            .setCullMode(nvrhi::RasterCullMode::None);
        desc.renderState.depthStencilState.enableDepthTest().disableDepthWrite();
        nvrhi::BlendState::RenderTarget rt;
        rt.setBlendEnable(true);
        rt.setSrcBlend(nvrhi::BlendFactor::One);          // additive：src*1 + dst*1
        rt.setDestBlend(nvrhi::BlendFactor::One);
        rt.setSrcBlendAlpha(nvrhi::BlendFactor::One);
        rt.setDestBlendAlpha(nvrhi::BlendFactor::InvSrcAlpha);
        desc.renderState.blendState.setRenderTarget(0, rt);
        pipelineAdditive_ = cmd->getDevice()->createGraphicsPipeline(
            desc, framebuffer->getFramebufferInfo());
        if (!pipelineAdditive_) {
            nl::core::log::deviceError("Particles", "createGraphicsPipeline failed for additive (fall back to alpha)");
        }
    }
    if (nfxActive_ && params_.additive && pipelineAdditive_)
        activePipeline = pipelineAdditive_;
    // 每帧固定步长一步：粒子状态 = 已渲染帧数的纯函数（截图确定性前提）。
    step(kParticleStepDt);
    if (aliveCount_ == 0) return;

    // M-PT2：贴图像素上传（建纹时无 cmd list，推迟到首帧这里；writeTexture +
    // setTextureState 同列表——0x87d 第一坑同源纪律：上传与状态转换不跨列表）。
    if (texturePendingUpload_ || dummyPendingUpload_) {
        static const std::uint8_t kWhite[4] = {255, 255, 255, 255};
        if (texturePendingUpload_) {
            // M-PT3：全 mip 层逐层上传（texturePixels_ 平铺布局见 ensureTexture；
            // writeTexture 第 3 参 = mip 层号，NVRHI staging 内部按 subresource 路由）。
            {
                const std::uint8_t* base = texturePixels_.data();
                std::uint32_t pw = texW_, ph = texH_;
                std::size_t off = 0;
                for (std::uint32_t l = 0; l < texMipCount_; ++l) {
                    cmd->writeTexture(texture_, 0, l, base + off, pw * 4u);
                    off += std::size_t(pw) * ph * 4u;
                    pw = (pw > 1) ? (pw >> 1) : 1;
                    ph = (ph > 1) ? (ph >> 1) : 1;
                }
            }
            cmd->setTextureState(texture_, nvrhi::AllSubresources,
                                 nvrhi::ResourceStates::ShaderResource);
            texturePixels_.clear();
            texturePixels_.shrink_to_fit();
            texturePendingUpload_ = false;
        }
        if (dummyPendingUpload_) {
            cmd->writeTexture(dummyTex_, 0, 0, kWhite, 4u);
            cmd->setTextureState(dummyTex_, nvrhi::AllSubresources,
                                 nvrhi::ResourceStates::ShaderResource);
            dummyPendingUpload_ = false;
        }
    }

    // 每帧重写 CB（volatile 全量覆写）：mvp + 相机基向量。
    // 列主序 view 矩阵的 right/up = 第 0/1 行的 xyz（m[col*4+row]）。
    ParticleConstantsCB cb;
    std::memcpy(cb.mvp, params.mvp, sizeof(cb.mvp));
    cb.camRight[0] = params.view[0]; cb.camRight[1] = params.view[4];
    cb.camRight[2] = params.view[8]; cb.camRight[3] = 0.0f;
    cb.camUp[0] = params.view[1]; cb.camUp[1] = params.view[5];
    cb.camUp[2] = params.view[9]; cb.camUp[3] = 0.0f;
    cb.params[0] = 1.0f;
    cb.params[1] = texture_ ? 1.0f : 0.0f;  // M-PT2：PS 贴图开关（0 = 软圆盘路径）
    cb.params[2] = params_.ratioY;          // M-PT2：Y/X 尺寸比（方形恒 1.0 保形）
    cb.params[3] = params_.flipbook.enabled ? 1.0f : 0.0f; // M-PT3：VS flipbook UV 开关
    // M-PT3：flipbook UV 区域。非 flipbook 恒 (0,0,1,1)——VS 统一公式在此取值下
    // 精确恒等于 M-PT2 的 texUv（×1.0/+0.0 IEEE 恒等，pt0/pt1/pt2 软圆盘+恒等
    // 贴图路径零漂移）；flipbook 时 = .nfx offset/cell。
    if (params_.flipbook.enabled) {
        cb.uvRect[0] = params_.flipbook.offsetU;
        cb.uvRect[1] = params_.flipbook.offsetV;
        cb.uvRect[2] = params_.flipbook.cellW;
        cb.uvRect[3] = params_.flipbook.cellH;
    } else {
        cb.uvRect[0] = 0.0f; cb.uvRect[1] = 0.0f;
        cb.uvRect[2] = 1.0f; cb.uvRect[3] = 1.0f;
    }
    cmd->writeBuffer(constants_, &cb, sizeof(cb));
    cmd->writeBuffer(instanceData_, gpuData_.data(),
                     aliveCount_ * static_cast<std::uint32_t>(sizeof(ParticleGpu)));

    nvrhi::GraphicsState state;
    state.setPipeline(activePipeline)
         .setFramebuffer(framebuffer)
         .addBindingSet(bindingSet_);
    state.viewport.addViewportAndScissorRect(viewport);
    cmd->setGraphicsState(state);
    nvrhi::DrawArguments args;
    args.setVertexCount(6);          // 每实例两枚三角形（VS 按 SV_VertexID 展开）
    args.setInstanceCount(aliveCount_);
    cmd->draw(args);
}

// M-PT1：.nfx v1 加载端。M-TOOL1 拆分：文件读取/命名留本函数，JSON→Params
// 折算进 parseNfxJson_（与编辑器 setParamsNfxJson 共用同一校验面，保证面板
// 调参与文件加载行为逐字段一致）。运行时零 Effekseer 依赖。
bool Particles::loadNfx(const char* path, std::string& outError) {
    std::vector<std::uint8_t> buf;
    if (!readFileBytes(path, buf)) {
        outError = std::string("cannot open .nfx: ") + path;
        return false;
    }
    buf.push_back(0);   // parseNfxJson_ 收 C 文本（nlohmann const char* 重载按 '\0' 截断）
    if (!parseNfxJson_(reinterpret_cast<const char*>(buf.data()), outError)) return false;
    nfxName_ = path;
    const std::size_t slash = nfxName_.find_last_of("/\\");
    if (slash != std::string::npos) nfxName_ = nfxName_.substr(slash + 1);
    return true;
}

// M-TOOL1：编辑器调参入口。JSON 文本 → Params（nfxName_ 保持不变；成功后
// 模拟状态归零重启，与文件加载同口径）。
bool Particles::setParamsNfxJson(const char* jsonText, std::string& outError) {
    return parseNfxJson_(jsonText, outError);
}

// M-TOOL1：NFX1 JSON 文本 → Params 折算共用体。
bool Particles::parseNfxJson_(const char* text, std::string& outError) {
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(text);
    } catch (const std::exception& e) {
        outError = std::string(".nfx json parse failed: ") + e.what();
        return false;
    }
    if (!j.is_object() || j.value("magic", "") != "NFX1") {
        outError = ".nfx bad magic (want NFX1)";
        return false;
    }
    if (!j.contains("emitter") || !j.contains("render")) {
        outError = ".nfx missing emitter/render section";
        return false;
    }
    const nlohmann::json& e = j["emitter"];
    const nlohmann::json& r = j["render"];
    auto getArr2 = [&](const nlohmann::json& o, const char* k, float out[2]) {
        if (!o.contains(k) || !o[k].is_array() || o[k].size() != 2) return false;
        out[0] = o[k][0].get<float>();
        out[1] = o[k][1].get<float>();
        return true;
    };
    auto getArr3 = [&](const nlohmann::json& o, const char* k, float out[3]) {
        if (!o.contains(k) || !o[k].is_array() || o[k].size() != 3) return false;
        for (int a = 0; a < 3; ++a) out[a] = o[k][a].get<float>();
        return true;
    };
    auto getArr4 = [&](const nlohmann::json& o, const char* k, float out[4]) {
        if (!o.contains(k) || !o[k].is_array() || o[k].size() != 4) return false;
        for (int c = 0; c < 4; ++c) out[c] = o[k][c].get<float>();
        return true;
    };

    float rate[2], life[2], spawn[3], vMin[3], vMax[3], accel[3];
    float cStart[4], cEnd[4], size[2];
    if (!getArr2(e, "rate", rate) || !getArr2(e, "life", life) ||
        !getArr3(e, "spawnPoint", spawn) || !getArr3(e, "velocityMin", vMin) ||
        !getArr3(e, "velocityMax", vMax) || !getArr3(e, "accel", accel) ||
        !getArr4(r, "colorStart", cStart) || !getArr4(r, "colorEnd", cEnd) ||
        !r.contains("size") || !r["size"].is_array() || r["size"].size() != 2) {
        outError = ".nfx malformed arrays";
        return false;
    }
    size[0] = r["size"][0].get<float>();
    size[1] = r["size"][1].get<float>();

    Params p;             // 从 NFX1 缺省起折算（不复带 legacy 字段）
    // M-PT4 E1：rate 区间驱动（原「0.5*(min+max) 取均值」降级移除）。span=0 =
    // 定值，step 端 IEEE 恒等；负 span 钳 0（min>max 视作定值 min）。
    p.rateMin = rate[0];
    p.rateSpan = rate[1] > rate[0] ? (rate[1] - rate[0]) : 0.0f;
    p.lifeMin = life[0];
    p.lifeSpan = life[1] > life[0] ? (life[1] - life[0]) : 0.0f;
    p.spawn[0] = spawn[0]; p.spawn[1] = spawn[1]; p.spawn[2] = spawn[2];
    p.velMin[0] = vMin[0]; p.velMin[1] = vMin[1]; p.velMin[2] = vMin[2];
    p.velMax[0] = vMax[0]; p.velMax[1] = vMax[1]; p.velMax[2] = vMax[2];
    p.accel[0] = accel[0]; p.accel[1] = accel[1]; p.accel[2] = accel[2];
    p.sizeMin = size[0];
    p.ratioY = (size[0] > 0.0f && size[1] != size[0])
                   ? (size[1] / size[0]) : 1.0f;    // M-PT2：Y/X 比（方形精确 1.0 保形）
    p.sizeSpan = 0.0f;                               // v1 定长尺寸
    for (int c = 0; c < 4; ++c) {
        p.colorStart[c] = cStart[c] / 255.0f;        // .nfx 色值 0..255 → 线性 0..1
        p.colorEnd[c]   = cEnd[c] / 255.0f;
    }
    p.fadeIn = r.value("fadeIn", 0.0f);
    p.fadeOut = r.value("fadeOut", 0.0f);
    std::string blend = r.value("blend", "alpha");
    p.additive = (blend == "additive");

    // M-PT5 E5：可选旋转（emitter.ang / emitter.angVel，弧度区间 = vendored
    // Effekseer runtime 口径）。缺省/缺字段 = 无旋转（angSpan=angVelSpan=0 →
    // spawn 端 angle 恒 0，VS cos=1/sin=0 IEEE 恒等）。校验从严——畸形即拒。
    if (e.contains("ang") || e.contains("angVel")) {
        if (!e.contains("ang") || !e.contains("angVel") ||
            !e["ang"].is_array() || e["ang"].size() != 2 ||
            !e["angVel"].is_array() || e["angVel"].size() != 2) {
            outError = ".nfx malformed ang/angVel (want [min,max] radian pairs)";
            return false;
        }
        const float aMin = e["ang"][0].get<float>();
        const float aMax = e["ang"][1].get<float>();
        const float aVelMin = e["angVel"][0].get<float>();
        const float aVelMax = e["angVel"][1].get<float>();
        p.angMin = aMin;
        p.angSpan = aMax > aMin ? (aMax - aMin) : 0.0f;   // 负区间钳 0（同 rate 口径）
        p.angVelMin = aVelMin;
        p.angVelSpan = aVelMax > aVelMin ? (aVelMax - aVelMin) : 0.0f;
    }

    // M-PT5 R1：可选 per-particle sizeY（render.sizeYRange，绝对米区间；折算
    // 成 Y/X 比进实例流，VS 弃 CB 标量 g_params.z）。缺省 = 无 → sizeYRange
    // 不启用，spawn 端 ratioY 逐粒子复制 params_.ratioY（与旧 CB 同值恒等）。
    if (r.contains("sizeYRange")) {
        if (!r["sizeYRange"].is_array() || r["sizeYRange"].size() != 2) {
            outError = ".nfx malformed sizeYRange (want [min,max] meter pair)";
            return false;
        }
        const float syMin = r["sizeYRange"][0].get<float>();
        const float syMax = r["sizeYRange"][1].get<float>();
        if (!(syMin > 0.0f) || !(syMax > 0.0f)) {
            outError = ".nfx sizeYRange values must be > 0";
            return false;
        }
        p.sizeYRangeEnabled = true;
        p.sizeYAbsMin = syMin;
        p.sizeYAbsSpan = syMax > syMin ? (syMax - syMin) : 0.0f;
    }

    // M-PT4 E2：可选 colorCurve（缺省/缺字段 = 无 → 走 colorStart/colorEnd 线性
    // lerp 原路径）。校验从严——畸形即拒（返回 false，加载端保持 legacy 参数）。
    // 键值单位与 colorStart/colorEnd 一致为 0..255，此处在校验通过后归一化 0..1；
    // t ∈ [0,1] 非降序（NaN 因比较恒 false 一并拒）。
    if (r.contains("colorCurve")) {
        const nlohmann::json& cc = r["colorCurve"];
        if (!cc.is_object() || !cc.contains("colorKeys") || !cc.contains("alphaKeys") ||
            !cc["colorKeys"].is_array() || !cc["alphaKeys"].is_array() ||
            cc["colorKeys"].empty() || cc["alphaKeys"].empty()) {
            outError = ".nfx malformed colorCurve object";
            return false;
        }
        auto parseKeys = [](const nlohmann::json& arr, int nch,
                            std::vector<std::array<float, 4>>& out4,   // colorKeys 落这里
                            std::vector<std::array<float, 2>>& out2,   // alphaKeys 落这里
                            bool isColor) -> bool {
            float prevT = -1.0f;
            for (const auto& k : arr) {
                if (!k.is_array() || static_cast<int>(k.size()) != nch + 1) return false;
                const float t = k[0].get<float>();
                if (!(t >= 0.0f && t <= 1.0f) || t < prevT) return false;
                if (isColor) {
                    std::array<float, 4> v = {t, 0.0f, 0.0f, 0.0f};
                    for (int c = 0; c < 3; ++c) {
                        const float x = k[c + 1].get<float>();
                        if (!(x >= 0.0f && x <= 255.0f)) return false;
                        v[c + 1] = x / 255.0f;
                    }
                    out4.push_back(v);
                } else {
                    const float a = k[1].get<float>();
                    if (!(a >= 0.0f && a <= 255.0f)) return false;
                    out2.push_back({t, a / 255.0f});
                }
                prevT = t;
            }
            return true;
        };
        if (!parseKeys(cc["colorKeys"], 3, p.colorCurve.colorKeys, p.colorCurve.alphaKeys, true) ||
            !parseKeys(cc["alphaKeys"], 1, p.colorCurve.colorKeys, p.colorCurve.alphaKeys, false)) {
            outError = ".nfx colorCurve keys out of range (want [t,r,g,b]/[t,a], t 0..1 non-decreasing, values 0..255)";
            return false;
        }
        p.colorCurve.enabled = true;
    }

    // M-PT3：flipbook 可选字段（缺省/缺字段 = 无）。字段校验从严——畸形即拒
    // （exit 路径返回 false，加载端保持 legacy 参数不变）。
    if (r.contains("flipbook")) {
        const nlohmann::json& fb = r["flipbook"];
        if (!fb.is_object() || !fb.contains("frameLength") || !fb.contains("countX") ||
            !fb.contains("countY") || !fb.contains("loop") || !fb.contains("offset") ||
            !fb.contains("cell") || !fb["offset"].is_array() || fb["offset"].size() != 2 ||
            !fb["cell"].is_array() || fb["cell"].size() != 2) {
            outError = ".nfx malformed flipbook object";
            return false;
        }
        p.flipbook.enabled = true;
        p.flipbook.frameLength = fb["frameLength"].get<float>();
        p.flipbook.countX = fb["countX"].get<int>();
        p.flipbook.countY = fb["countY"].get<int>();
        p.flipbook.loopType = fb["loop"].get<int>();
        p.flipbook.offsetU = fb["offset"][0].get<float>();
        p.flipbook.offsetV = fb["offset"][1].get<float>();
        p.flipbook.cellW = fb["cell"][0].get<float>();
        p.flipbook.cellH = fb["cell"][1].get<float>();
        if (p.flipbook.frameLength <= 0.0f || p.flipbook.countX <= 0 || p.flipbook.countY <= 0 ||
            p.flipbook.loopType < 0 || p.flipbook.loopType > 2 ||
            p.flipbook.cellW <= 0.0f || p.flipbook.cellH <= 0.0f) {
            outError = ".nfx flipbook params out of range";
            return false;
        }
    }

    // M-PT2：贴图 basename（.efkefc 内部相对路径只取尾段；运行时解析为
    // assets/efx/textures/<basename>，首帧 ensureTexture 找不到/解码失败回退软圆盘）。
    // 注意 texture 字段可能为 JSON null（M-PT1 转换器对无贴图特效的产物）——
    // value() 遇 null 抛 type_error 而非返回默认值，必须显式判 null。
    const std::string tex = (r.contains("texture") && r["texture"].is_string())
                                ? r["texture"].get<std::string>() : "";
    textureBasename_.clear();
    textureDirty_ = false;
    if (!tex.empty() && tex != "null") {
        const std::size_t tp = tex.find_last_of("/\\");
        textureBasename_ = (tp == std::string::npos) ? tex : tex.substr(tp + 1);
        textureDirty_ = true;
    }

    params_ = p;
    nfxActive_ = true;
    // nfxName_ 不动：parseNfxJson_ 无路径语义（loadNfx 事后按 path 设，
    // setParamsNfxJson 保持当前名——编辑器调参不改名）。

    // 模拟状态归零重启：粒子时间线从加载帧出发（spawnSeq=0 → pcg 流确定性重启）。
    pool_.clear();
    gpuData_.clear();
    aliveCount_ = 0;
    spawnAccum_ = 0.0f;
    spawnSeq_ = 0;
    rateSeq_ = 0;   // M-PT4 E1：rate 采样序列随时间线归零
    return true;
}

// M-TOOL1：当前 Params → NFX1 JSON 文本（编辑器 getState/saveNfx 数据源）。
// 与 loadNfx 读取面镜像：可选段（ang/sizeYRange/colorCurve/flipbook）仅启用
// 时写出；颜色 0..255 浮点（loadNfx get<float> 全兼容，round-trip 不经 int
// 截断丢精度）；texture 空 = JSON null（M-PT1 转换器口径）。
std::string Particles::paramsNfxJson() const {
    nlohmann::json j;
    j["magic"]  = "NFX1";
    j["source"] = "nl editor (M-TOOL1 RPC)";
    auto& e = j["emitter"];
    e["rate"]  = {params_.rateMin, params_.rateMin + params_.rateSpan};
    e["life"]  = {params_.lifeMin, params_.lifeMin + params_.lifeSpan};
    e["spawnPoint"]   = {params_.spawn[0],  params_.spawn[1],  params_.spawn[2]};
    e["velocityMin"]  = {params_.velMin[0], params_.velMin[1], params_.velMin[2]};
    e["velocityMax"]  = {params_.velMax[0], params_.velMax[1], params_.velMax[2]};
    e["accel"]        = {params_.accel[0],  params_.accel[1],  params_.accel[2]};
    // loadNfx 侧 ang/angVel 成对出现（有任一必须两者齐），序列化同口径成对。
    if (params_.angMin != 0.0f || params_.angSpan > 0.0f ||
        params_.angVelMin != 0.0f || params_.angVelSpan > 0.0f) {
        e["ang"]    = {params_.angMin,    params_.angMin + params_.angSpan};
        e["angVel"] = {params_.angVelMin, params_.angVelMin + params_.angVelSpan};
    }
    auto& r = j["render"];
    r["blend"] = params_.additive ? "additive" : "alpha";
    for (int c = 0; c < 4; ++c) {
        r["colorStart"].push_back(params_.colorStart[c] * 255.0f);
        r["colorEnd"].push_back(params_.colorEnd[c] * 255.0f);
    }
    r["size"] = {params_.sizeMin,
                 params_.sizeYRangeEnabled ? params_.sizeMin
                                           : params_.sizeMin * params_.ratioY};
    if (params_.sizeYRangeEnabled)
        r["sizeYRange"] = {params_.sizeYAbsMin, params_.sizeYAbsMin + params_.sizeYAbsSpan};
    if (params_.colorCurve.enabled) {
        auto& cc = r["colorCurve"];
        for (const auto& k : params_.colorCurve.colorKeys)
            cc["colorKeys"].push_back({k[0], k[1] * 255.0f, k[2] * 255.0f, k[3] * 255.0f});
        for (const auto& k : params_.colorCurve.alphaKeys)
            cc["alphaKeys"].push_back({k[0], k[1] * 255.0f});
    }
    r["fadeIn"]  = params_.fadeIn;
    r["fadeOut"] = params_.fadeOut;
    if (params_.flipbook.enabled) {
        auto& fb = r["flipbook"];
        fb["frameLength"] = params_.flipbook.frameLength;
        fb["countX"] = params_.flipbook.countX;
        fb["countY"] = params_.flipbook.countY;
        fb["loop"]   = params_.flipbook.loopType;
        fb["offset"] = {params_.flipbook.offsetU, params_.flipbook.offsetV};
        fb["cell"]   = {params_.flipbook.cellW,   params_.flipbook.cellH};
    }
    if (textureBasename_.empty()) r["texture"] = nullptr;
    else                          r["texture"] = textureBasename_;
    return j.dump(2);
}

// M-TOOL1：序列化当前参数写盘（编辑器 Save 按钮）。
bool Particles::saveNfx(const char* path, std::string& outError) const {
    std::ofstream f(path, std::ios::binary);
    if (!f) {
        outError = std::string("cannot write .nfx: ") + path;
        return false;
    }
    f << paramsNfxJson();
    if (!f.good()) {
        outError = std::string("write failed: ") + path;
        return false;
    }
    return true;
}

void Particles::invalidate() {
    pipeline_      = nullptr;
    pipelineAdditive_ = nullptr;
    bindingLayout_ = nullptr;
    bindingSet_    = nullptr;
    vs_ = nullptr;
    ps_ = nullptr;
    constants_     = nullptr;
    instanceData_  = nullptr;
    // M-PT2：texture_/dummyTex_/sampler_ 是 device 级资源，随 resize 重建管线时
    // 保留（bindingSet 重建会重新引用现句柄）；textureDirty_/pending 状态不动。
    // CPU 模拟状态（pool_/gpuData_/spawnAccum_/spawnSeq_）不清：管线随 resize
    // 重建是显示层的事，模拟时间线不能断（断续帧会破坏确定性叙事，也丢画面连续性）。
}

void Particles::shutdown() {
    invalidate();
    texture_ = nullptr;
    dummyTex_ = nullptr;
    sampler_ = nullptr;
    textureDirty_ = false;
    texturePendingUpload_ = false;
    dummyPendingUpload_ = false;
    textureBasename_.clear();
    texturePixels_.clear();
    texW_ = 0; texH_ = 0;
    pool_.clear();
    gpuData_.clear();
    aliveCount_ = 0;
    spawnAccum_ = 0.0f;
    spawnSeq_   = 0;
    rateSeq_    = 0;   // M-PT4 E1：rate 采样序列同步归零
}

// M-TOOL1：编辑器 getState 数据源（状态 + NFX1 doc 一体 JSON）。
// doc 包在 "nfx" 键下（setParams 只回传该子对象），状态键平级。
std::string Scene::particlesStateJson() const {
    nlohmann::json j;
    try {
        j["nfx"] = nlohmann::json::parse(particles_.paramsNfxJson());
    } catch (...) {
        j["nfx"] = nlohmann::json::object();   // 自产文本，理论到不了；兜底空 doc
    }
    j["active"] = particles_.nfxActive() ? 1 : 0;
    j["name"]   = particles_.nfxName();
    j["alive"]  = static_cast<int>(particles_.aliveCount());
    return j.dump();
}

void Scene::drawParticles(nvrhi::ICommandList* cmd, nvrhi::IFramebuffer* framebuffer,
                          const nvrhi::Viewport& viewport, const FrameParams& params) {
    // M-PT0：仅当显式开启才步进 + 绘制（缺省零开销，既有模式基线一像素不动）。
    if (!params.particles) return;
    particles_.draw(cmd, framebuffer, viewport, params, shaderSuffix_.c_str());
}

// M-SC7：ECS 场景资源子集释放（shutdownEcsScene）。清单 = initScene 建立的
// 全部句柄（场景管线/batch/灯缓冲/中性兜底纹理/阴影链 + 计数归零）。两个消费点：
//   1. Scene::shutdown()（原 M-E1b.0 块原位收编，语义逐位不变）；
//   2. Scene::initScene() 开头（可重入：运行期脚本 attach/detach 后 viewer 帧边界
//      整场景重建，拍板方案 A——initScene 曾不可重入，重复调用会泄漏 GPU 资源）。
// device 存活期调用纪律不变（P9 V2 中性纹理 UAF 口径，见块内注释）。
void Scene::shutdownEcsScene() {
    sceneMode_ = false;
    vsScene_ = nullptr;
    psScene_ = nullptr;
    psSceneBlend_ = nullptr;   // G8：blend 专用像素入口（shutdown 清单纪律）
    sceneLights_ = nullptr;
    // M-LTC0：矩形面光 CB + LTC LUT（shutdown 清单纪律：Scene 新增 GPU 对象必进，
    // 漏 = Vulkan 退出 139）。
    rectLightCB_ = nullptr;
    ltcLutBuf_ = nullptr;
    ltcLutSRV_ = false;
    sceneInputLayout_ = nullptr;
    sceneBindingLayout_ = nullptr;
    // M-NL2-C：天穹背景资源（set 引用 layout+CB，按声明逆序 = set 先置空）。
    vsSkyBg_ = nullptr;
    psSkyBg_ = nullptr;
    skyBgSet_ = nullptr;
    skyBgLayout_ = nullptr;
    skyBgCB_ = nullptr;
    pipelineSkyBg_ = nullptr;
    // P9 V2：中性 PBR 兜底纹理同样必须在 device 存活期释放——漏在此置空会拖到
    // Scene 析构（晚于 vkDestroyDevice）→ vkDestroyImage on dead device → UAF →
    // 退出段错误（139）。与上方 T0 离屏链同机理（2026-11-13 bisect 实锤：
    // 仅创建不绑定不写入也复现，删创建即 clean）。
    sceneNeutralNormal_ = nullptr;
    sceneNeutralMR_ = nullptr;
    sceneNeutralOccl_ = nullptr;
    sceneNeutralEmissive_ = nullptr;
    sceneBatches_.clear();
    pipelineSceneBack_ = nullptr;
    pipelineSceneNone_ = nullptr;
    pipelineSceneWireBack_ = nullptr;
    pipelineSceneWireNone_ = nullptr;
    pipelineSceneBlend_ = nullptr;   // G8：blend PSO——漏此 = Vulkan 退出 139/UAF
                                     // （句柄拖到 Scene 析构晚于 vkDestroyDevice；
                                     // M-TOON pipelineOutlineScene_ 同款先例）
    // M-ASG1 §0：ECS 描边壳资源（set 随 sceneBatches_.clear() 释放；layout/
    // shader 独立句柄在此清——UAF 纪律，M-TOON Vulkan 139 实锤先例）。
    pipelineOutlineScene_ = nullptr;
    outlineSceneBindingLayout_ = nullptr;
    vsOutlineScene_ = nullptr;
    psOutlineScene_ = nullptr;
    // M-ASG1 §1：逐实例属性表 + 逐 prim 覆盖表（GPU 对象随 device 存活期清）。
    objAttrs_ = nullptr;
    primShadingModes_.clear();
    sceneInstanceCapacity_ = 0;
    objAttrsTrackSRV_ = false;
    sceneLightInvSumI1_ = 0.0f;
    // M-E1b.4：阴影资源随场景一并清空（数组句柄置空 + 计数/矩阵归零）。
    vsShadow_ = nullptr;
    psShadow_ = nullptr;
    shadowInputLayout_ = nullptr;
    shadowBindingLayout_ = nullptr;
    shadowLightCB_ = nullptr;
    shadowConstants_ = nullptr;
    shadowMap_ = nullptr;
    shadowCmpSampler_ = nullptr;   // M-ASG0：--shadow-hw 比较采样器随场景重载重建
    for (auto& fb : shadowFb_) fb = nullptr;
    pipelineShadow_ = nullptr;
    shadowCount_ = 0;
    sceneAmbient_ = 0.28f;
    sceneLightCount_ = 0;
    sceneInstanceCount_ = 0;
}

void Scene::shutdown() {
    // M-ASG0：toon ramp LUT / 描边色 CB / 阴影比较采样器（device 存活期释放，
    // S15 UAF 纪律——M-TOON 漏登记 = Vulkan 退出 139 实锤先例）。
    toonRampTex_ = nullptr;
    outlineColorCB_ = nullptr;
    shadowCmpSampler_ = nullptr;
    // M-IBL0：env 资源组（纹理×3 + CB×3 + layout/set/PSO/shader 全清——
    // shutdown 纪律同上，Vulkan 退出 139 防线）。
    envEquirect_ = nullptr;
    envCubeAtlas_ = nullptr;
    envGgxAtlas_ = nullptr;
    envGgxCube_ = nullptr;   // 2026-11-29：原生 .env 真 cube（漏=VK 退出 AV 清单成员）
    envLambertAtlas_ = nullptr;
    envCharlieAtlas_ = nullptr;   // P0-3
    brdfLut_ = nullptr;
    babylonBrdfLut_ = nullptr;
    for (auto& c : bakeCb_) c = nullptr;
    lutCb_ = nullptr;
    envBgCb_ = nullptr;
    pfLayout_ = nullptr;
    panSet_ = nullptr;
    for (auto& s : pfSets_) s = nullptr;
    for (auto& s : chSets_) s = nullptr;   // P0-3
    lamSet_ = nullptr;
    dsLayout_ = nullptr;
    for (auto& s : dsSets_) s = nullptr;
    lutLayout_ = nullptr;
    lutSet_ = nullptr;
    chLutSet_ = nullptr;   // P0-3
    envBgLayout_ = nullptr;
    envBgSet_ = nullptr;
    panPSO_ = nullptr;
    pfPSO_ = nullptr;
    dsPSO_ = nullptr;
    lamPSO_ = nullptr;
    lutPSO_ = nullptr;
    chPSO_ = nullptr;      // P0-3
    chLutPSO_ = nullptr;   // P0-3
    csPan_ = nullptr;
    csDs_ = nullptr;
    csPf_ = nullptr;
    csLam_ = nullptr;
    csLut_ = nullptr;
    csCharlie_ = nullptr;      // P0-3
    csCharlieLut_ = nullptr;   // P0-3
    vsEnvBg_ = nullptr;
    psEnvBg_ = nullptr;
    pipelineEnvBg_ = nullptr;
    envOn_ = false;
    envReady_ = false;
    envIntensity_ = 1.0f;
    // M8.1：TLAS 资源（AS 句柄 + 探针管线，device 存活期释放）。
    tlasReady_ = false;
    tlasInstanceCount_ = 0;
    tlasBuildMs_ = 0.0f;
    tlasFrameIndex_ = 0;
    tlasTimer_.shutdown();
    tlas_ = nullptr;
    // M-CITY-LIT：城市 AS 清单——先 TLAS（引用方）后 BLAS（被引用方），
    // NVRHI 句柄置空即释放（与上方 tlas_ 同口径；声明逆序析构兜底不冲突）。
    cityTlasReady_ = false;
    cityTlasInstanceCount_ = 0;
    cityTlasTimer_.shutdown();
    cityTlas_ = nullptr;
    cityBlasReady_ = false;
    cityBlasTimer_.shutdown();
    for (auto& b : cityBlas_) b = nullptr;
    for (auto& b : cityBlasVB_) b = nullptr;
    for (auto& b : cityBlasIB_) b = nullptr;
    cityBlas_.clear(); cityBlasVB_.clear(); cityBlasIB_.clear();
    probeReady_ = false;
    probeFailed_ = false;
    probeSubmitted_ = 0;
    probePolledSlot_ = -1;
    csTlasProbe_ = nullptr;
    probeLayout_ = nullptr;
    probeSet_ = nullptr;
    probePSO_ = nullptr;
    probeOut_ = nullptr;
    for (auto& rb : probeReadback_) rb = nullptr;
    // M8.2：rt 调试射线资源（compute/呈现管线 + UAV 目标，device 存活期释放）。
    rt_ = false;
    rtNoTlasLogged_ = false;
    rtDevice_ = nullptr;
    t0Device_ = nullptr;
    rtW_ = 0;
    rtH_ = 0;
    csRt_ = nullptr;
    vsRtPresent_ = nullptr;
    psRtPresent_ = nullptr;
    rtPSO_ = nullptr;
    rtPresentPSO_ = nullptr;
    rtComputeLayout_ = nullptr;
    rtComputeSet_ = nullptr;
    rtPresentLayout_ = nullptr;
    rtPresentSet_ = nullptr;
    rtConstants_ = nullptr;
    rtTarget_ = nullptr;
    // T0：离屏 HDR / velocity / history ping-pong（raster 主路径懒建，device 存活期
    // 释放——不在此置空会拖到 Scene 析构（晚于 vkDestroyDevice）→ use-after-free
    // → 退出段错误（139），与上方 NVRHI device 包装的关停次序陷阱同机理）。
    hdrSceneColor_ = nullptr;
    // REF-T10：透射副本 + init 期 dummy 同批释放（M-IBL2 新增；漏登 = ~Scene
    // 晚于 vkDestroyDevice → VK 退出 AV，2026-11-30 实锤）。
    transmissionBg_ = nullptr;
    transmissionDummy_ = nullptr;
    hdrColorFb_ = nullptr;
    velocity_ = nullptr;
    history0_ = nullptr;
    history1_ = nullptr;
    t0Depth_ = nullptr;
    hdrSceneFb_ = nullptr;
    t0W_ = 0;
    t0H_ = 0;
    t0Parity_ = 0;
    psBlitToHdr_ = nullptr;
    blitPSO_ = nullptr;
    blitLayout_ = nullptr;
    blitSet_ = nullptr;
    psTonemap_ = nullptr;
    tonemapPSO_ = nullptr;
    tonemapLayout_ = nullptr;
    tonemapSet_ = nullptr;
    // M9.0：shadow 链句柄（rtTarget_ / present 共用对象已在上面统一释放）。
    shadow_ = false;
    shadowFailed_ = false;
    shadowNoTlasLogged_ = false;
    csDirect_ = nullptr;
    directPSO_ = nullptr;
    directComputeLayout_ = nullptr;
    directComputeSet_ = nullptr;
    directConstants_ = nullptr;
    directW_ = 0;
    directH_ = 0;
    // M15.1：csDirectVsm 双入口链句柄。
    csDirectVsm_ = nullptr;
    directVsmPSO_ = nullptr;
    directVsmLayout_ = nullptr;
    directVsmSet_ = nullptr;
    directVsmW_ = 0;
    directVsmH_ = 0;
    // M9.2：reference 链句柄（rtTarget_ / present 共用对象已在上面统一释放）。
    reference_ = false;
    refFailed_ = false;
    refNoTlasLogged_ = false;
    samplesDone_ = 0;
    refFramesTarget_ = 0;
    refProgress_ = 0.0f;
    refW_ = 0;
    refH_ = 0;
    csReference_ = nullptr;
    // M10.3：reference-gi / compare 资源（同 device 存活期释放口径）。
    csReferenceGI_ = nullptr;
    refGICB_ = nullptr;
    refGIPSO_ = nullptr;
    // M-PTR0：路径追踪 shader + 管线（shutdown 清单纪律）。
    csPathTrace_ = nullptr;
    refPTPSO_ = nullptr;
    psCompare_ = nullptr;
    compareTex_ = nullptr;
    compareSampler_ = nullptr;
    comparePSO_ = nullptr;
    compareLayout_ = nullptr;
    compareSet_ = nullptr;
    for (auto& s : compareCubeSets_) s = nullptr;   // M-TOOL2：cube 逐面 set（shutdown 清单纪律）
    for (auto& t : compareCubeTex_) t = nullptr;    // M-TOOL2：cube 逐面纹理（同上）
    compareIsCube_ = false;
    psRefPresent_ = nullptr;
    refPSO_ = nullptr;
    refPresentPSO_ = nullptr;
    refComputeLayout_ = nullptr;
    refComputeSet_ = nullptr;
    refPresentLayout_ = nullptr;
    refPresentSet_ = nullptr;
    refConstants_ = nullptr;
    // M-NL0：bloom 资源（同 device 存活期释放口径；漏登记 = 析构晚于 vkDestroyDevice UAF）。
    bloomA_ = nullptr;
    bloomB_ = nullptr;
    bloomFbA_ = nullptr;
    bloomFbB_ = nullptr;
    psBloomExtract_ = nullptr;
    psBloomBlurH_ = nullptr;
    psBloomBlurV_ = nullptr;
    bloomExtractPSO_ = nullptr;
    bloomBlurHPSO_ = nullptr;
    bloomBlurVPSO_ = nullptr;
    bloomLayout_ = nullptr;
    bloomExtractLayout_ = nullptr;
    bloomSetA_ = nullptr;
    bloomSetB_ = nullptr;
    bloomSetHdr_ = nullptr;
    bloomConstants_ = nullptr;
    // M-NL1：godrays 资源 19 项逐一对照成员名单（S15 UAF 铁律：漏一项 = VULKAN
    // 退出崩；M-NL0 bloomExtractLayout_ 漏登先例）。GPU 句柄 17 + CPU 副本 1 +
    // 无遗漏核对：mask/accum/depth/fb×2/CB/ps×5/pso×3/layout×2/set×2 = 17 ✓。
    godMask_ = nullptr;
    godAccum_ = nullptr;
    godDepth_ = nullptr;
    godMaskFb_ = nullptr;
    godAccumFb_ = nullptr;
    godCB_ = nullptr;
    psGodraysBlack_ = nullptr;
    vsGodraysQuad_ = nullptr;
    psGodraysQuad_ = nullptr;
    vsGodraysFull_ = nullptr;
    psGodraysRadial_ = nullptr;
    godOcclPSO_ = nullptr;
    godQuadPSO_ = nullptr;
    godRadialPSO_ = nullptr;
    godQuadLayout_ = nullptr;
    godRadialLayout_ = nullptr;
    godQuadSet_ = nullptr;
    godRadialSet_ = nullptr;
    sceneLightDescs_.clear();
    sceneLightDescs_.shrink_to_fit();
    // M10.0：probe-place 资源（velocity/probe/dots 三管线 + 自建深度 + atlas
    // ping-pong，device 存活期释放——T0 教训：漏登记 = 析构晚于 vkDestroyDevice UAF）。
    probe_ = false;
    probeFailed_ = false;
    probeDevice_ = nullptr;
    probeFirstFrame_ = true;
    probeParity_ = 0;
    probeW_ = 0;
    probeH_ = 0;
    probeBaseRes_ = 0;
    probeLogged_ = false;
    probeTraceLogged_ = false;
    probeGatherLogged_ = false;
    probeGatherFirst_ = true;
    vsVelocity_ = nullptr;
    psVelocity_ = nullptr;
    csPlace_ = nullptr;
    csTrace_ = nullptr;
    csGather_ = nullptr;
    csGatherCompose_ = nullptr;
    vsProbeDots_ = nullptr;
    psProbeDots_ = nullptr;
    velocityCB_ = nullptr;
    probeCB_ = nullptr;
    traceCB_ = nullptr;
    gatherCB_ = nullptr;
    velocityLayout_ = nullptr;
    velocitySet_ = nullptr;
    placeLayout_ = nullptr;
    placeSet_[0] = nullptr;
    placeSet_[1] = nullptr;
    traceLayout_ = nullptr;
    traceSet_[0] = nullptr;
    traceSet_[1] = nullptr;
    gatherLayout_ = nullptr;
    gatherSet_[0] = nullptr;
    gatherSet_[1] = nullptr;
    gatherPSO_ = nullptr;
    gatherComposePSO_ = nullptr;
    gatherLinear_ = nullptr;
    // S12 M12.0：filter 链句柄同 T0 口径，必须随 device 存活期释放
    //（拖到 Scene 析构会晚于 vkDestroyDevice → 退出段错误 139）。
    csFilterTemporal_ = nullptr;
    filterCB_ = nullptr;
    filterLayout_ = nullptr;
    filterSet_[0] = nullptr;
    filterSet_[1] = nullptr;
    filterPSO_ = nullptr;
    // S12 M12.1：空间层句柄同批释放（同 M12.0「必须随 device 存活期释放」口径）
    csFilterSpatial_ = nullptr;
    filterSpatialLayout_ = nullptr;
    filterSpatialPSO_ = nullptr;
    // GIV2b（判定 1=A）：sync 链句柄同批释放（Scene 新增 GPU 对象必进 shutdown
    // 清单铁律——M12.2/M14C1 三犯教训，落码即登记）。
    csFilterSyncHistory_ = nullptr;
    // GIV2b 挂账清偿：城市 velocity prepass 句柄同批释放（同上铁律）。
    csCityVelocity_ = nullptr;
    cityVelLayout_ = nullptr;
    cityVelSet_ = nullptr;
    cityVelPSO_ = nullptr;
    cityVelCB_ = nullptr;
    filterSyncLayout_ = nullptr;
    filterSyncSet_[0] = nullptr;
    filterSyncSet_[1] = nullptr;
    filterSyncPSO_ = nullptr;
    // M14B1（S14-B）：restir 链句柄同批释放（同上口径）。
    csRestirTemporal_ = nullptr;
    csRestirSpatial_ = nullptr;
    restirCB_ = nullptr;
    restirLayout_ = nullptr;
    restirSet_ = nullptr;
    restirPSOTemporal_ = nullptr;
    restirPSOSpatial_ = nullptr;
    reservoirA_ = nullptr;
    reservoirB_ = nullptr;
    restirReady_ = false;
    // M14C1（S14-C）：自适应探针链句柄同批释放（同上口径）。2026-11-14 实锤：
    // 初版漏登 9 句柄 → adaptive 模式退出段错误 139（~Scene 析构晚于
    // vkDestroyDevice → nvoglv64 INVALID_POINTER_READ，dmp 符号化
    // ComputePipeline::{dtor} → vkDestroyPipeline）；probe/restir 模式因
    // 创建守卫句柄为空侥幸不崩——S15 教训「Scene 新增资源必须同步进
    // shutdown 清单」原样复发，本次入台账。
    csAdaptiveMark_ = nullptr;
    csAdaptiveSpawn_ = nullptr;
    // M14C3：fixup 链句柄同批释放（M14C1 shutdown 教训同款纪律）。
    csAdaptiveSkyFixup_ = nullptr;
    adaptiveSkyFixupLayout_ = nullptr;
    adaptiveSkyFixupSet_[0] = nullptr;
    adaptiveSkyFixupSet_[1] = nullptr;
    adaptiveSkyFixupPSO_ = nullptr;
    adaptiveMask_ = nullptr;
    adaptiveMarkLayout_ = nullptr;
    adaptiveSpawnLayout_ = nullptr;
    adaptiveMarkSet_[0] = nullptr;
    adaptiveMarkSet_[1] = nullptr;
    adaptiveSpawnSet_[0] = nullptr;
    adaptiveSpawnSet_[1] = nullptr;
    adaptiveMarkPSO_ = nullptr;
    adaptiveSpawnPSO_ = nullptr;
    filterSpatialSet_[0] = nullptr;
    filterSpatialSet_[1] = nullptr;
    filterSyncSet_[0] = nullptr;   // GIV2b：新 GPU 对象必进 shutdown（漏=VK 退出 139）
    filterSyncSet_[1] = nullptr;
    filterHistoryCur_ = nullptr;
    filterSpatialLogged_ = false;
    // GIV2b：sync set 同批置空（set 句柄随 device 存活期释放纪律）。
    filterSyncSet_[0] = nullptr;
    filterSyncSet_[1] = nullptr;
    filterSyncLogged_ = false;
    temporalHistoryValid_ = false;
    filterLogged_ = false;
    s12Frame_ = 0;                 // S12 Q12-E：抖动序列重开，保证截图基线可复现
    t0Parity_ = 0;
    dotsLayout_ = nullptr;
    dotsSet_[0] = nullptr;
    dotsSet_[1] = nullptr;
    velocityPSO_ = nullptr;
    placePSO_ = nullptr;
    tracePSO_ = nullptr;
    dotsPSO_ = nullptr;
    probeDepth_ = nullptr;
    velocityFb_ = nullptr;
    for (auto& row : probeAtlas_)
        for (auto& t : row) t = nullptr;
    for (auto& t : irradAtlas_) t = nullptr;
    probePrevDelta_ = nullptr;
    // S11 M11.0：世界缓存资源（同 T0 教训——漏登记 = 析构晚于 vkDestroyDevice UAF）。
    csCacheFill_ = nullptr;
    csCacheDecay_ = nullptr;
    csCacheViz_ = nullptr;
    csCacheUpdate_ = nullptr;
    csCacheBlend_ = nullptr;
    csCacheCompact_ = nullptr;
    csCacheSampleDI_ = nullptr;
    csCacheSampleGI_ = nullptr;
    csIrradDump_ = nullptr;
    cacheCB_ = nullptr;
    wcChecksums_ = nullptr;
    wcLife_ = nullptr;
    wcGeoPos_ = nullptr;
    wcGeoNrm_ = nullptr;
    wcRadiance_ = nullptr;
    wcNewRadiance_ = nullptr;
    wcLumDelta_ = nullptr;
    wcActiveList_ = nullptr;
    wcActiveCount_ = nullptr;
    wcCountRB_ = nullptr;          // M-GIV2a 证据 readback（漏 = VK 退出段错误先例）
    wcLumDeltaRB_ = nullptr;
    cacheFillLayout_ = nullptr;
    cacheVizLayout_ = nullptr;
    cacheUpdateLayout_ = nullptr;
    cacheBlendLayout_ = nullptr;
    cacheCompactLayout_ = nullptr;
    cacheSampleDILayout_ = nullptr;
    cacheSampleGILayout_ = nullptr;
    irradDumpLayout_ = nullptr;
    cacheFillSet_ = nullptr;
    cacheVizSet_ = nullptr;
    cacheUpdateSet_ = nullptr;
    cacheBlendSet_ = nullptr;
    cacheCompactSet_ = nullptr;
    cacheSampleDISet_ = nullptr;
    cacheSampleGISet_ = nullptr;
    irradDumpSet_ = nullptr;
    giDumpSet_ = nullptr;                 // S12 验收 set（随 gatherLinear_/hdr 重建）
    giDumpSrc_ = nullptr;
    giDumpHdr_ = nullptr;
    cacheFillSetDepth_ = nullptr;
    cacheVizSetHdr_ = nullptr;
    irradDumpSetHdr_ = nullptr;
    cacheFillPSO_ = nullptr;
    cacheDecayPSO_ = nullptr;
    cacheVizPSO_ = nullptr;
    cacheUpdatePSO_ = nullptr;
    cacheBlendPSO_ = nullptr;
    cacheCompactPSO_ = nullptr;
    cacheSampleDIPSO_ = nullptr;
    cacheSampleGIPSO_ = nullptr;
    irradDumpPSO_ = nullptr;
    cacheFrame_ = 0;
    cacheFirstClear_ = true;
    cacheLogged_ = false;
    cacheVizLogged_ = false;
    // M8.0：BLAS 资源（AS 句柄与 build-input 缓冲，device 存活期释放）。
    // M-PT0：粒子资源随场景一并释放（模拟状态归零）。
    particles_.shutdown();
    blasReady_ = false;
    blasTriangleCount_ = 0;
    blasBuildMs_ = 0.0f;
    blasTimer_.shutdown();
    blas_ = nullptr;
    blasVB_ = nullptr;
    blasIB_ = nullptr;
    // M13.0：per-cluster BLAS 资源（句柄 RefCountPtr 随 clear 释放，slab 缓冲同）。
    clusterBlasReady_ = false;
    clusterBlasTriangleCount_ = 0;
    clusterBlasBuildMs_ = 0.0f;
    clusterBlasInputBytes_ = 0;
    clusterBlasEstBytes_ = 0;
    clusterBlasTimer_.shutdown();
    clusterBlas_.clear();
    clusterBlasVB_ = nullptr;
    clusterBlasIB_ = nullptr;
    // M-SC7：ECS 场景资源子集释放（清单单源在 shutdownEcsScene，initScene
    // 可重入与 shutdown 共用同一份——见该方法注释）。M-E1b.0/E1b.4/P9 V2
    // 中性纹理与阴影组已收编其内（merge 冲突解）；master 侧 S15 VSM/HZB/分配器
    // 组不在其内，就地保留。
    shutdownEcsScene();
    // M-RT0：后视镜 RT/present 资源（device 存活期释放，S15 UAF 纪律）。
    shutdownMirror();
    // M-GAME2：固定机位画中画 RT/present 资源（同款纪律）。
    shutdownPip();
    // M15.0：VSM 资源随场景一并清空。
    vsmPagePool_ = nullptr;
    vsmPageTable_ = nullptr;
    vsmFb_ = nullptr;
    vsmConstants_ = nullptr;
    vsmSampleConstants_ = nullptr;
    vsmMarkConstants_ = nullptr;
    vsmMarkBits_ = nullptr;
    for (auto& rb : vsmReadback_) rb = nullptr;
    pipelineVsm_ = nullptr;
    pipelineVsmClear_ = nullptr;
    vsmMarkPSO_ = nullptr;
    vsmMarkLayout_ = nullptr;
    vsmMarkSet_ = nullptr;
    vsmMarkW_ = 0;
    vsmMarkH_ = 0;
    vsmDepthLayout_ = nullptr;
    vsmDepthSet_ = nullptr;
    // M15.2：剔除/HZB 资源必须随 shutdown 释放——Scene 按值成员析构时 device
    // 已死，漏放的 BindingSet 拖到 ~Scene 释放 = destroyDescriptorPool UAF
    //（VK 0xC0000005 根因，2026-11-14 dump 实锤；DX12 析构序不同而侥幸不崩）。
    vsmHzbSet_ = nullptr;
    vsmCullSet_ = nullptr;
    vsmHzbLayout_ = nullptr;
    vsmCullLayout_ = nullptr;
    vsmHzbPSO_ = nullptr;
    vsmCullCountPSO_ = nullptr;
    vsmCullScanPSO_ = nullptr;
    vsmCullFillPSO_ = nullptr;
    vsmHzbBuf_ = nullptr;
    vsmCullBufs_ = nullptr;
    vsmCullArgs_ = nullptr;
    vsmClusterSpheres_ = nullptr;
    vsmDirtyList_ = nullptr;
    vsmCullConstants_ = nullptr;
    vsmCullLogged_ = false;
    // M15.1：CPU 分配器状态一并清空（跨帧缓存不可跨 shutdown 存活）。
    vsmPageCache_.clear();
    vsmFreePages_.clear();
    for (auto& d : vsmDirtyPages_) d.clear();
    vsmSubmitted_ = 0;
    vsmFrame_ = 0;
    vsmEvictions_ = 0;
    vsmLightInit_ = false;
    vsmReady_ = false;
    vsmLogged_ = false;
    pipelineBack_ = nullptr;
    pipelineNone_ = nullptr;
    pipelineWireBack_ = nullptr;
    pipelineWireNone_ = nullptr;
    // toon 穿插项：描边壳对象同清单释放（S15 UAF 纪律：漏置空会拖到 Scene
    // 析构（晚于 vkDestroyDevice）→ Vulkan 退出段错误 139；13561 注释同机理）。
    pipelineOutline_ = nullptr;
    outlineBindingSet_ = nullptr;
    outlineBindingLayout_ = nullptr;
    vsOutline_ = nullptr;
    psOutline_ = nullptr;
    pipelineCullBack_ = nullptr;
    pipelineCullNone_ = nullptr;
    pipelineCullWireBack_ = nullptr;
    pipelineCullWireNone_ = nullptr;
    cullBindingSet_ = nullptr;
    cullBindingLayout_ = nullptr;
    cullComputeSet_ = nullptr;
    cullComputeLayout_ = nullptr;
    cullComputePSO_ = nullptr;
    csCull_ = nullptr;
    // M5.1：DAG 遍历资源。
    dag_ = false;
    dagRootCount_ = 0;
    dagLevelCount_ = 0;
    dagConstants_ = nullptr;
    dagClusterErrors_ = nullptr;
    dagGroups_ = nullptr;
    dagMembers_ = nullptr;
    dagGenGroup_ = nullptr;
    dagClusterLevel_ = nullptr;
    dagGroupExpanded_ = nullptr;
    csDag_ = nullptr;
    dagComputePSO_ = nullptr;
    dagComputeLayout_ = nullptr;
    dagComputeSet_ = nullptr;
    dagHizSet_ = nullptr;      // M6.1：hiz 态遍历绑定集
    hizDummyTex_ = nullptr;    // M6.1：t8 占位纹理
    hizReady_ = false;         // M6.1：金字塔就绪标志
    visibleList_ = nullptr;
    clusterSpheres_ = nullptr;
    for (auto& rb : cullReadback_) rb = nullptr;
    // M13.1：可见簇列表回读环形 + CPU 消费态。
    for (auto& rb : vlReadback_) rb = nullptr;
    vlListBytes_ = 0;
    clusterVlIds_.clear();
    clusterVlFrame_ = -1;
    clusterTlasInstances_.clear();
    clusterTlasReadbackLogged_ = false;
    triCounter_ = nullptr;   // M5.2：GPU 原子三角计数器
    // M6.0：Hi-Z 金字塔资源。
    hiz_ = false;
    hizFailed_ = false;
    hizDevice_ = nullptr;
    hizMipCount_ = 0;
    hizW_ = 0;
    hizH_ = 0;
    vsHizDepth_ = nullptr;
    psHizDepth_ = nullptr;
    vsHizViz_ = nullptr;
    psHizViz_ = nullptr;
    csHizDown_ = nullptr;
    csHizTop_ = nullptr;
    hizConstants_ = nullptr;
    hizTop_ = nullptr;
    hizPyramid_ = nullptr;
    hizDepth_ = nullptr;
    prepassFramebuffer_ = nullptr;
    prepassPSO_ = nullptr;
    vizPSO_ = nullptr;
    hizPrepassLayout_ = nullptr;
    hizPrepassSet_ = nullptr;
    vizLayout_ = nullptr;
    vizSet_ = nullptr;
    chainLayout_ = nullptr;
    chainSets_.clear();
    chainPSO_ = nullptr;
    topLayout_ = nullptr;
    topSet_ = nullptr;
    topPSO_ = nullptr;
    hizTopFar_ = -1.0f;
    hizOccluded_ = -1;
    cullSubmitted_ = 0;
    cullPolledSlot_ = -1;
    cullVisibleCount_ = -1;
    visibleTriangles_ = -1;
    cullTimer_.shutdown();   // M4.2：device 仍存活时释放 cull 计时 query
    passTimers_.shutdown();  // M-PERF1：device 仍存活时释放 per-pass 计时 query
    dbgLines_.shutdown();    // M-P3：释放调试线框管线 / 缓冲
    clusterCount_ = 0;
    frustumCull_ = false;
    vertexPool_ = nullptr;
    localIndices_ = nullptr;
    clusterMeta_ = nullptr;
    indirectArgs_ = nullptr;
    identityIndex_ = nullptr;
    vsCull_ = nullptr;
    psCull_ = nullptr;
    cull_ = false;
    bindingSet_ = nullptr;
    bindingLayout_ = nullptr;
    inputLayout_ = nullptr;
    sampler_ = nullptr;
    texture_ = nullptr;
    // M7.0：vis buffer 资源必须在 device 存活期间释放（同上）。
    visbuf_ = false;
    visbufDevice_ = nullptr;
    visbufFailed_ = false;
    visW_ = visH_ = 0;
    visRasterPSO_ = nullptr;
    visVizPSO_ = nullptr;
    // M-MS0：mesh 光栅分支句柄（Scene 新增 GPU 资源必须同步 shutdown 清单——
    // 漏项 = VK 退出 139 既有实锤）。
    meshVisPipeline_ = nullptr;
    msVisRaster_ = nullptr;
    psVisRasterMs_ = nullptr;
    visMeshFailed_ = false;
    visMeshLogged_ = false;
    meshVisW_ = meshVisH_ = 0;
    visRasterSet_ = nullptr;
    visVizSet_ = nullptr;
    visRasterLayout_ = nullptr;
    visVizLayout_ = nullptr;
    visBuffer_ = nullptr;
    visConstants_ = nullptr;
    waterConstants_ = nullptr;   // M-WAT1（Scene 新增 GPU 资源必须同步 shutdown 清单）
    vsVisRaster_ = nullptr;
    psVisRaster_ = nullptr;
    vsVisViz_ = nullptr;
    psVisViz_ = nullptr;
    maxTriPerCluster_ = 0;
    // pbr-direct：新资源句柄同样要在 device 存活期间释放。
    mrTexture_ = nullptr;
    lightConstants_ = nullptr;
    // M7.1：材质反解资源同上——漏掉会让 PSO 活到 device 析构之后，
    // RootSignature 释放时摸 device 内部已释放的缓存（ASan 实锤 UAF）。
    vsMatResolve_ = nullptr;
    psMatResolve_ = nullptr;
    matResolveConstants_ = nullptr;
    matResolveLayout_ = nullptr;
    rasterFogCB_ = nullptr;   // M-WEA2：shutdown 清单同步（铁律）
    matResolveSet_ = nullptr;
    matResolvePSO_ = nullptr;
    // M7.2：多材质资源（句柄活到 device 析构之后 = use-after-free，M7.1 教训）。
    for (auto& t : matBaseColor_) t = nullptr;
    for (auto& t : matMR_) t = nullptr;
    materialTable_ = nullptr;
    // M-WAT0（water 轨）：SSR 资源 shutdown 清单同步（铁律：Scene 新增 GPU
    // 资源必须进 shutdown——S15 UAF 教训，~Scene 时 device 已死）。
    ssrDistPyramid_ = nullptr;
    ssrSceneMip_ = nullptr;
    ssrColor_ = nullptr;
    // M-WAT2：折射背景 copy + composite 资源同步进 shutdown 清单（S15 UAF 教训：
    // Scene 新增 GPU 资源必须在此释放——~Scene 时 VK device 已死）。
    waterBg_ = nullptr;
    waterCompositeSet_ = nullptr;
    waterCopySet_ = nullptr;
    waterCompositeSetBg_ = nullptr;
    waterCopySetHdr_ = nullptr;
    ssrDownSets_.clear();
    ssrMipSets_.clear();
    csSsrDepth_ = nullptr;
    csSsrDown_ = nullptr;
    csSsrMip_ = nullptr;
    csSsr_ = nullptr;
    csSsrCompose_ = nullptr;
    csWaterCopy_ = nullptr;          // M-WAT2 shutdown 清单
    csWaterComposite_ = nullptr;
    ssrDepthLayout_ = nullptr;
    ssrDownLayout_ = nullptr;
    ssrMipLayout_ = nullptr;
    ssrComposeLayout_ = nullptr;
    ssrLayout_ = nullptr;
    waterCopyLayout_ = nullptr;      // M-WAT2 shutdown 清单
    waterCompositeLayout_ = nullptr;
    ssrDepthPSO_ = nullptr;
    ssrDownPSO_ = nullptr;
    ssrMipPSO_ = nullptr;
    ssrPSO_ = nullptr;
    ssrComposePSO_ = nullptr;
    waterCopyPSO_ = nullptr;         // M-WAT2 shutdown 清单
    waterCompositePSO_ = nullptr;
    ssrDepthSet_ = nullptr;
    ssrSet_ = nullptr;
    ssrComposeSet_ = nullptr;
    ssrComposeSetHdr_ = nullptr;
    ssrDepthCB_ = nullptr;
    ssrDownCB_ = nullptr;
    ssrConstantsCB_ = nullptr;
    ssrComposeCB_ = nullptr;
    ssrW_ = 0;
    ssrH_ = 0;
    ssrPyrMips_ = 0;
    ssrFailed_ = false;
    ssrLogged_ = false;
    // M-ASG2：GTAO 资源 shutdown 清单同步（铁律：Scene 新增 GPU 资源必须进
    // shutdown——S15 UAF 教训，~Scene 时 device 已死）。
    gtaoNormal_ = nullptr;
    gtaoDepth_ = nullptr;
    gtaoAoA_ = nullptr;
    gtaoAoB_ = nullptr;
    gtaoFb_ = nullptr;
    gtaoFbHdr_ = nullptr;
    psMatResolveGtao_ = nullptr;
    matResolveGtaoPSO_ = nullptr;
    csGtao_ = nullptr;
    csGtaoDenoise_ = nullptr;
    csGtaoCompose_ = nullptr;
    gtaoLayout_ = nullptr;
    gtaoDenoiseLayout_ = nullptr;
    gtaoComposeLayout_ = nullptr;
    gtaoPSO_ = nullptr;
    gtaoDenoisePSO_ = nullptr;
    gtaoComposePSO_ = nullptr;
    gtaoSet_ = nullptr;
    gtaoDenoiseSet_ = nullptr;
    gtaoComposeSet_ = nullptr;
    gtaoCB_ = nullptr;
    gtaoW_ = 0;    gtaoH_ = 0;
    gtaoFailed_ = false;
    // M-GIV0：froxel 资源 shutdown 清单同步（铁律：Scene 新增 GPU 资源必须进
    // shutdown——漏项 = VK 退出 139 既有实锤）。
    froxeFill_ = nullptr;
    froxeInt_ = nullptr;
    froxeDepth_ = nullptr;
    csFroxeFill_ = nullptr;
    csFroxeInt_ = nullptr;
    csFroxeResolve_ = nullptr;
    csFroxeFillShadow_ = nullptr;       // M-GIV1（漏项 = VK 退出 0xC0000005，本轮实锤）
    froxeFillLayout_ = nullptr;
    froxeIntLayout_ = nullptr;
    froxeResolveLayout_ = nullptr;
    froxeFillShadowLayout_ = nullptr;   // M-GIV1
    froxeFillPSO_ = nullptr;
    froxeIntPSO_ = nullptr;
    froxeResolvePSO_ = nullptr;
    froxeFillShadowPSO_ = nullptr;      // M-GIV1
    froxeFillSet_ = nullptr;
    froxeIntSet_ = nullptr;
    froxeResolveSet_ = nullptr;
    froxeFillShadowSet_ = nullptr;      // M-GIV1
    froxeCB_ = nullptr;
    froxeGW_ = froxeGH_ = 0;    // GD=64 恒定不归零（判定 1，构造缺省保留）
    froxeW_ = froxeH_ = 0;
    froxeFailed_ = false;
    for (auto& b : modelBatches_) {
        b.set = nullptr;
        b.lightConstants = nullptr;
        // M-IBL0：批次 SRV 句柄同样要清（漏 = 纹理活到 device 析构后 → VK 退出 139，
        // M-TOON/M7.2 同款教训；2026-11-28 bindfix 探针实锤）。
        b.srvBc = nullptr;
        b.srvMr = nullptr;
        b.srvNormal = nullptr;
        b.srvCc = nullptr;
        b.srvOccl = nullptr;
        b.srvEmissive = nullptr;
    }
    constants_ = nullptr;
    indexBuffer_ = nullptr;
    vertexBuffer_ = nullptr;
    ps_ = nullptr;
    vs_ = nullptr;
    indexCount_ = 0;
}

} // namespace nl::renderer::detail
