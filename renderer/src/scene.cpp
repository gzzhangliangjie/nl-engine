#include "scene.hpp"
#include "backend.hpp"       // readFileBytes（两后端共用的字节码读取）

#include "scene_internal.hpp"  // M-RF0：跨 TU 共用 helper（shadowTransform 族/packRectLightCB）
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

// ---- M8.0（S8.0）：BLAS 预建（S8-PLAN；NVRHI 签名见该文件预研 §1 速查表）----

// M-GIV2a 验收证据：copy 提交两帧后一次性 map（pollTlasProbe 同窗口纪律）。
//   activeCount > 0 = compact 原子追加真跑（GPU 执行实锤）；
//   lumDeltaMax > 0 = 自适应 blend 分支真写（首帧 blend old=0/amt=1 →
//   delta = lum(new) > 0，1/8 lerp 递推非零）。
// 任一为零 = deviceError（进 regression deviceErrors 断账）。像素阶梯在收敛
// 稳态下原理性不分辨新旧链（四件套是收敛动力学优化，固定点不变）→ 执行
// 证据走回读，语义正确性走 gi-tools CPU selftest。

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


// T0：backend 把 scene 深度（depth_，D32 keepInitialState）注入 Scene——离屏 HDR
// framebuffer 的 depth attachment 直接复用它。场景深度留在 overlay 深度测试的
// 原位（pre-T0 语义），后端 resize 重建 depth_ 后必须重新调用（本函数置空
// hdrSceneFb_，下一帧 ensureRtTargets 按新深度整组重建）。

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


// M9.0：compute 8x8 dispatch → RGBA32_FLOAT UAV → 共用的 psRtPresent 全屏呈现。
// 与 draw() 的 visbuf 三段式同列表顺序：clear vis → raster → 本函数（读 vis SRV、
// 写 rtTarget_ UAV）→ present（读 rtTarget_ SRV），barrier 由 NVRHI 状态跟踪插入。

// M9.2（S9）：--mode reference —— 离线参考模式（渐进式多帧累积直光真值图）。
// 与 initShadow 完全对称的独立初始化（不复用 initShadow 内部，守 M9.1 逐字节基线）：
// 几何/材质走 initVisbuf(pulling)；呈现骨架走 initRtPresent（vs/ps + rtPresentLayout_）；
// 多建 csReference compute 管线 + refConstants_（b4 累积参数）+ refPresent（÷samplesDone
// 再 gamma）。不新建任何独立 GBuffer 资源（Q4 方案 A）。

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
