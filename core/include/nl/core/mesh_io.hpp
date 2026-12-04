#pragma once

// M1.0：glTF 场景读取的公共层。原是 renderer/src/scene.cpp 里的私有解析
// （M0.4 引入），S1 起离线工具 nanite-tools 也要吃同一份 glTF，故抽到 core。
// 纪律：core/ 不得出现任何图形 API 符号——这里只有纯 CPU 数据结构与文件解析。

#include <cstdint>
#include <string>
#include <vector>

namespace nl::core {

// 32 B 顶点，布局与 renderer 的 SceneVertex 逐字段一致
// （pos[12B] + normal[12B] + uv[8B]），两边的 GPU 输入布局共用同一约定。
struct MeshVertex {
    float pos[3];
    float normal[3];
    float uv[2];
};
static_assert(sizeof(MeshVertex) == 32, "MeshVertex must be tightly packed");

// 每个 glTF primitive 一份（即一个子网格）。
struct PrimitiveMesh {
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
    // glTF 材质因子（spec 缺省：baseColor=[1,1,1,1]、metallic=1、roughness=1）。
    float baseColorFactor[4] = {1.f, 1.f, 1.f, 1.f};
    float metallicFactor  = 1.0f;
    float roughnessFactor = 1.0f;
    // M-EXT0：KHR_materials_clearcoat 车漆清漆层因子（spec 缺省 0/0 = 无清漆层）。
    float clearcoatFactor    = 0.0f;
    float ccRoughnessFactor  = 0.0f;
    // M-IBL1：clearcoatTexture 遮罩（KHR_materials_clearcoat.clearcoatTexture，
    // R 通道 × clearcoatFactor）。ToyCar 车漆遮罩 53% 像素=0，缺它则全车
    // 强制清漆 + ccRoughness=0 → 镜面瓣爆炸白化。无贴图 hasCcTex=false。
    bool hasCcTex = false;
    std::uint32_t ccWidth = 0;
    std::uint32_t ccHeight = 0;
    std::vector<std::uint8_t> ccRGBA;
    // M-EXT0：normalTexture KHR_texture_transform UV 缩放（spec 缺省 1；仅
    // hasNormalTex 时消费。样本 ClearCoatCarPaint 用 [3,3] 平铺）。
    float normalUVScale = 1.0f;
    // M-IBL1：baseColorTexture KHR_texture_transform UV 缩放（ToyCar Fabric
    // baseColor [3,3] 平铺；此前只 normal 解析，底色未平铺 → 绒布糊成一片）。
    float baseColorUVScale = 1.0f;
    // M-IBL1：KHR_materials_sheen 因子（spec 缺省 0/0 = 无 sheen 层）。ToyCar
    // Fabric = sheenColor[1,0,0] 红 + roughness 0.5，红绒布掠射边的唯一来源。
    float sheenColorFactor[3] = {0.f, 0.f, 0.f};
    float sheenRoughnessFactor = 0.0f;
    // M-EXT0：KHR_materials_specular（spec 缺省：factor=1 / colorFactor=[1,1,1] = 恒等）。
    // 两个作用点：colorFactor 改写 dielectric F0，factor 是 specularWeight 全局乘子。
    float specularFactor = 1.0f;
    float specularColorFactor[3] = {1.f, 1.f, 1.f};
    // specularTexture.a × factor（M2）；specularColorTexture.rgb × colorFactor（M4/M6）。
    bool hasSpecTex = false;
    std::uint32_t specWidth = 0;
    std::uint32_t specHeight = 0;
    std::vector<std::uint8_t> specRGBA;
    bool hasSpecColorTex = false;
    std::uint32_t specColorWidth = 0;
    std::uint32_t specColorHeight = 0;
    std::vector<std::uint8_t> specColorRGBA;
    // M-IBL1/REF-T10：KHR_materials_transmission 因子（spec 缺省 0 = 不透射）。
    // ToyCar Glass = transmissionFactor 1 / roughness 0 / ior 缺省 1.5 /
    // thickness 缺省 0（薄壁路径）。只取 factor，透射背景来自场景色 copy pass。
    float transmissionFactor = 0.0f;
    // Babylon 对齐：doubleSided（spec 缺省 false）→ 渲染侧 backFaceCulling=
    // !doubleSided + shader 背面法线翻转（TWOSIDEDLIGHTING 口径）。ToyCar
    // 车身/Fabric = true、Glass = false。
    bool doubleSided = false;
    // P9 V2 全 PBR：法线 / 遮挡 / 自发光贴图与对应因子。与 baseColor 同一
    // image 解码路径，均解码成 RGBA8 原样上传（法线是切线空间 RGB，遮挡在
    // R 通道，自发光为线性 RGB）。无对应贴图 has*=false，由渲染侧绑定中性
    // 1×1 兜底纹理（normal=(0.5,0.5,1)、occl=(1,1,1)、emissive=黑）。
    bool hasNormalTex = false;
    std::uint32_t normalWidth = 0;
    std::uint32_t normalHeight = 0;
    std::vector<std::uint8_t> normalRGBA;
    float normalScale = 1.0f;
    bool hasOcclTex = false;
    std::uint32_t occlWidth = 0;
    std::uint32_t occlHeight = 0;
    std::vector<std::uint8_t> occlRGBA;
    float occlStrength = 1.0f;
    bool hasEmissiveTex = false;
    std::uint32_t emissiveWidth = 0;
    std::uint32_t emissiveHeight = 0;
    std::vector<std::uint8_t> emissiveRGBA;
    float emissiveFactor[3] = {0.f, 0.f, 0.f};
    // glTF 材质 alphaMode == "BLEND"（足球球网等透明网面；默认 false=OPAQUE
    // 逐字节保形）。渲染侧按此把 batch 分入 alpha blend 管线（深度只测不写、
    // 后画）。
    bool alphaBlend = false;
};

// 整个文件：遍历默认场景的所有 node × mesh × primitive，展平成子网格数组。
struct SceneMeshData {
    std::vector<PrimitiveMesh> meshes;
};

// 读 .glb（二进制）或 .gltf（ASCII，外部 buffer 暂不支持）。返回 false 时
// outError 带可读原因。POSITION 必有；NORMAL / TEXCOORD_0 缺失时补零。
bool loadGltfScene(const char* path, SceneMeshData& out, std::string& outError);

} // namespace nl::core
