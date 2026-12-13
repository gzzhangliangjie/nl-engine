// ============================================================================
// scene_material.cpp — M-RF0 欠账补（2026-12-04）：从 scene.cpp 按子系统拆出。
// 内容 = 模型材质域——toon ramp LUT、model 绑定集重建、逐 prim 材质创建/上传、
// 每帧 b1 LightConstants 写入（ensureToonRampTexture / rebuildModelBindingSets /
// initModelMaterials / writeModelLightConstants）。
// 纯机械搬移，零行为变化；类不拆（成员声明仍在 scene.hpp）。
#include "scene.hpp"
#include "backend.hpp"        // readFileBytes（两后端共用的字节码读取）
#include "scene_internal.hpp" // M-RF0：跨 TU 共用 helper（buildMipChainRGBA8/mipChainCount）
#include "nl/math/math.hpp"   // lround / normalize / dot（材质编码与 CB 写入）

#include "nl/core/log.hpp"
#include "nl/core/paths.hpp"
#include "nl/core/mesh_io.hpp"
#include "nl/core/meshlet_io.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace nl::renderer::detail {

namespace {

// SLOT-1（2026-12-11 用户要求）：模型贴图按内容去重 + bindless 槽位按纹理去重。
// 64-bit FNV-1a 内容寻址——同 image 只建一张纹理、只占一个描述符槽。
std::uint64_t texHashBytes(std::uint64_t h, const void* data, std::size_t n) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

// key = 尺寸 + mip 数 + sRGB 滤波语义 + level0 字节（mip 链由同源数据确定性生成）。
std::uint64_t texContentKey(std::uint32_t w, std::uint32_t h, std::uint32_t mips,
                            bool srgbFilter, const std::uint8_t* px, std::size_t bytes) {
    std::uint64_t k = 1469598103934665603ull;
    k = texHashBytes(k, &w, sizeof w);
    k = texHashBytes(k, &h, sizeof h);
    k = texHashBytes(k, &mips, sizeof mips);
    const std::uint8_t srgb = srgbFilter ? 1u : 0u;
    k = texHashBytes(k, &srgb, 1);
    return texHashBytes(k, px, bytes);
}

// 与上传段 baseColor 烘焙逐字同源（同输入必同 key）。
std::uint8_t encSrgb8(float f) {
    const float s = std::min(1.0f, std::max(0.0f, f));
    const float e = (s <= 0.0031308f) ? 12.92f * s
                                     : 1.055f * std::pow(s, 1.0f / 2.4f) - 0.055f;
    return static_cast<std::uint8_t>(std::lround(e * 255.0f));
}
std::uint8_t encLin8(float f) {
    return static_cast<std::uint8_t>(
        std::lround(std::min(1.0f, std::max(0.0f, f)) * 255.0f));
}

} // namespace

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
          .addItem(nvrhi::BindingSetItem::Texture_SRV(14, b.srvSpec))      // M-EXT0
          .addItem(nvrhi::BindingSetItem::Texture_SRV(15, b.srvSpecColor))
          // M-RF5 第三刀：t16 材质 SSBO（重建 set 时绑同一句柄）
          .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(16, modelMaterialTable_))
          .addItem(nvrhi::BindingSetItem::Sampler(0, sampler_))
          .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, constants_))
          .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, b.lightConstants));
        nvrhi::BindingSetHandle ns = device->createBindingSet(sd, bindingLayout_);
        if (ns) b.set = ns;
    }
    bindingSet_ = modelBatches_[0].set;   // 930 惯例：fields 指向 prim 0
}

// ============================================================================
// M-RF5 第三刀（2026-12-04）：bindless 材质表基建（CPU 侧）
// ----------------------------------------------------------------------------
// 与 shader 侧 model.slang::ModelMaterial（192B）同构。逐 prim 参数 + 8 张
// 贴图句柄存进 StructuredBuffer<ModelMaterial> SSBO（常规 t16 槽）；8 张贴图
// 本身写进 MutableSrvUavCbv descriptor table，shader 句柄 = 表首 + 表内 slot。
// 未来加新扩展只动 struct 字段 + 本文件 extract + shader 消费点，b1/短声明/
// binding layout/shutdown 永久冻结（方案 A 全做的核心收益）。
// ============================================================================
bool Scene::ensureModelBindless(nvrhi::IDevice* device, std::string& outError) {
    if (modelBindlessLayout_ && modelBindlessTable_) return true;
    nvrhi::BindlessLayoutDesc bld;
    bld.setVisibility(nvrhi::ShaderType::Pixel)
       .setLayoutType(nvrhi::BindlessLayoutDesc::LayoutType::MutableSrvUavCbv)
       .setMaxCapacity(kModelBindlessSlots);
    // MutableSrvUavCbv 硬规则（nvrhi.h:2132-2171 + validation-device.cpp）：
    // 必须无 registerSpaces；slangc ResourceDescriptorHeap 产物自动落
    // set1/binding2（CMake 编译链无需额外参数，PS 探针实锤）。
    modelBindlessLayout_ = device->createBindlessLayout(bld);
    if (!modelBindlessLayout_) {
        outError = "createBindlessLayout failed for model materials";
        return false;
    }
    modelBindlessTable_ = device->createDescriptorTable(modelBindlessLayout_);
    if (!modelBindlessTable_) {
        outError = "createDescriptorTable failed for model materials";
        return false;
    }
    // 新建表容量为 0，必须显式扩容后 writeDescriptorTable 才能写 slot
    //（二轮实证：不扩容 → "writeDescriptorTable failed for model prim 0"）。
    device->resizeDescriptorTable(modelBindlessTable_, kModelBindlessSlots);
    modelBindlessBase_ = modelBindlessTable_->getFirstDescriptorIndexInHeap();
    return true;
}

bool Scene::beginModelMaterialTable(nvrhi::IDevice* device, size_t primCount,
                                    std::string& outError) {
    if (!ensureModelBindless(device, outError)) return false;
    if (modelMaterialTable_) {
        // 重入（同 Scene 换模型重 init）：尺寸同则复用，异则重建。
        const size_t need = primCount * sizeof(ModelMaterial);
        if (modelMaterialTable_->getDesc().byteSize == need) return true;
        modelMaterialTable_ = nullptr;
    }
    // 先建空 SSBO 占住槽位（binding set 引用非空句柄），内容循环后 fill。
    nvrhi::BufferDesc bd;
    bd.byteSize = primCount * sizeof(ModelMaterial);
    bd.structStride = sizeof(ModelMaterial);
    bd.initialState = nvrhi::ResourceStates::ShaderResource;
    bd.keepInitialState = true;
    bd.debugName = "ModelMaterialTable";
    modelMaterialTable_ = device->createBuffer(bd);
    if (!modelMaterialTable_) {
        outError = "createBuffer failed for model material table";
        return false;
    }
    return true;
}

bool Scene::buildModelMaterialTable(
    nvrhi::IDevice* device,
    const std::vector<nl::core::PrimitiveMesh>& meshes,
    const std::vector<nvrhi::TextureHandle>& baseColor,
    const std::vector<nvrhi::TextureHandle>& mr,
    const std::vector<nvrhi::TextureHandle>& normal,
    const std::vector<nvrhi::TextureHandle>& occl,
    const std::vector<nvrhi::TextureHandle>& emissive,
    const std::vector<nvrhi::TextureHandle>& cc,
    const std::vector<nvrhi::TextureHandle>& spec,
    const std::vector<nvrhi::TextureHandle>& specColor,
    const std::vector<nvrhi::TextureHandle>& aniso,
    const std::vector<nvrhi::TextureHandle>& thickness,
    const std::vector<nvrhi::TextureHandle>& irid,
    const std::vector<nvrhi::TextureHandle>& iridThick,
    const std::vector<nvrhi::TextureHandle>& ccNormal,
    std::string& outError) {
    if (!ensureModelBindless(device, outError)) return false;
    const size_t n = meshes.size();
    if (baseColor.size() != n || mr.size() != n || normal.size() != n ||
        occl.size() != n || emissive.size() != n || cc.size() != n ||
        spec.size() != n || specColor.size() != n ||
        aniso.size() != n || thickness.size() != n ||
        irid.size() != n || iridThick.size() != n || ccNormal.size() != n) {
        outError = "model material texture arrays size mismatch";
        return false;
    }
    // 扩展性（2026-12-11 用户要求）：每 prim 仍有 13 个「逻辑字段」，但描述符槽
    // **按纹理去重分配**——同一张图（含所有 prim 共享的 1×1 dummy）全局只占一格。
    // per-prim 边际成本 = 该 prim 新增的唯一贴图数；无贴图的扩展字段边际成本 0，
    // 故 prim 上限不再按 1024/(13+n) 线性塌缩（n 指每 prim 字段数）。
    const std::uint32_t kTexPerPrim = 13u;
    if (n > kModelBindlessSlots) {
        outError = "model bindless slots overflow (prims=" + std::to_string(n) + ")";
        return false;
    }
    std::size_t slotCount = 0;
    std::unordered_map<const void*, std::uint32_t> slotByTex;
    slotByTex.reserve(n * 4 + 8);
    std::vector<ModelMaterial> table(n);
    for (size_t pi = 0; pi < n; ++pi) {
        const nl::core::PrimitiveMesh& prim = meshes[pi];
        ModelMaterial& m = table[pi];
        // 逐 prim 参数：与 batch.extract 同口径（白模/MR factor 烘贴图 → 因子恒等）。
        static const float kIdentity[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        const float* bcFactor = prim.hasBaseColor ? prim.baseColorFactor : kIdentity;
        std::memcpy(m.baseColorFactor, bcFactor, sizeof(m.baseColorFactor));
        m.mrFactor[0] = prim.hasMR ? prim.metallicFactor : 1.0f;
        m.mrFactor[1] = prim.hasMR ? prim.roughnessFactor : 1.0f;
        m.mrFactor[2] = 0.0f;  // 未用
        m.mrFactor[3] = prim.transmissionFactor;
        m.ccP[0] = prim.clearcoatFactor;
        m.ccP[1] = prim.ccRoughnessFactor;
        m.ccP[2] = prim.hasNormalTex ? prim.normalScale : 0.0f;
        m.ccP[3] = prim.normalUVScale;
        std::memcpy(m.sheenP, prim.sheenColorFactor, 3 * sizeof(float));
        m.sheenP[3] = prim.sheenRoughnessFactor;
        std::memcpy(m.emissiveP, prim.emissiveFactor, 3 * sizeof(float));
        m.emissiveP[3] = prim.occlStrength;
        std::memcpy(m.specularP, prim.specularColorFactor, 3 * sizeof(float));
        m.specularP[3] = prim.specularFactor;
        m.envP[0] = 0.0f; m.envP[1] = 0.0f;  // x/y 全局仍读 b1
        m.envP[2] = prim.baseColorUVScale;
        m.envP[3] = prim.hasCcTex ? 1.0f : 0.0f;
        m.toonP2[0] = 0.0f; m.toonP2[1] = 0.0f; m.toonP2[2] = 0.0f;
        m.toonP2[3] = 0.0f;  // primShadingMode：init 路径恒 0；M-ASG1 覆盖由 b1 旁路
        std::memset(&m.gbbFactor, 0, sizeof(m.gbbFactor));
        // M-EXT1：原 reserved 尾部扩槽启用 + 新增 attenP。
        m.anisoP[0] = prim.anisotropyStrength;
        m.anisoP[1] = prim.anisotropyRotation;
        m.anisoP[2] = prim.thicknessFactor;
        m.anisoP[3] = prim.attenuationDistance;
        std::memcpy(m.attenP, prim.attenuationColor, 3 * sizeof(float));
        m.attenP[3] = prim.emissiveStrength;
        // M-EXT1 #9：iridescence 因子族 + KHR_materials_ior（#7）。
        m.iridP[0] = prim.iridescenceFactor;
        m.iridP[1] = prim.iridescenceIor;
        m.iridP[2] = prim.iridescenceThicknessMin;
        m.iridP[3] = prim.iridescenceThicknessMax;
        m.iorP[0] = prim.materialIor;
        m.iorP[1] = prim.hasCcNormalTex ? prim.ccNormalScale : 0.0f;   // A6
        m.iorP[2] = prim.hasCcNormalTex ? 1.0f : 0.0f;                 // A6
        m.iorP[3] = 0.0f;
        // A21：节点烘焙缩放（官方 modelScale 口径，缺省恒等）。
        m.volP[0] = prim.volumeModelScale[0];
        m.volP[1] = prim.volumeModelScale[1];
        m.volP[2] = prim.volumeModelScale[2];
        m.volP[3] = 0.0f;
        // #11：各贴图 texCoord → UV 集位标志（原 pad[0]，288B 布局不变）。
        m.texCoordBits = prim.texCoordBits;
        // 13 个逻辑贴图字段：按纹理指针分配共享槽（同图只写一次 descriptor）。
        const nvrhi::TextureHandle tex13[13] = {
            baseColor[pi], mr[pi], normal[pi], occl[pi],
            emissive[pi], cc[pi], spec[pi], specColor[pi],
            aniso[pi], thickness[pi], irid[pi], iridThick[pi], ccNormal[pi]
        };
        std::uint32_t* h13[13] = {
            &m.texBaseColor, &m.texMR, &m.texNormal, &m.texOccl,
            &m.texEmissive, &m.texCc, &m.texSpec, &m.texSpecColor,
            &m.texAniso, &m.texThickness, &m.texIrid, &m.texIridThick,
            &m.texCcNormal
        };
        for (std::uint32_t t = 0; t < 13u; ++t) {
            if (!tex13[t]) {
                outError = "null model texture at prim " + std::to_string(pi) +
                           " field " + std::to_string(t);
                return false;
            }
            const void* key = tex13[t].Get();
            auto it = slotByTex.find(key);
            std::uint32_t slot;
            if (it != slotByTex.end()) {
                slot = it->second;
            } else {
                if (slotCount >= kModelBindlessSlots) {
                    outError = "model bindless slots overflow (unique=" +
                               std::to_string(slotCount) + ")";
                    return false;
                }
                slot = static_cast<std::uint32_t>(slotCount);
                if (!device->writeDescriptorTable(modelBindlessTable_,
                        nvrhi::BindingSetItem::Texture_SRV(slot, tex13[t]))) {
                    outError = "writeDescriptorTable failed for model prim " +
                               std::to_string(pi);
                    return false;
                }
                slotByTex.emplace(key, slot);
                ++slotCount;
            }
            *h13[t] = modelBindlessBase_ + slot;
        }
    }
    nl::core::log::infoCh("renderer", "model material: prims=", n,
        " fields=", n * kTexPerPrim, " -> bindless slots=", slotCount,
        " (cap ", kModelBindlessSlots, ")");
    // SSBO：StructuredBuffer<ModelMaterial>（常规 t16，非 heap）。
    // beginModelMaterialTable 已建（initModelMaterials 时序闸）则只填内容；
    // initSkin 单条目直调时才在此新建。
    if (!modelMaterialTable_) {
        if (!beginModelMaterialTable(device, n, outError)) return false;
    }
    nvrhi::CommandListHandle up = device->createCommandList();
    up->open();
    up->writeBuffer(modelMaterialTable_, table.data(), table.size() * sizeof(ModelMaterial));
    up->close();
    device->executeCommandList(up);
    return true;
}

// M-RF0 欠账补（2026-12-04）：模型材质域从 init() 提成成员函数，纯机械搬移。
// 逐 prim 建纹/绑定集/批次 + VB/IB/贴图上传，输入全来自 init 局部变量。
bool Scene::initModelMaterials(nvrhi::IDevice* device, const char* modelFile,
                               const nl::core::SceneMeshData& meshData,
                               const std::vector<SceneVertex>& vertices,
                               const std::vector<std::uint32_t>& indices,
                               const std::vector<PrimSpan>& primSpans,
                               const nl::core::PrimitiveMesh& prim0,
                               std::string& outError) {
    nvrhi::TextureHandle prim0BaseColor, prim0MR;
    std::vector<nvrhi::TextureHandle> bcHandles, mrHandles, normalHandles, ccHandles;
    std::vector<nvrhi::TextureHandle> ccNormalHandles;   // A6
    std::vector<nvrhi::TextureHandle> specHandles, specColorHandles;  // M-EXT0
    std::vector<nvrhi::TextureHandle> occlHandles, emissiveHandles;  // P0-4
    std::vector<nvrhi::TextureHandle> anisoHandles, thicknessHandles;  // M-EXT1
    std::vector<nvrhi::TextureHandle> iridHandles, iridThickHandles;   // M-EXT1 #9
    // M-RF5 第三刀时序闸：per-prim binding set 引用 t16 SSBO，建集前必须非空
    //（DX12 拒 null buffer binding 即死；VK 静默放行 → shader 读零 → 像素漂移）。
    // 先建空表占槽，贴图句柄收齐后 buildModelMaterialTable 只填内容。
    if (!beginModelMaterialTable(device, meshData.meshes.size(), outError))
        return false;
    // M-EXT1：KHR_lights_punctual 资产方向灯（官方 usePunctual 缺省 true 的口径）。
    modelPunctualLight_ = meshData.hasPunctualLight;
    modelPunctualDirW_[0] = meshData.punctualDirW[0];
    modelPunctualDirW_[1] = meshData.punctualDirW[1];
    modelPunctualDirW_[2] = meshData.punctualDirW[2];
    modelPunctualColor_[0] = meshData.punctualColor[0];
    modelPunctualColor_[1] = meshData.punctualColor[1];
    modelPunctualColor_[2] = meshData.punctualColor[2];
    modelPunctualIntensity_ = meshData.punctualIntensity;
    // 扩展性（2026-12-11）：每 prim 每槽不再各建一张纹理——按内容寻址共享。
    // 未用槽在全部 prim 之间共用同一张全局 1×1；同 image（含跨 prim 重复解码）
    // 只建一次。槽位侧在 buildModelMaterialTable 同样按纹理指针去重，故新增扩展的
    // per-prim 槽位边际成本 = 0（无贴图 → 共享 dummy），prim 上限不再按
    // 1024/(13+n) 塌缩。
    std::unordered_map<std::uint64_t, nvrhi::TextureHandle> texByContent;
    texByContent.reserve(meshData.meshes.size() * 4 + 8);
    std::uint32_t texObjectsCreated = 0;
    const auto acquireTex = [&](const nvrhi::TextureDesc& desc, std::uint64_t key)
            -> nvrhi::TextureHandle {
        auto it = texByContent.find(key);
        if (it != texByContent.end()) return it->second;
        nvrhi::TextureHandle h = device->createTexture(desc);
        if (h) { texByContent.emplace(key, h); ++texObjectsCreated; }
        return h;
    };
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
            std::uint8_t bcPx[4] = {255u, 255u, 255u, 255u};
            const std::uint8_t* bcSrc = prim.hasBaseColor ? prim.baseColorRGBA.data() : bcPx;
            if (!prim.hasBaseColor) {
                bcPx[0] = encSrgb8(prim.baseColorFactor[0]);
                bcPx[1] = encSrgb8(prim.baseColorFactor[1]);
                bcPx[2] = encSrgb8(prim.baseColorFactor[2]);
                bcPx[3] = encLin8(prim.baseColorFactor[3]);
            }
            const std::size_t bcBytes = prim.hasBaseColor
                ? static_cast<std::size_t>(bcDesc.width) * bcDesc.height * 4u : 4u;
            bcHandle = acquireTex(bcDesc, texContentKey(bcDesc.width, bcDesc.height,
                bcDesc.mipLevels, /*srgb=*/true, bcSrc, bcBytes));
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
            static const std::uint8_t kFlatNormal[4] = {128u, 128u, 255u, 255u};
            const std::uint8_t* ntSrc = prim.hasNormalTex ? prim.normalRGBA.data() : kFlatNormal;
            const std::size_t ntBytes = prim.hasNormalTex
                ? static_cast<std::size_t>(ntDesc.width) * ntDesc.height * 4u : 4u;
            normalHandle = acquireTex(ntDesc, texContentKey(ntDesc.width, ntDesc.height,
                ntDesc.mipLevels, false, ntSrc, ntBytes));
            if (!normalHandle) { outError = "createTexture failed for normal " + suffix; return false; }
        }
        // A6：clearcoatNormalTexture（KHR_materials_clearcoat）。无贴图退 1×1
        // 中性兜底 (0.5,0.5,1)；shader 按 m.iorP.z<0.5 关分支零采样。
        nvrhi::TextureHandle ccNormalHandle;
        {
            nvrhi::TextureDesc cnd;
            cnd.width = prim.hasCcNormalTex ? prim.ccNormalWidth : 1;
            cnd.height = prim.hasCcNormalTex ? prim.ccNormalHeight : 1;
            cnd.format = nvrhi::Format::RGBA8_UNORM;
            cnd.debugName = (std::string(modelFile) + "CcNormal" + suffix).c_str();
            cnd.initialState = nvrhi::ResourceStates::ShaderResource;
            cnd.keepInitialState = true;
            cnd.mipLevels = prim.hasCcNormalTex
                ? mipChainCount(prim.ccNormalWidth, prim.ccNormalHeight) : 1u;
            static const std::uint8_t kFlatNormal2[4] = {128u, 128u, 255u, 255u};
            const std::uint8_t* cndSrc = prim.hasCcNormalTex ? prim.ccNormalRGBA.data() : kFlatNormal2;
            const std::size_t cndBytes = prim.hasCcNormalTex
                ? static_cast<std::size_t>(cnd.width) * cnd.height * 4u : 4u;
            ccNormalHandle = acquireTex(cnd, texContentKey(cnd.width, cnd.height,
                cnd.mipLevels, false, cndSrc, cndBytes));
            if (!ccNormalHandle) { outError = "createTexture failed for cc normal " + suffix; return false; }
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
            static const std::uint8_t kWhite[4] = {255u, 255u, 255u, 255u};
            const std::uint8_t* ccSrc = prim.hasCcTex ? prim.ccRGBA.data() : kWhite;
            const std::size_t ccBytes = prim.hasCcTex
                ? static_cast<std::size_t>(ccDesc.width) * ccDesc.height * 4u : 4u;
            ccHandle = acquireTex(ccDesc, texContentKey(ccDesc.width, ccDesc.height,
                ccDesc.mipLevels, false, ccSrc, ccBytes));
            if (!ccHandle) { outError = "createTexture failed for cc mask " + suffix; return false; }
        }
        // M-EXT0：specularTexture (t14) / specularColorTexture (t15)。无贴图退
        // 1×1 白兜底 (1,1,1,1) → shader 各乘子恒 1，逐字节保形。
        nvrhi::TextureHandle specHandle, specColorHandle;
        {
            nvrhi::TextureDesc sd;
            sd.format = nvrhi::Format::RGBA8_UNORM;
            sd.initialState = nvrhi::ResourceStates::ShaderResource;
            sd.keepInitialState = true;
            sd.mipLevels = 1u;
            sd.width = prim.hasSpecTex ? prim.specWidth : 1;
            sd.height = prim.hasSpecTex ? prim.specHeight : 1;
            sd.debugName = (std::string(modelFile) + "SpecTex" + suffix).c_str();
            static const std::uint8_t kWhiteSpec[4] = {255u, 255u, 255u, 255u};
            const std::uint8_t* sSrc = prim.hasSpecTex ? prim.specRGBA.data() : kWhiteSpec;
            const std::size_t sBytes = prim.hasSpecTex
                ? static_cast<std::size_t>(sd.width) * sd.height * 4u : 4u;
            specHandle = acquireTex(sd, texContentKey(sd.width, sd.height, sd.mipLevels,
                false, sSrc, sBytes));
            if (!specHandle) { outError = "createTexture failed for spec " + suffix; return false; }
            sd.width = prim.hasSpecColorTex ? prim.specColorWidth : 1;
            sd.height = prim.hasSpecColorTex ? prim.specColorHeight : 1;
            sd.debugName = (std::string(modelFile) + "SpecColorTex" + suffix).c_str();
            const std::uint8_t* scSrc = prim.hasSpecColorTex ? prim.specColorRGBA.data() : kWhiteSpec;
            const std::size_t scBytes = prim.hasSpecColorTex
                ? static_cast<std::size_t>(sd.width) * sd.height * 4u : 4u;
            specColorHandle = acquireTex(sd, texContentKey(sd.width, sd.height, sd.mipLevels,
                false, scSrc, scBytes));
            if (!specColorHandle) { outError = "createTexture failed for spec color " + suffix; return false; }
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
            static const std::uint8_t kWhiteOccl[4] = {255u, 255u, 255u, 255u};
            const std::uint8_t* odSrc = prim.hasOcclTex ? prim.occlRGBA.data() : kWhiteOccl;
            const std::size_t odBytes = prim.hasOcclTex
                ? static_cast<std::size_t>(od.width) * od.height * 4u : 4u;
            occlHandle = acquireTex(od, texContentKey(od.width, od.height, od.mipLevels,
                false, odSrc, odBytes));
            if (!occlHandle) { outError = "createTexture failed for occlusion " + suffix; return false; }
            nvrhi::TextureDesc ed = od;
            ed.width = prim.hasEmissiveTex ? prim.emissiveWidth : 1;
            ed.height = prim.hasEmissiveTex ? prim.emissiveHeight : 1;
            ed.debugName = (std::string(modelFile) + "Emissive" + suffix).c_str();
            const std::uint8_t* edSrc = prim.hasEmissiveTex ? prim.emissiveRGBA.data() : kWhiteOccl;
            const std::size_t edBytes = prim.hasEmissiveTex
                ? static_cast<std::size_t>(ed.width) * ed.height * 4u : 4u;
            emissiveHandle = acquireTex(ed, texContentKey(ed.width, ed.height, ed.mipLevels,
                false, edSrc, edBytes));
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
            std::uint8_t mrPx[4] = {0u, 255u, 0u, 255u};
            const std::uint8_t* mrSrc = prim.hasMR ? prim.metallicRoughnessRGBA.data() : mrPx;
            if (!prim.hasMR) {
                mrPx[1] = encLin8(prim.roughnessFactor);
                mrPx[2] = encLin8(prim.metallicFactor);
            }
            const std::size_t mrBytes = prim.hasMR
                ? static_cast<std::size_t>(mrDesc.width) * mrDesc.height * 4u : 4u;
            mrHandle = acquireTex(mrDesc, texContentKey(mrDesc.width, mrDesc.height,
                mrDesc.mipLevels, false, mrSrc, mrBytes));
            if (!mrHandle) { outError = "createTexture failed for metallicRoughness " + suffix; return false; }
        }
        // M-EXT1：anisotropyTexture（RG 方向 2×−1 / B strength）与
        // volume.thicknessTexture（G 厚度）。线性数据单 mip。无贴图退规范默认
        // texel 兜底：aniso=(1,0.5,1)（方向 (1,0) + B=1 全 strength）、
        // thickness G=1（×factor；factor 缺省 0 → 关）。strength 缺省 0 时
        // shader 分支关零采样，逐字节保形。
        nvrhi::TextureHandle anisoHandle, thicknessHandle;
        {
            nvrhi::TextureDesc ad;
            ad.format = nvrhi::Format::RGBA8_UNORM;
            ad.initialState = nvrhi::ResourceStates::ShaderResource;
            ad.keepInitialState = true;
            // M-EXT1：aniso 走全 mip 链（与 bc/mr/normal 同路径）。
            ad.mipLevels = prim.hasAnisoTex ? mipChainCount(prim.anisoWidth, prim.anisoHeight) : 1u;
            ad.width = prim.hasAnisoTex ? prim.anisoWidth : 1;
            ad.height = prim.hasAnisoTex ? prim.anisoHeight : 1;
            ad.debugName = (std::string(modelFile) + "Anisotropy" + suffix).c_str();
            static const std::uint8_t kAnisoDefault[4] = {255u, 128u, 255u, 255u};
            const std::uint8_t* adSrc = prim.hasAnisoTex ? prim.anisoRGBA.data() : kAnisoDefault;
            const std::size_t adBytes = prim.hasAnisoTex
                ? static_cast<std::size_t>(ad.width) * ad.height * 4u : 4u;
            anisoHandle = acquireTex(ad, texContentKey(ad.width, ad.height, ad.mipLevels,
                false, adSrc, adBytes));
            if (!anisoHandle) { outError = "createTexture failed for anisotropy " + suffix; return false; }
            nvrhi::TextureDesc td = ad;
            td.width = prim.hasThicknessTex ? prim.thicknessWidth : 1;
            td.height = prim.hasThicknessTex ? prim.thicknessHeight : 1;
            // 2026-12-05 TDR 根因：td=ad 连 mipLevels 一并继承——aniso 2048²×12mip
            // 无贴图 thickness 1×1×12mip = D3D12 非法 desc（debug layer 点名
            // "MipLevels must be 0 or <= 1 when Width is 1"），创建残废→TDR。
            td.mipLevels = prim.hasThicknessTex ? mipChainCount(prim.thicknessWidth, prim.thicknessHeight) : 1u;
            td.debugName = (std::string(modelFile) + "Thickness" + suffix).c_str();
            static const std::uint8_t kThickDefault[4] = {0u, 255u, 0u, 255u};
            const std::uint8_t* tdSrc = prim.hasThicknessTex ? prim.thicknessRGBA.data() : kThickDefault;
            const std::size_t tdBytes = prim.hasThicknessTex
                ? static_cast<std::size_t>(td.width) * td.height * 4u : 4u;
            thicknessHandle = acquireTex(td, texContentKey(td.width, td.height, td.mipLevels,
                false, tdSrc, tdBytes));
            if (!thicknessHandle) { outError = "createTexture failed for thickness " + suffix; return false; }
        }
        // M-EXT1 #9：iridescenceTexture（R=factor）与 iridescenceThicknessTexture
        // （G=厚度 mix(min,max)）。线性数据全 mip 链（aniso 同款）。无贴图退
        // 规范默认 texel 兜底：irid R=1（factor 恒等）、thickness G=1
        // （→ lerp(min,max,1)=max，官方无贴图口径同值）。
        nvrhi::TextureHandle iridHandle, iridThickHandle;
        {
            nvrhi::TextureDesc rd;
            rd.format = nvrhi::Format::RGBA8_UNORM;
            rd.initialState = nvrhi::ResourceStates::ShaderResource;
            rd.keepInitialState = true;
            rd.mipLevels = prim.hasIridTex ? mipChainCount(prim.iridWidth, prim.iridHeight) : 1u;
            rd.width = prim.hasIridTex ? prim.iridWidth : 1;
            rd.height = prim.hasIridTex ? prim.iridHeight : 1;
            rd.debugName = (std::string(modelFile) + "Iridescence" + suffix).c_str();
            static const std::uint8_t kWhiteIrid[4] = {255u, 255u, 255u, 255u};
            const std::uint8_t* rdSrc = prim.hasIridTex ? prim.iridRGBA.data() : kWhiteIrid;
            const std::size_t rdBytes = prim.hasIridTex
                ? static_cast<std::size_t>(rd.width) * rd.height * 4u : 4u;
            iridHandle = acquireTex(rd, texContentKey(rd.width, rd.height, rd.mipLevels,
                false, rdSrc, rdBytes));
            if (!iridHandle) { outError = "createTexture failed for iridescence " + suffix; return false; }
            nvrhi::TextureDesc rtd;
            rtd.format = nvrhi::Format::RGBA8_UNORM;
            rtd.initialState = nvrhi::ResourceStates::ShaderResource;
            rtd.keepInitialState = true;
            // mipLevels 独立算（td=ad 连继承的 D3D12 非法 desc 坑，2026-12-05 TDR 教训）。
            rtd.mipLevels = prim.hasIridThickTex ? mipChainCount(prim.iridThickWidth, prim.iridThickHeight) : 1u;
            rtd.width = prim.hasIridThickTex ? prim.iridThickWidth : 1;
            rtd.height = prim.hasIridThickTex ? prim.iridThickHeight : 1;
            rtd.debugName = (std::string(modelFile) + "IridescenceThickness" + suffix).c_str();
            static const std::uint8_t kThickDefault2[4] = {0u, 255u, 0u, 255u};
            const std::uint8_t* rtdSrc = prim.hasIridThickTex ? prim.iridThickRGBA.data() : kThickDefault2;
            const std::size_t rtdBytes = prim.hasIridThickTex
                ? static_cast<std::size_t>(rtd.width) * rtd.height * 4u : 4u;
            iridThickHandle = acquireTex(rtd, texContentKey(rtd.width, rtd.height, rtd.mipLevels,
                false, rtdSrc, rtdBytes));
            if (!iridThickHandle) { outError = "createTexture failed for iridescence thickness " + suffix; return false; }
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
                // M-EXT0：t14 specularTexture / t15 specularColorTexture（psMain
                // shadePbr 专属；其他调用图 dead-strip 互不见面，t1/t5/t9 先例同款）。
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(14))
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(15))
                // M-RF5 第三刀：t16 逐 prim 材质 SSBO（ StructuredBuffer<ModelMaterial>）
                .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(16))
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
               // M-EXT0：specular 两张贴图（无贴图材质绑 1×1 白兜底 → 恒等）
               .addItem(nvrhi::BindingSetItem::Texture_SRV(14, specHandle))
               .addItem(nvrhi::BindingSetItem::Texture_SRV(15, specColorHandle))
               // M-RF5 第三刀：t16 材质 SSBO（全模型共享一张表，每批 set 绑同一句柄）
               .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(16, modelMaterialTable_))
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
        batch.srvSpec = specHandle;          // M-EXT0
        batch.srvSpecColor = specColorHandle;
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
        batch.specularFactor = prim.specularFactor;  // M-EXT0
        std::memcpy(batch.specularColorFactor, prim.specularColorFactor,
                    sizeof(batch.specularColorFactor));
        batch.hasSpecTex = prim.hasSpecTex;
        batch.hasSpecColorTex = prim.hasSpecColorTex;
        batch.transmissionFactor = prim.transmissionFactor;  // REF-T10
        batch.doubleSided = prim.doubleSided;  // Babylon：backFaceCulling=!doubleSided
        modelBatches_.push_back(batch);
        bcHandles.push_back(bcHandle);
        mrHandles.push_back(mrHandle);
        normalHandles.push_back(normalHandle);
        ccNormalHandles.push_back(ccNormalHandle);   // A6
        ccHandles.push_back(ccHandle);
        specHandles.push_back(specHandle);          // M-EXT0
        specColorHandles.push_back(specColorHandle);
        occlHandles.push_back(occlHandle);      // P0-4
        emissiveHandles.push_back(emissiveHandle);
        anisoHandles.push_back(anisoHandle);        // M-EXT1
        thicknessHandles.push_back(thicknessHandle);
        iridHandles.push_back(iridHandle);          // M-EXT1 #9
        iridThickHandles.push_back(iridThickHandle);
        if (pi == 0) { prim0BaseColor = bcHandle; prim0MR = mrHandle; }
    }
    // M-RF5 第三刀：按 mesh 列表建 SSBO + bindless 句柄表。必须在所有 8 张
    // 贴图 handle 收集完成后调用（数组与 meshData.meshes 同序）。
    nl::core::log::infoCh("renderer", "model textures: prims=", meshData.meshes.size(),
        " logical fields=", meshData.meshes.size() * 13u,
        " -> unique texture objects=", texObjectsCreated);
    if (!buildModelMaterialTable(device, meshData.meshes, bcHandles, mrHandles,
                                 normalHandles, occlHandles, emissiveHandles,
                                 ccHandles, specHandles, specColorHandles,
                                 anisoHandles, thicknessHandles,
                                 iridHandles, iridThickHandles, ccNormalHandles, outError))
        return false;
    // M-EXT1：全 per-prim 纹理句柄转 Scene 持有（含 RF5 起就裸奔的 8 老槽位
    // 纹理——init 局部 vector 析构后 NVRHI 无人持引用，仅靠延迟释放窗口侥幸）。
    {
        modelTexKeep_.reserve(modelTexKeep_.size() + bcHandles.size() * 13);
        for (const auto& h : bcHandles) modelTexKeep_.push_back(h);
        for (const auto& h : mrHandles) modelTexKeep_.push_back(h);
        for (const auto& h : normalHandles) modelTexKeep_.push_back(h);
        for (const auto& h : occlHandles) modelTexKeep_.push_back(h);
        for (const auto& h : emissiveHandles) modelTexKeep_.push_back(h);
        for (const auto& h : ccHandles) modelTexKeep_.push_back(h);
        for (const auto& h : specHandles) modelTexKeep_.push_back(h);
        for (const auto& h : specColorHandles) modelTexKeep_.push_back(h);
        for (const auto& h : anisoHandles) modelTexKeep_.push_back(h);
        for (const auto& h : thicknessHandles) modelTexKeep_.push_back(h);
        for (const auto& h : iridHandles) modelTexKeep_.push_back(h);
        for (const auto& h : iridThickHandles) modelTexKeep_.push_back(h);
        for (const auto& h : ccNormalHandles) modelTexKeep_.push_back(h);   // A6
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

    // #11：TEXCOORD arraySize=2 → D3D12 SemanticIndex 0/1、VK location 连续 0/1。
    // 禁写 "TEXCOORD1"：D3D12 CreateInputLayout 拒绝以数字结尾的 SemanticName；
    // nvrhi 用 arraySize 展开 SemanticIndex（d3d12-shader.cpp）+ VK location（vulkan-shader.cpp）。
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
    // SLOT-1 待办 1（2026-12-11）：共享纹理按句柄去重上传。acquireTex 已保证
    // 同内容 → 同一 ITexture*，同句柄的全部 mip 数据逐字节相同，故首次见到某
    // 句柄才上传整条链、后续 prim 复用该句柄时整条跳过（幂等，零像素影响；
    // 收益仅加载期少一轮 staging/copy）。按 ITexture* 而非内容 hash 判重，
    // 与 buildModelMaterialTable 的 slotByTex 用同一个 key。
    std::unordered_set<const nvrhi::ITexture*> uploadedTex;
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
            if (uploadedTex.insert(bcHandles[pi].Get()).second) {
                const auto chain = buildMipChainRGBA8(bcData, bcW,
                    prim.hasBaseColor ? prim.texHeight : 1, /*srgb=*/true);
                for (std::uint32_t m = 0; m < chain.size(); ++m) {
                    const std::uint32_t mw = std::max(1u, bcW >> m);
                    upload->writeTexture(bcHandles[pi], 0, m, chain[m].data(),
                                         static_cast<size_t>(mw) * 4u);
                }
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
            if (uploadedTex.insert(mrHandles[pi].Get()).second) {
                const auto chain = buildMipChainRGBA8(mrData, mrW,
                    prim.hasMR ? prim.mrHeight : 1, /*srgb=*/false);
                for (std::uint32_t m = 0; m < chain.size(); ++m) {
                    const std::uint32_t mw = std::max(1u, mrW >> m);
                    upload->writeTexture(mrHandles[pi], 0, m, chain[m].data(),
                                         static_cast<size_t>(mw) * 4u);
                }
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
            if (uploadedTex.insert(normalHandles[pi].Get()).second) {
                const auto chain = buildMipChainRGBA8(ntData, ntW,
                    prim.hasNormalTex ? prim.normalHeight : 1, /*srgb=*/false);
                for (std::uint32_t m = 0; m < chain.size(); ++m) {
                    const std::uint32_t mw = std::max(1u, ntW >> m);
                    upload->writeTexture(normalHandles[pi], 0, m, chain[m].data(),
                                         static_cast<size_t>(mw) * 4u);
                }
            }
        }
        // A6：clearcoatNormalTexture 上传（线性数据，全 mip 链同 normal）。
        {
            std::vector<std::uint8_t> ccn1x1;
            const std::uint8_t* ccnData = prim.ccNormalRGBA.data();
            std::uint32_t ccnW = prim.ccNormalWidth;
            if (!prim.hasCcNormalTex) {
                ccn1x1 = {128u, 128u, 255u, 255u};
                ccnData = ccn1x1.data();
                ccnW = 1;
            }
            if (uploadedTex.insert(ccNormalHandles[pi].Get()).second) {
                const auto chain = buildMipChainRGBA8(ccnData, ccnW,
                    prim.hasCcNormalTex ? prim.ccNormalHeight : 1, /*srgb=*/false);
                for (std::uint32_t m = 0; m < chain.size(); ++m) {
                    const std::uint32_t mw = std::max(1u, ccnW >> m);
                    upload->writeTexture(ccNormalHandles[pi], 0, m, chain[m].data(),
                                         static_cast<size_t>(mw) * 4u);
                }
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
            if (ccData && uploadedTex.insert(ccHandles[pi].Get()).second) {
                upload->writeTexture(ccHandles[pi], 0, 0, ccData, ccRowPitch);
            }
        }
        // M-EXT0：specular 两张贴图上传（单 mip，rowPitch 单行字节）。无贴图白兜底。
        {
            const std::uint8_t specWhite[4] = {255u, 255u, 255u, 255u};
            const std::uint8_t* sData = prim.hasSpecTex ? prim.specRGBA.data() : specWhite;
            const size_t sPitch = prim.hasSpecTex ? static_cast<size_t>(prim.specWidth) * 4u : 4u;
            if (uploadedTex.insert(specHandles[pi].Get()).second)
                upload->writeTexture(specHandles[pi], 0, 0, sData, sPitch);
            const std::uint8_t* scData = prim.hasSpecColorTex ? prim.specColorRGBA.data() : specWhite;
            const size_t scPitch = prim.hasSpecColorTex
                ? static_cast<size_t>(prim.specColorWidth) * 4u : 4u;
            if (uploadedTex.insert(specColorHandles[pi].Get()).second)
                upload->writeTexture(specColorHandles[pi], 0, 0, scData, scPitch);
        }
        // P0-4：occlusion/emissive 上传（线性数据，单 mip，rowPitch 单行字节）。
        {
            const std::uint8_t occlWhite[4] = {255u, 255u, 255u, 255u};
            // 官方 pbr.frag:694-700：HAS_EMISSIVE_MAP 才乘贴图，无贴图时只乘
            // emissiveFactor。兜底必须是白色（乘 1），黑色会把 factor 乘成 0
            //（Lamp Filament 灯丝 category 实锤 2026-12-11）。
            const std::uint8_t emisWhite[4] = {255u, 255u, 255u, 255u};
            const std::uint8_t* occlData = prim.hasOcclTex ? prim.occlRGBA.data() : occlWhite;
            const std::uint8_t* emisData = prim.hasEmissiveTex ? prim.emissiveRGBA.data() : emisWhite;
            const size_t occlRow = prim.hasOcclTex ? static_cast<size_t>(prim.occlWidth) * 4u : 4u;
            const size_t emisRow = prim.hasEmissiveTex ? static_cast<size_t>(prim.emissiveWidth) * 4u : 4u;
            if (uploadedTex.insert(occlHandles[pi].Get()).second)
                upload->writeTexture(occlHandles[pi], 0, 0, occlData, occlRow);
            if (uploadedTex.insert(emissiveHandles[pi].Get()).second)
                upload->writeTexture(emissiveHandles[pi], 0, 0, emisData, emisRow);
        }
        // M-EXT1：anisotropy/thickness 上传（线性数据，rowPitch 单行字节）。
        // 无贴图兜底 = 规范默认 texel：aniso (1,0.5,1)→(255,128,255,255)（方向 (1,0)
        // + B=1）；thickness G=1→(0,255,0,255)（thickness texel=1，×factor）。
        {
            const std::uint8_t anisoDefault[4] = {255u, 128u, 255u, 255u};
            const std::uint8_t thickDefault[4] = {0u, 255u, 0u, 255u};
            // 全 mip 链上传（同 normal 段式样；desc.mipLevels 见创建段）。
            const std::uint8_t* aData0 = prim.hasAnisoTex ? prim.anisoRGBA.data() : anisoDefault;
            if (uploadedTex.insert(anisoHandles[pi].Get()).second) {
                const auto aChain = buildMipChainRGBA8(aData0,
                    prim.hasAnisoTex ? prim.anisoWidth : 1,
                    prim.hasAnisoTex ? prim.anisoHeight : 1, /*srgb=*/false);
                for (std::uint32_t am = 0; am < aChain.size(); ++am) {
                    const std::uint32_t amw = std::max(1u,
                        (prim.hasAnisoTex ? prim.anisoWidth : 1u) >> am);
                    upload->writeTexture(anisoHandles[pi], 0, am, aChain[am].data(),
                                         static_cast<size_t>(amw) * 4u);
                }
            }
            const std::uint8_t* tData0 = prim.hasThicknessTex ? prim.thicknessRGBA.data() : thickDefault;
            if (uploadedTex.insert(thicknessHandles[pi].Get()).second) {
                const auto tChain = buildMipChainRGBA8(tData0,
                    prim.hasThicknessTex ? prim.thicknessWidth : 1,
                    prim.hasThicknessTex ? prim.thicknessHeight : 1, /*srgb=*/false);
                for (std::uint32_t tm = 0; tm < tChain.size(); ++tm) {
                    const std::uint32_t tmw = std::max(1u,
                        (prim.hasThicknessTex ? prim.thicknessWidth : 1u) >> tm);
                    upload->writeTexture(thicknessHandles[pi], 0, tm, tChain[tm].data(),
                                         static_cast<size_t>(tmw) * 4u);
                }
            }
        }
        // M-EXT1 #9：iridescence 两张贴图上传（线性数据全 mip 链）。无贴图兜底 =
        // 规范默认 texel：irid R=1→(255,255,255,255)（factor 恒等）、
        // thickness G=1→(0,255,0,255)（→ lerp(min,max,1)=max）。
        {
            const std::uint8_t iridDefault[4] = {255u, 255u, 255u, 255u};
            const std::uint8_t iridThickDefault[4] = {0u, 255u, 0u, 255u};
            const std::uint8_t* irData0 = prim.hasIridTex ? prim.iridRGBA.data() : iridDefault;
            if (uploadedTex.insert(iridHandles[pi].Get()).second) {
                const auto irChain = buildMipChainRGBA8(irData0,
                    prim.hasIridTex ? prim.iridWidth : 1,
                    prim.hasIridTex ? prim.iridHeight : 1, /*srgb=*/false);
                for (std::uint32_t im = 0; im < irChain.size(); ++im) {
                    const std::uint32_t imw = std::max(1u,
                        (prim.hasIridTex ? prim.iridWidth : 1u) >> im);
                    upload->writeTexture(iridHandles[pi], 0, im, irChain[im].data(),
                                         static_cast<size_t>(imw) * 4u);
                }
            }
            const std::uint8_t* irtData0 = prim.hasIridThickTex ? prim.iridThickRGBA.data() : iridThickDefault;
            if (uploadedTex.insert(iridThickHandles[pi].Get()).second) {
                const auto irtChain = buildMipChainRGBA8(irtData0,
                    prim.hasIridThickTex ? prim.iridThickWidth : 1,
                    prim.hasIridThickTex ? prim.iridThickHeight : 1, /*srgb=*/false);
                for (std::uint32_t itm = 0; itm < irtChain.size(); ++itm) {
                    const std::uint32_t itmw = std::max(1u,
                        (prim.hasIridThickTex ? prim.iridThickWidth : 1u) >> itm);
                    upload->writeTexture(iridThickHandles[pi], 0, itm, irtChain[itm].data(),
                                         static_cast<size_t>(itmw) * 4u);
                }
            }
        }
    }
    upload->close();
    device->executeCommandList(upload);
    return true;
}

// M-RF0 欠账补（2026-12-04）：模型批次 b1 逐帧写入，从 draw() 纯机械提函数。
// 下文注释与写法逐字保留搬移时的原文，零行为变化。
void Scene::writeModelLightConstants(nvrhi::ICommandList* cmd, const FrameParams& params) {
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
        // M-EXT0：specularP 恒等值 = (1,1,1,1)（零初始化会清零 skin 的 F0/weight）。
        lc.specularP[0] = 1.0f; lc.specularP[1] = 1.0f;
        lc.specularP[2] = 1.0f; lc.specularP[3] = 1.0f;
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
        // M-EXT1：KHR_lights_punctual 资产方向灯覆写（官方 usePunctual 缺省 true）。
        // 资产灯强度 = glb 自身 intensity（如 IridescenceSuzanne 的 2.0），不再乘
        // weatherSunIntensity：官方 viewer 没有「引擎太阳」概念，--sun 0 只关引擎全局
        // 直射光（上面的 2.5 倍项），资产内嵌灯仍在。旧实现乘 sun → AL1 效果卡带
        // --sun 0 时把资产灯一起灭掉，白鼻头高光丢失（2026-12-11 对齐实证 A/B：
        // 带 --sun 0 鼻子 RGB 142、去 --sun 则 150.3≈官方 150.9）。
        // 无灯资产 hasPunctualLight=false → 不进本分支、零回归。
        if (modelPunctualLight_) {
            lc.lightDirW[0] = modelPunctualDirW_[0];
            lc.lightDirW[1] = modelPunctualDirW_[1];
            lc.lightDirW[2] = modelPunctualDirW_[2];
            lc.lightColor[0] = modelPunctualColor_[0];
            lc.lightColor[1] = modelPunctualColor_[1];
            lc.lightColor[2] = modelPunctualColor_[2];
            lc.lightColor[3] = modelPunctualIntensity_;
        }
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
        // M-RF5 第三刀：w = materialId（primIdx），shadePbr 按此索引 SSBO。
        // 家族/ lod 仍读 x/y/z 全局槽——本槽 per-prim 写，与 b1 批次语义一致。
        lc.iblChainP[3] = static_cast<float>(primIdx);
        // M-EXT0：KHR_materials_specular（rgb=colorFactor 改 F0，w=factor 乘 specularWeight）。
        lc.specularP[0] = b.specularColorFactor[0];
        lc.specularP[1] = b.specularColorFactor[1];
        lc.specularP[2] = b.specularColorFactor[2];
        lc.specularP[3] = b.specularFactor;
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
}
} // namespace nl::renderer::detail
