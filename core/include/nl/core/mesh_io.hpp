#pragma once

// M1.0：glTF 场景读取的公共层。原是 renderer/src/scene.cpp 里的私有解析
// （M0.4 引入），S1 起离线工具 nanite-tools 也要吃同一份 glTF，故抽到 core。
// 纪律：core/ 不得出现任何图形 API 符号——这里只有纯 CPU 数据结构与文件解析。

#include <cstdint>
#include <string>
#include <vector>

namespace nl::core {

// 40B 顶点（#11 起）：pos[12] + normal[12] + uv0[8] + uv1[8]（TEXCOORD_1），
// 布局与 renderer 的 SceneVertex 逐字段一致。缺 uv1 的资产补 (0,0) 保形。
struct MeshVertex {
    float pos[3];
    float normal[3];
    float uv[2];
    float uv1[2];
};
static_assert(sizeof(MeshVertex) == 40, "MeshVertex must be 40B (#11 uv1)");

// M-RF5 第一刀：逐 prim 材质因子收进单一 POD struct。字段与 GPU 侧
// ModelMaterial（第三刀）一一对应，贴图数据（RGBA 向量 / has* / 宽高）不在此
// struct 内——它们走第二刀的 bindless 句柄表。缺省值 = glTF spec 缺省，
// 与搬移前逐字段默认初始化逐值一致（白模/无扩展资产保形）。
// 加新材质扩展 = 这里加字段 + mesh_io.cpp extract* 赋值 + scene 侧一处映射，
// 不再散落到 PrimitiveMesh 顶层。
struct MaterialParams {
    float baseColorFactor[4] = {1.f, 1.f, 1.f, 1.f};
    float metallicFactor  = 1.0f;
    float roughnessFactor = 1.0f;
    // KHR_materials_clearcoat（spec 缺省 0/0 = 无清漆层）
    float clearcoatFactor   = 0.0f;
    float ccRoughnessFactor = 0.0f;
    // KHR_texture_transform UV 缩放（spec 缺省 1；normal/baseColor 贴图）
    float normalUVScale    = 1.0f;
    float baseColorUVScale = 1.0f;
    // KHR_materials_sheen（spec 缺省 0/0 = 无 sheen 层）
    float sheenColorFactor[3] = {0.f, 0.f, 0.f};
    float sheenRoughnessFactor = 0.0f;
    // KHR_materials_specular（spec 缺省 factor=1 / colorFactor=[1,1,1] = 恒等）
    float specularFactor = 1.0f;
    float specularColorFactor[3] = {1.f, 1.f, 1.f};
    // KHR_materials_transmission（spec 缺省 0 = 不透射）
    float transmissionFactor = 0.0f;
    // M-EXT1 KHR_materials_anisotropy（spec 缺省 0/0 = 无各向异性）
    float anisotropyStrength = 0.0f;
    float anisotropyRotation = 0.0f;  // 切线/副切线空间逆时针弧度
    // M-EXT1 KHR_materials_volume（spec 缺省 thicknessFactor=0 = thin-walled；
    // attenuationDistance=+Inf→FLT_MAX 保 T(x)=c^(x/d)→1 恒等；attenuationColor=[1,1,1]）
    float thicknessFactor     = 0.0f;
    float attenuationDistance = 3.4e38f;
    float attenuationColor[3] = {1.f, 1.f, 1.f};
    // M-EXT1 KHR_materials_emissive_strength（spec 缺省 1.0 = 恒等）
    float emissiveStrength = 1.0f;
    // M-EXT1 #9 KHR_materials_iridescence（spec 缺省 factor=0 = 关；薄膜 ior 1.3；
    // thickness min 100 / max 400 nm）
    float iridescenceFactor       = 0.0f;
    float iridescenceIor          = 1.3f;
    float iridescenceThicknessMin = 100.0f;
    float iridescenceThicknessMax = 400.0f;
    // M-EXT1 #7 KHR_materials_ior（spec 缺省 1.5 → 介质 F0 0.04 精确恒等）
    float materialIor = 1.5f;
    // glTF doubleSided（缺省 false）→ 渲染侧 backFaceCulling=!doubleSided
    bool doubleSided = false;
    // normal / occlusion / emissive 因子
    float normalScale  = 1.0f;
    float occlStrength = 1.0f;
    float emissiveFactor[3] = {0.f, 0.f, 0.f};
    // glTF alphaMode == "BLEND"（透明网面；缺省 OPAQUE 保形）
    bool alphaBlend = false;
    // A21（2026-12-12）：节点世界矩阵烘顶点时留下的旋转无关缩放（官方
    // punctual.glsl:146-149 getVolumeTransmissionRay 的 modelScale 口径——列长）。
    // 顶点已带缩放，此值仅供体积透射出射偏移/吸收行程用。缺省恒等。
    // 【尾插】二分实证（2026-12-12）：中段插入 (+12B 平移 PrimitiveMesh 派生
    // 布局) 令 nanite-tools cluster Suzanne SEGFAULT（变体 A/B 崩、C 回滚即愈）；
    // 机制待查（结构体全是堆容器，疑某处按偏移消费），先尾插保数据流。
    float volumeModelScale[3] = {1.f, 1.f, 1.f};
    // #11（2026-12-13）尾插：各贴图 texCoord 选 UV 集的位标志，逐位对应 GPU
    // ModelMaterial.texCoordBits（见 scene.hpp）。缺省 0 = 所有贴图走 uv0 保形。
    std::uint32_t texCoordBits = 0u;
};

// 每个 glTF primitive 一份（即一个子网格）。
struct PrimitiveMesh : MaterialParams {
    std::string name;                    // "<mesh 名>#<primitive 序号>"
    std::vector<MeshVertex> vertices;    // 节点世界变换已烘进 pos / normal
    std::vector<std::uint32_t> indices;  // 统一展开成 uint32
    // 材质 baseColor 贴图（解码成 RGBA8）；无贴图材质 hasBaseColor=false。
    bool hasBaseColor = false;
    std::uint32_t texWidth = 0;
    std::uint32_t texHeight = 0;
    std::vector<std::uint8_t> baseColorRGBA;
    // pbr-direct：metallicRoughness 贴图（解码成 RGBA8，线性数据——G=roughness、
    // B=metallic、R=occlusion 兼容位，glTF 2.0 spec §3.9.3）。无贴图 hasMR=false。
    bool hasMR = false;
    std::uint32_t mrWidth = 0;
    std::uint32_t mrHeight = 0;
    std::vector<std::uint8_t> metallicRoughnessRGBA;
    // M-IBL1：clearcoatTexture 遮罩（KHR_materials_clearcoat.clearcoatTexture，
    // R 通道 × clearcoatFactor）。ToyCar 车漆遮罩 53% 像素=0，缺它则全车
    // 强制清漆 + ccRoughness=0 → 镜面瓣爆炸白化。无贴图 hasCcTex=false。
    bool hasCcTex = false;
    std::uint32_t ccWidth = 0;
    std::uint32_t ccHeight = 0;
    std::vector<std::uint8_t> ccRGBA;
    // specularTexture.a × factor（M2）；specularColorTexture.rgb × colorFactor（M4/M6）。
    bool hasSpecTex = false;
    std::uint32_t specWidth = 0;
    std::uint32_t specHeight = 0;
    std::vector<std::uint8_t> specRGBA;
    bool hasSpecColorTex = false;
    std::uint32_t specColorWidth = 0;
    std::uint32_t specColorHeight = 0;
    std::vector<std::uint8_t> specColorRGBA;
    // M-EXT1：anisotropyTexture（RG=方向 [-1,1] 解码 2×−1、B=strength [0,1] 不
    // remap）与 KHR_materials_volume.thicknessTexture（G 通道 × thicknessFactor）。
    // 无贴图 has*=false，shader 侧用规范默认 texel（aniso (1,0.5,1)、thickness G=1）兜底。
    bool hasAnisoTex = false;
    std::uint32_t anisoWidth = 0;
    std::uint32_t anisoHeight = 0;
    std::vector<std::uint8_t> anisoRGBA;
    bool hasThicknessTex = false;
    std::uint32_t thicknessWidth = 0;
    std::uint32_t thicknessHeight = 0;
    std::vector<std::uint8_t> thicknessRGBA;
    // M-EXT1 #9：iridescenceTexture（R=factor [0,1]）与
    // iridescenceThicknessTexture（G=厚度 mix(min,max)）。线性数据整张 RGBA8
    // 原样上传，通道解码在 shader 侧。无贴图 has*=false，shader 侧用规范默认
    // texel（irid R=1、thickness G=1）兜底。
    bool hasIridTex = false;
    std::uint32_t iridWidth = 0;
    std::uint32_t iridHeight = 0;
    std::vector<std::uint8_t> iridRGBA;
    bool hasIridThickTex = false;
    std::uint32_t iridThickWidth = 0;
    std::uint32_t iridThickHeight = 0;
    std::vector<std::uint8_t> iridThickRGBA;
    // P9 V2 全 PBR：法线 / 遮挡 / 自发光贴图与对应因子。与 baseColor 同一
    // image 解码路径，均解码成 RGBA8 原样上传（法线是切线空间 RGB，遮挡在
    // R 通道，自发光为线性 RGB）。无对应贴图 has*=false，由渲染侧绑定中性
    // 1×1 兜底纹理（normal=(0.5,0.5,1)、occl=(1,1,1)、emissive=黑）。
    bool hasNormalTex = false;
    std::uint32_t normalWidth = 0;
    std::uint32_t normalHeight = 0;
    std::vector<std::uint8_t> normalRGBA;
    // KHR_materials_clearcoat.clearcoatNormalTexture（切线空间，scale 同 glTF
    // normalTexture.scale 语义）。无贴图 hasCcNormalTex=false（clearcoat 法线
    // 退几何法线）。
    bool hasCcNormalTex = false;
    std::uint32_t ccNormalWidth = 0;
    std::uint32_t ccNormalHeight = 0;
    float ccNormalScale = 1.0f;
    std::vector<std::uint8_t> ccNormalRGBA;
    bool hasOcclTex = false;
    std::uint32_t occlWidth = 0;
    std::uint32_t occlHeight = 0;
    std::vector<std::uint8_t> occlRGBA;
    bool hasEmissiveTex = false;
    std::uint32_t emissiveWidth = 0;
    std::uint32_t emissiveHeight = 0;
    std::vector<std::uint8_t> emissiveRGBA;
};

// 整个文件：遍历默认场景的所有 node × mesh × primitive，展平成子网格数组。
struct SceneMeshData {
    std::vector<PrimitiveMesh> meshes;
    // M-EXT1：KHR_lights_punctual 资产级方向灯（参数扩展：映射进现有直射光
    // b1 LightConstants 的 g_lightDirW/g_lightColor，无新管线无新旗标）。
    // 只提取 directional 类型（点光/聚光不在模型链光照模型内，遇到跳过）。
    // dirW = 指向光源方向（shader g_lightDirW 同约定 = -travel）。
    bool hasPunctualLight = false;
    float punctualColor[3] = {1.0f, 1.0f, 1.0f};
    float punctualIntensity = 0.0f;
    float punctualDirW[3] = {0.0f, 0.0f, 1.0f};
};

// 读 .glb（二进制）或 .gltf（ASCII，外部 buffer 暂不支持）。返回 false 时
// outError 带可读原因。POSITION 必有；NORMAL / TEXCOORD_0 缺失时补零。
bool loadGltfScene(const char* path, SceneMeshData& out, std::string& outError);

} // namespace nl::core
