// M1.0：glTF 读取公共实现。访问器 / RGBA8 解码 / 索引展开三个函数从
// renderer/src/scene.cpp 原样搬来（M0.4 起实测过的代码），新增的是场景图
// 遍历与节点变换烘焙——nanite-tools 切簇需要「世界空间的三角」，误差单位
// 从第一天就统一成世界空间长度（S1-PLAN 明令），所以变换必须在这一层烘死。

#include "nl/core/mesh_io.hpp"

#include <cmath>

// tinygltf 是 header-only：整个工程只在这一个 TU 展开实现（原在 scene.cpp，
// M1.0 随解析层一起搬来）。stb_image 的解码实现也随之只此一份。
#ifdef _MSC_VER
#  pragma warning(push, 0)
#endif
#define TINYGLTF_IMPLEMENTATION
#define TINYGLTF_NO_STB_IMAGE_WRITE
#define STB_IMAGE_IMPLEMENTATION
#include <tiny_gltf.h>
#ifdef _MSC_VER
#  pragma warning(pop)
#endif

#include <cmath>
#include <cstring>

namespace nl::core {
namespace {

using tinygltf::Model;

// #11 多套 UV：各贴图 texCoord 选 TEXCOORD_0/TEXCOORD_1 的位标志。
// 位序必须与 renderer/shaders/pbr_shade.slangh 的 UVBIT_* 逐位一致。
enum : unsigned {
    UVBIT_BASECOLOR = 0u, UVBIT_MR = 1u, UVBIT_NORMAL = 2u, UVBIT_OCCL = 3u,
    UVBIT_EMISSIVE = 4u, UVBIT_CC = 5u, UVBIT_CCNORMAL = 6u, UVBIT_SPEC = 7u,
    UVBIT_SPECCOLOR = 8u, UVBIT_ANISO = 9u, UVBIT_THICKNESS = 10u,
    UVBIT_IRID = 11u, UVBIT_IRIDTHICK = 12u,
};

// 从 textureInfo（可能是 TextureInfo 结构或扩展里的 Value 对象）读 texCoord，
// 返回第 0/1 套；>1（官方超 2 套）按 gtsr-ref assign 的 warn 口径回退到 0。
int texCoordSet(int tc) { return tc == 1 ? 1 : 0; }
int texCoordSet(const tinygltf::Value& texInfo, const char* key) {
    if (!texInfo.IsObject() || !texInfo.Has(key)) return 0;
    const auto& v = texInfo.Get(key);
    if (!v.IsNumber()) return 0;
    return texCoordSet(static_cast<int>(v.GetNumberAsInt()));
}
void setUvBit(unsigned& bits, unsigned which, int coordSet) {
    if (coordSet == 1) bits |= (1u << which);
}

// ---- glTF 访问器读取（scene.cpp 原样搬来）----

// 读 FLOAT 类型的 glTF accessor（POSITION / NORMAL / TEXCOORD_0）。
// 支持 byteStride 交错存储；本项目的资产是紧密排列，这里仍按通用写法处理。
bool readFloatAccessor(const tinygltf::Model& model, int accessorIndex,
                       int wantComponents, std::vector<float>& out,
                       std::string& outError) {
    if (accessorIndex < 0 || accessorIndex >= static_cast<int>(model.accessors.size())) {
        outError = "glTF accessor index out of range"; return false;
    }
    const auto& acc = model.accessors[accessorIndex];
    if (acc.componentType != 5126 /* FLOAT */ ||
        tinygltf::GetNumComponentsInType(static_cast<uint32_t>(acc.type)) != wantComponents) {
        outError = "glTF accessor is not a float VEC" + std::to_string(wantComponents);
        return false;
    }
    const auto& view = model.bufferViews[acc.bufferView];
    const auto& buffer = model.buffers[view.buffer];
    const size_t elemSize = sizeof(float) * static_cast<size_t>(wantComponents);
    const size_t stride = view.byteStride > 0 ? static_cast<size_t>(view.byteStride) : elemSize;
    const size_t base = static_cast<size_t>(view.byteOffset) + acc.byteOffset;
    if (acc.count == 0 || base + stride * (acc.count - 1) + elemSize > buffer.data.size()) {
        outError = "glTF accessor data truncated"; return false;
    }
    out.resize(acc.count * static_cast<size_t>(wantComponents));
    for (size_t i = 0; i < acc.count; ++i) {
        std::memcpy(out.data() + i * wantComponents,
                    buffer.data.data() + base + i * stride, elemSize);
    }
    return true;
}

// 索引统一展开成 uint32（R32_UINT），不区分 glTF 的 UNSIGNED_BYTE/SHORT/INT。
bool readIndices(const tinygltf::Model& model, int accessorIndex,
                 std::vector<std::uint32_t>& out, std::string& outError) {
    const auto& acc = model.accessors[accessorIndex];
    const auto& view = model.bufferViews[acc.bufferView];
    const auto& buffer = model.buffers[view.buffer];
    const int compSize = tinygltf::GetComponentSizeInBytes(
        static_cast<uint32_t>(acc.componentType));
    const int comps = tinygltf::GetNumComponentsInType(static_cast<uint32_t>(acc.type));
    if (compSize <= 0 || comps != 1 ||
        (acc.componentType != 5121 && acc.componentType != 5123 && acc.componentType != 5125)) {
        outError = "unsupported glTF index component type"; return false;
    }
    const size_t stride = view.byteStride > 0
        ? static_cast<size_t>(view.byteStride) : static_cast<size_t>(compSize);
    const size_t base = static_cast<size_t>(view.byteOffset) + acc.byteOffset;
    if (acc.count == 0 || base + stride * (acc.count - 1) + compSize > buffer.data.size()) {
        outError = "glTF index data truncated"; return false;
    }
    out.resize(acc.count);
    const unsigned char* p = buffer.data.data() + base;
    for (size_t i = 0; i < acc.count; ++i) {
        const unsigned char* src = p + i * stride;
        std::uint32_t v = 0;
        if (acc.componentType == 5121) v = src[0];
        else if (acc.componentType == 5123) { std::uint16_t u; std::memcpy(&u, src, 2); v = u; }
        else { std::memcpy(&v, src, 4); }
        out[i] = v;
    }
    return true;
}

// tinygltf 用 stb_image 解出的像素可能是 1/2/3/4 通道，统一补成 RGBA8。
bool toRGBA8(const tinygltf::Image& image, std::vector<std::uint8_t>& out,
             std::string& outError) {
    if (image.width <= 0 || image.height <= 0 || image.image.empty() || image.bits != 8 ||
        image.component < 1 || image.component > 4) {
        outError = "glTF base color image is not 8-bit decoded RGBA-capable data";
        return false;
    }
    const size_t pixels = static_cast<size_t>(image.width) * image.height;
    if (image.image.size() < pixels * static_cast<size_t>(image.component)) {
        outError = "glTF base color image data truncated"; return false;
    }
    out.assign(pixels * 4, 255);
    for (size_t i = 0; i < pixels; ++i) {
        const unsigned char* s = image.image.data() + i * image.component;
        unsigned char* d = out.data() + i * 4;
        d[0] = s[0];
        d[1] = image.component >= 3 ? s[1] : s[0];
        d[2] = image.component >= 3 ? s[2] : s[0];
        d[3] = image.component == 4 ? s[3] : 255;
    }
    return true;
}

// ---- 4x4 变换（列主序，与 glTF node.matrix 存储顺序一致：m[col*4+row]）----

struct Mat4 {
    float m[16];
};

Mat4 matIdentity() {
    Mat4 r{};
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
    return r;
}

Mat4 matMultiply(const Mat4& a, const Mat4& b) {   // a * b（先应用 b 再应用 a）
    Mat4 r{};
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) s += a.m[k * 4 + row] * b.m[c * 4 + k];
            r.m[c * 4 + row] = s;
        }
    return r;
}

// glTF node 的局部变换：有 matrix 用 matrix；否则按 TRS 组合（规范定义的顺序）。
Mat4 nodeLocalMatrix(const tinygltf::Node& node) {
    if (node.matrix.size() == 16) {
        Mat4 r;
        for (int i = 0; i < 16; ++i) r.m[i] = static_cast<float>(node.matrix[i]);
        return r;
    }
    Mat4 r = matIdentity();
    // T
    if (node.translation.size() == 3) {
        r.m[12] = static_cast<float>(node.translation[0]);
        r.m[13] = static_cast<float>(node.translation[1]);
        r.m[14] = static_cast<float>(node.translation[2]);
    }
    // R：四元数 (x, y, z, w)
    if (node.rotation.size() == 4) {
        const float x = static_cast<float>(node.rotation[0]);
        const float y = static_cast<float>(node.rotation[1]);
        const float z = static_cast<float>(node.rotation[2]);
        const float w = static_cast<float>(node.rotation[3]);
        const float xx = x * x, yy = y * y, zz = z * z;
        const float xy = x * y, xz = x * z, yz = y * z;
        const float wx = w * x, wy = w * y, wz = w * z;
        const float rot[16] = {
            1 - 2 * (yy + zz),     2 * (xy + wz),     2 * (xz - wy), 0,
            2 * (xy - wz),     1 - 2 * (xx + zz),     2 * (yz + wx), 0,
            2 * (xz + wy),         2 * (yz - wx), 1 - 2 * (xx + yy), 0,
            0,                     0,                 0,             1,
        };
        Mat4 rm;
        std::memcpy(rm.m, rot, sizeof(rot));
        r = matMultiply(r, rm);
    }
    // S：glTF 规范 M = T·R·S。r 此时已是 T·R，S 必须按"列"右乘——
    // 每个基向量列 m[col*4+row] (row=0..2) 整体乘 s[col]（列主序）。
    // 旧实现只乘对角线 m[0]/m[5]/m[10]：R=I 时碰巧正确；一旦有旋转，
    // 旋转后 Y/Z 轴的 scale 全丢 → ToyCar 绕 X 90°+scale 1e-4 的节点被拉成
    // 1×1×1 的巨片（车/布薄片根因，2026-11-28 实证 AABB 0.073×288×740）。
    if (node.scale.size() == 3) {
        const float s[3] = {static_cast<float>(node.scale[0]),
                            static_cast<float>(node.scale[1]),
                            static_cast<float>(node.scale[2])};
        for (int col = 0; col < 3; ++col)
            for (int row = 0; row < 3; ++row)
                r.m[col * 4 + row] *= s[col];   // col=3（平移列）不能动
    }
    return r;
}

void transformPoint(const Mat4& m, float p[3]) {
    const float x = p[0], y = p[1], z = p[2];
    const float w = m.m[3] * x + m.m[7] * y + m.m[11] * z + m.m[15];
    p[0] = m.m[0] * x + m.m[4] * y + m.m[8]  * z + m.m[12];
    p[1] = m.m[1] * x + m.m[5] * y + m.m[9]  * z + m.m[13];
    p[2] = m.m[2] * x + m.m[6] * y + m.m[10] * z + m.m[14];
    if (w != 0.0f && w != 1.0f) { p[0] /= w; p[1] /= w; p[2] /= w; }
}

// 法线用逆转置矩阵的左上 3x3（非均匀缩放也正确），结果归一化。
void transformNormal(const Mat4& m, float n[3]) {
    // 3x3 求逆（伴随法）。行列式退化时（非法资产）保持原值，不硬崩。
    const float a00 = m.m[0], a01 = m.m[4], a02 = m.m[8];
    const float a10 = m.m[1], a11 = m.m[5], a12 = m.m[9];
    const float a20 = m.m[2], a21 = m.m[6], a22 = m.m[10];
    const float det = a00 * (a11 * a22 - a12 * a21)
                    - a01 * (a10 * a22 - a12 * a20)
                    + a02 * (a10 * a21 - a11 * a20);
    if (det == 0.0f) return;
    const float inv = 1.0f / det;
    // 逆矩阵的转置 = 逆转置；直接按「原矩阵的余子式 / det」摆到转置位置。
    const float c00 =  (a11 * a22 - a12 * a21) * inv;
    const float c01 = -(a10 * a22 - a12 * a20) * inv;
    const float c02 =  (a10 * a21 - a11 * a20) * inv;
    const float c10 = -(a01 * a22 - a02 * a21) * inv;
    const float c11 =  (a00 * a22 - a02 * a20) * inv;
    const float c12 = -(a00 * a21 - a01 * a20) * inv;
    const float c20 =  (a01 * a12 - a02 * a11) * inv;
    const float c21 = -(a00 * a12 - a02 * a10) * inv;
    const float c22 =  (a00 * a11 - a01 * a10) * inv;
    // n' = transpose(inverse(M3)) * n = (cof / det) * n：行用 cof 的行索引。
    // 2026-11-28 勘误：旧实现「行用 c 的列索引」实际套用 inv(M)·n（= cofᵀ·n），
    // 旋转节点法线被 R⁻¹ 转反——ToyCar 绕 X 90° 节点整车法线背向（NdotV 全负、
    // 绒布 sheen 错乱根因）；identity/小角度节点误差不可见故长期未暴露。
    const float x = n[0], y = n[1], z = n[2];
    n[0] = c00 * x + c01 * y + c02 * z;
    n[1] = c10 * x + c11 * y + c12 * z;
    n[2] = c20 * x + c21 * y + c22 * z;
    const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (len > 0.0f) { n[0] /= len; n[1] /= len; n[2] /= len; }
}

bool matrixIsIdentity(const Mat4& m) {
    static const Mat4 ident = matIdentity();
    return std::memcmp(m.m, ident.m, sizeof(m.m)) == 0;
}

// ---- 材质 baseColor 提取（scene.cpp 语义原样保留）----

bool extractBaseColor(const Model& model, int materialIndex,
                      PrimitiveMesh& prim, std::string& outError) {
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size()))
        return true;   // 无材质不算错：工具侧只关心几何
    const int texIndex =
        model.materials[materialIndex].pbrMetallicRoughness.baseColorTexture.index;
    if (texIndex < 0 || texIndex >= static_cast<int>(model.textures.size()))
        return true;
    const int imageIndex = model.textures[texIndex].source;
    if (imageIndex < 0 || imageIndex >= static_cast<int>(model.images.size()))
        return true;
    // M-IBL1：baseColorTexture 的 KHR_texture_transform.scale（ToyCar Fabric
    // [3,3] 平铺）。此前只有 normal 解析 UV 缩放，底色糊成一片。offset/
    // rotation 样本未用（玩具车 offset=[0,0]），不解析。
    const auto& bcInfo = model.materials[materialIndex].pbrMetallicRoughness.baseColorTexture;
    auto tit = bcInfo.extensions.find("KHR_texture_transform");
    if (tit != bcInfo.extensions.end() && tit->second.Has("scale")) {
        const auto& sv = tit->second.Get("scale");
        if (sv.IsNumber()) {
            prim.baseColorUVScale = static_cast<float>(sv.GetNumberAsDouble());
        } else if (sv.IsArray() && sv.ArrayLen() > 0 && sv.Get(0).IsNumber()) {
            prim.baseColorUVScale = static_cast<float>(sv.Get(0).GetNumberAsDouble());
        }
    }
    if (!toRGBA8(model.images[imageIndex], prim.baseColorRGBA, outError)) return false;
    prim.hasBaseColor = true;
    prim.texWidth = static_cast<std::uint32_t>(model.images[imageIndex].width);
    prim.texHeight = static_cast<std::uint32_t>(model.images[imageIndex].height);
    return true;
}

// pbr-direct：metallicRoughness 贴图 + 材质因子提取。与 extractBaseColor 同一
// image 解码路径；MR 是线性数据（G=roughness B=metallic R=occlusion，glTF 2.0
// spec §3.9.3），不解码通道、原样上传 RGBA8_UNORM。无贴图/无材质不算错（工具侧
// 只关心几何），因子取 spec 缺省值（baseColor=[1,1,1,1] metallic=1 roughness=1）。
bool extractMetallicRoughness(const Model& model, int materialIndex,
                              PrimitiveMesh& prim, std::string& outError) {
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size()))
        return true;
    const auto& pbr = model.materials[materialIndex].pbrMetallicRoughness;
    // G8 足球：alphaMode == "BLEND" 的材质（球网网面）分入 alpha blend 管线
    prim.alphaBlend = (model.materials[materialIndex].alphaMode == "BLEND");
    prim.baseColorFactor[0] = static_cast<float>(pbr.baseColorFactor[0]);
    prim.baseColorFactor[1] = static_cast<float>(pbr.baseColorFactor[1]);
    prim.baseColorFactor[2] = static_cast<float>(pbr.baseColorFactor[2]);
    prim.baseColorFactor[3] = static_cast<float>(pbr.baseColorFactor[3]);
    prim.metallicFactor  = static_cast<float>(pbr.metallicFactor);
    prim.roughnessFactor = static_cast<float>(pbr.roughnessFactor);
    const int texIndex = pbr.metallicRoughnessTexture.index;
    if (texIndex < 0 || texIndex >= static_cast<int>(model.textures.size()))
        return true;
    const int imageIndex = model.textures[texIndex].source;
    if (imageIndex < 0 || imageIndex >= static_cast<int>(model.images.size()))
        return true;
    if (!toRGBA8(model.images[imageIndex], prim.metallicRoughnessRGBA, outError)) return false;
    prim.hasMR = true;
    prim.mrWidth = static_cast<std::uint32_t>(model.images[imageIndex].width);
    prim.mrHeight = static_cast<std::uint32_t>(model.images[imageIndex].height);
    return true;
}

// ---- P9 V2 全 PBR：normal / occlusion / emissive 提取，模式与上面一致 ----
// （无材质 / 无贴图 / 索引越界一律不算错，has* 保持 false，渲染侧走中性
// 兜底纹理；贴图存在但解码失败才是真错误。）

template <typename TexInfo>
bool extractTextureRGBA(const Model& model, const TexInfo& texInfo,
                        std::vector<std::uint8_t>& outRGBA,
                        std::uint32_t& outW, std::uint32_t& outH,
                        std::string& outError) {
    const int texIndex = texInfo.index;
    if (texIndex < 0 || texIndex >= static_cast<int>(model.textures.size()))
        return true;
    const int imageIndex = model.textures[texIndex].source;
    if (imageIndex < 0 || imageIndex >= static_cast<int>(model.images.size()))
        return true;
    if (!toRGBA8(model.images[imageIndex], outRGBA, outError)) return false;
    outW = static_cast<std::uint32_t>(model.images[imageIndex].width);
    outH = static_cast<std::uint32_t>(model.images[imageIndex].height);
    return true;
}

bool extractNormal(const Model& model, int materialIndex,
                   PrimitiveMesh& prim, std::string& outError) {
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size()))
        return true;
    const auto& nt = model.materials[materialIndex].normalTexture;
    prim.normalScale = static_cast<float>(nt.scale == 0.0 ? 1.0 : nt.scale);
    // M-EXT0：KHR_texture_transform（normal 贴图 UV 缩放；scale 可为标量或 vec2，
    // 样本 ClearCoatCarPaint 用 [3,3] 平铺）。offset/rotation 样本未用，不解析。
    auto tit = nt.extensions.find("KHR_texture_transform");
    if (tit != nt.extensions.end() && tit->second.Has("scale")) {
        const auto& sv = tit->second.Get("scale");
        if (sv.IsNumber()) {
            prim.normalUVScale = static_cast<float>(sv.GetNumberAsDouble());
        } else if (sv.IsArray() && sv.ArrayLen() > 0 && sv.Get(0).IsNumber()) {
            prim.normalUVScale = static_cast<float>(sv.Get(0).GetNumberAsDouble());
        }
    }
    if (!extractTextureRGBA(model, nt, prim.normalRGBA,
                            prim.normalWidth, prim.normalHeight, outError))
        return false;
    prim.hasNormalTex = !prim.normalRGBA.empty();
    return true;
}

// M-EXT0：KHR_materials_clearcoat 车漆清漆层因子提取（spec 缺省 0/0 = 无清漆层；
// 样本 ClearCoatCarPaint = 1/0，车漆光泽的唯一来源）。
bool extractClearcoat(const Model& model, int materialIndex,
                      PrimitiveMesh& prim, std::string& outError) {
    (void)outError;
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size()))
        return true;
    auto it = model.materials[materialIndex].extensions.find("KHR_materials_clearcoat");
    if (it == model.materials[materialIndex].extensions.end()) return true;
    const auto& v = it->second;
    if (v.Has("clearcoatFactor") && v.Get("clearcoatFactor").IsNumber())
        prim.clearcoatFactor =
            static_cast<float>(v.Get("clearcoatFactor").GetNumberAsDouble());
    if (v.Has("clearcoatRoughnessFactor") &&
        v.Get("clearcoatRoughnessFactor").IsNumber())
        prim.ccRoughnessFactor =
            static_cast<float>(v.Get("clearcoatRoughnessFactor").GetNumberAsDouble());
    // M-IBL1：clearcoatTexture 遮罩（glTF spec：R 通道 × factor）。ToyCar 车漆
    // 遮罩 53% 像素=0，缺它全车强制清漆 + ccRoughness=0 → 镜面瓣爆炸白化。
    // tinygltf 老版本无强类型 clearcoatTexture，从 extensions Value 手取 index。
    if (v.Has("clearcoatTexture") && v.Get("clearcoatTexture").IsObject()) {
        const auto& ct = v.Get("clearcoatTexture");
        if (ct.Has("index") && ct.Get("index").IsNumber()) {
            const int texIndex = ct.Get("index").GetNumberAsInt();
            if (texIndex >= 0 && texIndex < static_cast<int>(model.textures.size())) {
                const int imageIndex = model.textures[texIndex].source;
                if (imageIndex >= 0 && imageIndex < static_cast<int>(model.images.size()) &&
                    toRGBA8(model.images[imageIndex], prim.ccRGBA, outError)) {
                    prim.hasCcTex = true;
                    prim.ccWidth = static_cast<std::uint32_t>(model.images[imageIndex].width);
                    prim.ccHeight = static_cast<std::uint32_t>(model.images[imageIndex].height);
                }
            }
        }
    }
    // KHR_materials_clearcoat.clearcoatNormalTexture（官方 getClearcoatNormal 用
    // 同一 TBN 解码；scale 缺省 1.0，显式 0 按官方 gltfTextureInfo.scale 保留 0）。
    if (v.Has("clearcoatNormalTexture") && v.Get("clearcoatNormalTexture").IsObject()) {
        const auto& cnt = v.Get("clearcoatNormalTexture");
        if (cnt.Has("scale") && cnt.Get("scale").IsNumber())
            prim.ccNormalScale = static_cast<float>(cnt.Get("scale").GetNumberAsDouble());
        if (cnt.Has("index") && cnt.Get("index").IsNumber()) {
            const int texIndex = cnt.Get("index").GetNumberAsInt();
            if (texIndex >= 0 && texIndex < static_cast<int>(model.textures.size())) {
                const int imageIndex = model.textures[texIndex].source;
                if (imageIndex >= 0 && imageIndex < static_cast<int>(model.images.size()) &&
                    toRGBA8(model.images[imageIndex], prim.ccNormalRGBA, outError)) {
                    prim.hasCcNormalTex = true;
                    prim.ccNormalWidth =
                        static_cast<std::uint32_t>(model.images[imageIndex].width);
                    prim.ccNormalHeight =
                        static_cast<std::uint32_t>(model.images[imageIndex].height);
                }
            }
        }
    }
    return true;
}

// M-IBL1：KHR_materials_sheen 因子提取（spec 缺省 0/0 = 无 sheen 层；ToyCar
// Fabric = sheenColor[1,0,0] + roughness 0.5）。tinygltf 老版本 Material 无
// sheen 字段，仿 clearcoat 从 extensions["KHR_materials_sheen"] 手取 Value。
// 样本 Fabric 无 sheenColorTexture/sheenRoughnessTexture，只需 factor。
bool extractSheen(const Model& model, int materialIndex,
                  PrimitiveMesh& prim, std::string& outError) {
    (void)outError;
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size()))
        return true;
    auto it = model.materials[materialIndex].extensions.find("KHR_materials_sheen");
    if (it == model.materials[materialIndex].extensions.end()) return true;
    const auto& v = it->second;
    if (v.Has("sheenRoughnessFactor") && v.Get("sheenRoughnessFactor").IsNumber())
        prim.sheenRoughnessFactor =
            static_cast<float>(v.Get("sheenRoughnessFactor").GetNumberAsDouble());
    if (v.Has("sheenColorFactor") && v.Get("sheenColorFactor").IsArray()) {
        const auto& c = v.Get("sheenColorFactor");
        for (int i = 0; i < 3 && i < c.ArrayLen(); ++i)
            if (c.Get(i).IsNumber())
                prim.sheenColorFactor[i] = static_cast<float>(c.Get(i).GetNumberAsDouble());
    }
    return true;
}

// M-EXT0：KHR_materials_specular 提取。官方 getSpecularInfo 口径：
//   dielectric F0 = min(f0 × specularColorFactor × specColorTex.rgb, 1)
//   specularWeight = specularFactor × specTex.a
// spec 缺省 factor=1 / colorFactor=[1,1,1] / 无贴图 = 恒等保形。
bool extractSpecular(const Model& model, int materialIndex,
                     PrimitiveMesh& prim, std::string& outError) {
    (void)outError;
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size()))
        return true;
    auto it = model.materials[materialIndex].extensions.find("KHR_materials_specular");
    if (it == model.materials[materialIndex].extensions.end()) return true;
    const auto& v = it->second;
    if (v.Has("specularFactor") && v.Get("specularFactor").IsNumber())
        prim.specularFactor =
            static_cast<float>(v.Get("specularFactor").GetNumberAsDouble());
    if (v.Has("specularColorFactor") && v.Get("specularColorFactor").IsArray()) {
        const auto& c = v.Get("specularColorFactor");
        for (int i = 0; i < 3 && i < c.ArrayLen(); ++i)
            if (c.Get(i).IsNumber())
                prim.specularColorFactor[i] = static_cast<float>(c.Get(i).GetNumberAsDouble());
    }
    // specularTexture：取 .a 作 specularWeight 乘子（glTF spec：texture 的 alpha 通道）。
    if (v.Has("specularTexture") && v.Get("specularTexture").IsObject()) {
        const auto& ct = v.Get("specularTexture");
        if (ct.Has("index") && ct.Get("index").IsNumber()) {
            const int texIndex = ct.Get("index").GetNumberAsInt();
            if (texIndex >= 0 && texIndex < static_cast<int>(model.textures.size())) {
                const int imageIndex = model.textures[texIndex].source;
                if (imageIndex >= 0 && imageIndex < static_cast<int>(model.images.size()) &&
                    toRGBA8(model.images[imageIndex], prim.specRGBA, outError)) {
                    prim.hasSpecTex = true;
                    prim.specWidth = static_cast<std::uint32_t>(model.images[imageIndex].width);
                    prim.specHeight = static_cast<std::uint32_t>(model.images[imageIndex].height);
                }
            }
        }
    }
    // specularColorTexture：取 .rgb 改写 dielectric F0（glTF spec：RGB 通道）。
    if (v.Has("specularColorTexture") && v.Get("specularColorTexture").IsObject()) {
        const auto& ct = v.Get("specularColorTexture");
        if (ct.Has("index") && ct.Get("index").IsNumber()) {
            const int texIndex = ct.Get("index").GetNumberAsInt();
            if (texIndex >= 0 && texIndex < static_cast<int>(model.textures.size())) {
                const int imageIndex = model.textures[texIndex].source;
                if (imageIndex >= 0 && imageIndex < static_cast<int>(model.images.size()) &&
                    toRGBA8(model.images[imageIndex], prim.specColorRGBA, outError)) {
                    prim.hasSpecColorTex = true;
                    prim.specColorWidth = static_cast<std::uint32_t>(model.images[imageIndex].width);
                    prim.specColorHeight = static_cast<std::uint32_t>(model.images[imageIndex].height);
                }
            }
        }
    }
    return true;
}

// M-EXT1：KHR_materials_anisotropy 提取（Status Complete/Ratified）。spec 口径：
//   anisotropyStrength：有贴图时 × 贴图 B 通道（[0,1] 不 remap），缺省 0
//   anisotropyRotation：切线/副切线空间逆时针弧度，有贴图时对方向向量追加旋转，缺省 0
//   anisotropyTexture：RG = 方向 [-1,1]（解码 2×−1），B = strength；linear transfer
// 缺省 = 无各向异性（strength 0），恒等保形。
bool extractAnisotropy(const Model& model, int materialIndex,
                       PrimitiveMesh& prim, std::string& outError) {
    (void)outError;
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size()))
        return true;
    auto it = model.materials[materialIndex].extensions.find("KHR_materials_anisotropy");
    if (it == model.materials[materialIndex].extensions.end()) return true;
    const auto& v = it->second;
    if (v.Has("anisotropyStrength") && v.Get("anisotropyStrength").IsNumber())
        prim.anisotropyStrength =
            static_cast<float>(v.Get("anisotropyStrength").GetNumberAsDouble());
    if (v.Has("anisotropyRotation") && v.Get("anisotropyRotation").IsNumber())
        prim.anisotropyRotation =
            static_cast<float>(v.Get("anisotropyRotation").GetNumberAsDouble());
    // anisotropyTexture：整张 RGBA8 原样上传，RG/B 通道解码在 shader 侧做。
    if (v.Has("anisotropyTexture") && v.Get("anisotropyTexture").IsObject()) {
        const auto& ct = v.Get("anisotropyTexture");
        if (ct.Has("index") && ct.Get("index").IsNumber()) {
            const int texIndex = ct.Get("index").GetNumberAsInt();
            if (texIndex >= 0 && texIndex < static_cast<int>(model.textures.size())) {
                const int imageIndex = model.textures[texIndex].source;
                if (imageIndex >= 0 && imageIndex < static_cast<int>(model.images.size()) &&
                    toRGBA8(model.images[imageIndex], prim.anisoRGBA, outError)) {
                    prim.hasAnisoTex = true;
                    prim.anisoWidth = static_cast<std::uint32_t>(model.images[imageIndex].width);
                    prim.anisoHeight = static_cast<std::uint32_t>(model.images[imageIndex].height);
                }
            }
        }
    }
    return true;
}

// M-EXT1：KHR_materials_volume 提取（Status Complete/Ratified）。spec 口径：
//   thicknessFactor：表面下厚度，0 = thin-walled（沿用薄壁透射链），缺省 0
//   thicknessTexture：厚度存 G 通道 [0,1]，× thicknessFactor
//   attenuationDistance：平均交互距离，缺省 +Inf（此处 FLT_MAX，T(x)=c^(x/d)→1 恒等）
//   attenuationColor：白光走 attenuationDistance 后的颜色，缺省 [1,1,1]
// 本扩展不定义散射（σs=0）；衰减 T(x) = c^(x/d) 在 shader 透射取样点乘。
bool extractVolume(const Model& model, int materialIndex,
                   PrimitiveMesh& prim, std::string& outError) {
    (void)outError;
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size()))
        return true;
    auto it = model.materials[materialIndex].extensions.find("KHR_materials_volume");
    if (it == model.materials[materialIndex].extensions.end()) return true;
    const auto& v = it->second;
    if (v.Has("thicknessFactor") && v.Get("thicknessFactor").IsNumber())
        prim.thicknessFactor =
            static_cast<float>(v.Get("thicknessFactor").GetNumberAsDouble());
    if (v.Has("attenuationDistance") && v.Get("attenuationDistance").IsNumber()) {
        const double d = v.Get("attenuationDistance").GetNumberAsDouble();
        // A20-BISECT（2026-12-12）：临回滚原样存入，定位 s1-nmesh SEGFAULT。
        prim.attenuationDistance = static_cast<float>(d);
    }
    if (v.Has("attenuationColor") && v.Get("attenuationColor").IsArray()) {
        const auto& c = v.Get("attenuationColor");
        for (int i = 0; i < 3 && i < c.ArrayLen(); ++i)
            if (c.Get(i).IsNumber())
                prim.attenuationColor[i] = static_cast<float>(c.Get(i).GetNumberAsDouble());
    }
    if (v.Has("thicknessTexture") && v.Get("thicknessTexture").IsObject()) {
        const auto& ct = v.Get("thicknessTexture");
        if (ct.Has("index") && ct.Get("index").IsNumber()) {
            const int texIndex = ct.Get("index").GetNumberAsInt();
            if (texIndex >= 0 && texIndex < static_cast<int>(model.textures.size())) {
                const int imageIndex = model.textures[texIndex].source;
                if (imageIndex >= 0 && imageIndex < static_cast<int>(model.images.size()) &&
                    toRGBA8(model.images[imageIndex], prim.thicknessRGBA, outError)) {
                    prim.hasThicknessTex = true;
                    prim.thicknessWidth = static_cast<std::uint32_t>(model.images[imageIndex].width);
                    prim.thicknessHeight = static_cast<std::uint32_t>(model.images[imageIndex].height);
                }
            }
        }
    }
    return true;
}

// M-EXT1：KHR_materials_emissive_strength 提取。spec Implementation Note 原文：
//   color += emissiveFactor.rgb * sRGB_to_Linear(emissiveTexture.rgb) * emissiveStrength
// 缺省 1.0 = 恒等保形；>1 影响 reflection/tonemap/bloom。
bool extractEmissiveStrength(const Model& model, int materialIndex,
                             PrimitiveMesh& prim, std::string& outError) {
    (void)outError;
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size()))
        return true;
    auto it = model.materials[materialIndex].extensions.find("KHR_materials_emissive_strength");
    if (it == model.materials[materialIndex].extensions.end()) return true;
    const auto& v = it->second;
    if (v.Has("emissiveStrength") && v.Get("emissiveStrength").IsNumber())
        prim.emissiveStrength =
            static_cast<float>(v.Get("emissiveStrength").GetNumberAsDouble());
    return true;
}

// M-EXT1 #9：KHR_materials_iridescence 提取（Status Complete/Ratified）。spec 口径：
//   iridescenceFactor：强度因子，有贴图时 × 贴图 R 通道，缺省 0（关）
//   iridescenceIor：介电薄膜层折射率，缺省 1.3
//   iridescenceThicknessMinimum/Maximum：薄膜厚度 nm，缺省 100/400
//   iridescenceTexture：R = factor [0,1]；iridescenceThicknessTexture：
//   G = 厚度 [0,1]，thickness = mix(min, max, g)。贴图整张 RGBA8 原样上传，
//   通道解码在 shader 侧（anisotropy 同口径）。
bool extractIridescence(const Model& model, int materialIndex,
                        PrimitiveMesh& prim, std::string& outError) {
    (void)outError;
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size()))
        return true;
    auto it = model.materials[materialIndex].extensions.find("KHR_materials_iridescence");
    if (it == model.materials[materialIndex].extensions.end()) return true;
    const auto& v = it->second;
    if (v.Has("iridescenceFactor") && v.Get("iridescenceFactor").IsNumber())
        prim.iridescenceFactor =
            static_cast<float>(v.Get("iridescenceFactor").GetNumberAsDouble());
    if (v.Has("iridescenceIor") && v.Get("iridescenceIor").IsNumber())
        prim.iridescenceIor =
            static_cast<float>(v.Get("iridescenceIor").GetNumberAsDouble());
    if (v.Has("iridescenceThicknessMinimum") &&
        v.Get("iridescenceThicknessMinimum").IsNumber())
        prim.iridescenceThicknessMin =
            static_cast<float>(v.Get("iridescenceThicknessMinimum").GetNumberAsDouble());
    if (v.Has("iridescenceThicknessMaximum") &&
        v.Get("iridescenceThicknessMaximum").IsNumber())
        prim.iridescenceThicknessMax =
            static_cast<float>(v.Get("iridescenceThicknessMaximum").GetNumberAsDouble());
    if (v.Has("iridescenceTexture") && v.Get("iridescenceTexture").IsObject()) {
        const auto& ct = v.Get("iridescenceTexture");
        if (ct.Has("index") && ct.Get("index").IsNumber()) {
            const int texIndex = ct.Get("index").GetNumberAsInt();
            if (texIndex >= 0 && texIndex < static_cast<int>(model.textures.size())) {
                const int imageIndex = model.textures[texIndex].source;
                if (imageIndex >= 0 && imageIndex < static_cast<int>(model.images.size()) &&
                    toRGBA8(model.images[imageIndex], prim.iridRGBA, outError)) {
                    prim.hasIridTex = true;
                    prim.iridWidth = static_cast<std::uint32_t>(model.images[imageIndex].width);
                    prim.iridHeight = static_cast<std::uint32_t>(model.images[imageIndex].height);
                }
            }
        }
    }
    if (v.Has("iridescenceThicknessTexture") &&
        v.Get("iridescenceThicknessTexture").IsObject()) {
        const auto& ct = v.Get("iridescenceThicknessTexture");
        if (ct.Has("index") && ct.Get("index").IsNumber()) {
            const int texIndex = ct.Get("index").GetNumberAsInt();
            if (texIndex >= 0 && texIndex < static_cast<int>(model.textures.size())) {
                const int imageIndex = model.textures[texIndex].source;
                if (imageIndex >= 0 && imageIndex < static_cast<int>(model.images.size()) &&
                    toRGBA8(model.images[imageIndex], prim.iridThickRGBA, outError)) {
                    prim.hasIridThickTex = true;
                    prim.iridThickWidth = static_cast<std::uint32_t>(model.images[imageIndex].width);
                    prim.iridThickHeight = static_cast<std::uint32_t>(model.images[imageIndex].height);
                }
            }
        }
    }
    return true;
}

// M-EXT1 #7：KHR_materials_ior 提取。官方 getIorInfo 口径：
//   f0_dielectric = pow((ior − 1) / (ior + 1), 2)，材质 ior 缺省 1.5 → 0.04 精确恒等。
// 消费点 = 官方链介质 Fresnel（直射 + IBL）与 iridescence 的 baseF0。
bool extractIor(const Model& model, int materialIndex,
                PrimitiveMesh& prim, std::string& outError) {
    (void)outError;
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size()))
        return true;
    auto it = model.materials[materialIndex].extensions.find("KHR_materials_ior");
    if (it == model.materials[materialIndex].extensions.end()) return true;
    const auto& v = it->second;
    if (v.Has("ior") && v.Get("ior").IsNumber())
        prim.materialIor = static_cast<float>(v.Get("ior").GetNumberAsDouble());
    return true;
}

// REF-T10：KHR_materials_transmission 因子提取（薄壁路径最小实现）。spec 缺省
// 0；ToyCar Glass = 1。transmissionTexture / ior / thickness / attenuation 暂不
// 支持（官方 ToyCar 只用 factor；transmissionTexture 挂 REF 轨后续）。
bool extractTransmission(const Model& model, int materialIndex,
                         PrimitiveMesh& prim, std::string& outError) {
    (void)outError;
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size()))
        return true;
    auto it = model.materials[materialIndex].extensions.find("KHR_materials_transmission");
    if (it == model.materials[materialIndex].extensions.end()) return true;
    const auto& v = it->second;
    if (v.Has("transmissionFactor") && v.Get("transmissionFactor").IsNumber())
        prim.transmissionFactor =
            static_cast<float>(v.Get("transmissionFactor").GetNumberAsDouble());
    return true;
}

bool extractOcclusion(const Model& model, int materialIndex,
                      PrimitiveMesh& prim, std::string& outError) {
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size()))
        return true;
    const auto& ot = model.materials[materialIndex].occlusionTexture;
    prim.occlStrength = static_cast<float>(ot.strength == 0.0 ? 1.0 : ot.strength);
    if (!extractTextureRGBA(model, ot, prim.occlRGBA,
                            prim.occlWidth, prim.occlHeight, outError))
        return false;
    prim.hasOcclTex = !prim.occlRGBA.empty();
    return true;
}

bool extractEmissive(const Model& model, int materialIndex,
                     PrimitiveMesh& prim, std::string& outError) {
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size()))
        return true;
    const auto& mat = model.materials[materialIndex];
    for (int i = 0; i < 3 && i < static_cast<int>(mat.emissiveFactor.size()); ++i)
        prim.emissiveFactor[i] = static_cast<float>(mat.emissiveFactor[i]);
    if (!extractTextureRGBA(model, mat.emissiveTexture, prim.emissiveRGBA,
                            prim.emissiveWidth, prim.emissiveHeight, outError))
        return false;
    prim.hasEmissiveTex = !prim.emissiveRGBA.empty();
    return true;
}

// #11：把材质各 textureInfo.texCoord 汇总成 GPU 位标志（照 gtsr-ref 官方口径：
// 每个 textureInfo 带的 texCoord 决定该贴图采样哪套 UV）。缺省 0 → uv0 保形。
// 扩展贴图（clearcoat/specular/aniso/volume/iridescence）在 extensions Value 里。
void extractTexCoordBits(const Model& model, int materialIndex, PrimitiveMesh& prim) {
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size()))
        return;
    const auto& mat = model.materials[materialIndex];
    unsigned bits = 0u;
    // glTF core 五张：TextureInfo 结构直接带 texCoord
    setUvBit(bits, UVBIT_BASECOLOR, texCoordSet(mat.pbrMetallicRoughness.baseColorTexture.texCoord));
    setUvBit(bits, UVBIT_MR,        texCoordSet(mat.pbrMetallicRoughness.metallicRoughnessTexture.texCoord));
    setUvBit(bits, UVBIT_NORMAL,    texCoordSet(mat.normalTexture.texCoord));
    setUvBit(bits, UVBIT_OCCL,      texCoordSet(mat.occlusionTexture.texCoord));
    setUvBit(bits, UVBIT_EMISSIVE,  texCoordSet(mat.emissiveTexture.texCoord));
    // 扩展贴图：从 extensions 的 Value 对象取子字段 texCoord
    auto extTexCoord = [&](const char* extName, const char* texName) -> int {
        auto it = mat.extensions.find(extName);
        if (it == mat.extensions.end() || !it->second.IsObject() || !it->second.Has(texName))
            return 0;
        return texCoordSet(it->second.Get(texName), "texCoord");
    };
    setUvBit(bits, UVBIT_CC,        extTexCoord("KHR_materials_clearcoat", "clearcoatTexture"));
    setUvBit(bits, UVBIT_CCNORMAL,  extTexCoord("KHR_materials_clearcoat", "clearcoatNormalTexture"));
    setUvBit(bits, UVBIT_SPEC,      extTexCoord("KHR_materials_specular", "specularTexture"));
    setUvBit(bits, UVBIT_SPECCOLOR, extTexCoord("KHR_materials_specular", "specularColorTexture"));
    setUvBit(bits, UVBIT_ANISO,     extTexCoord("KHR_materials_anisotropy", "anisotropyTexture"));
    setUvBit(bits, UVBIT_THICKNESS, extTexCoord("KHR_materials_volume", "thicknessTexture"));
    setUvBit(bits, UVBIT_IRID,      extTexCoord("KHR_materials_iridescence", "iridescenceTexture"));
    setUvBit(bits, UVBIT_IRIDTHICK, extTexCoord("KHR_materials_iridescence", "iridescenceThicknessTexture"));
    prim.texCoordBits = bits;
}

// ---- 场景图遍历：把世界变换烘进每个 primitive 的顶点 ----

bool visitNode(const Model& model, int nodeIndex, const Mat4& parentWorld,
               SceneMeshData& out, std::string& outError, int depth) {
    if (nodeIndex < 0 || nodeIndex >= static_cast<int>(model.nodes.size())) {
        outError = "glTF node index out of range"; return false;
    }
    if (depth > 256) { outError = "glTF node graph too deep (cycle?)"; return false; }
    const auto& node = model.nodes[nodeIndex];
    const Mat4 world = matMultiply(parentWorld, nodeLocalMatrix(node));

    if (node.mesh >= 0 && node.mesh < static_cast<int>(model.meshes.size())) {
        const auto& mesh = model.meshes[node.mesh];
        const bool bake = !matrixIsIdentity(world);
        for (size_t p = 0; p < mesh.primitives.size(); ++p) {
            const auto& primGltf = mesh.primitives[p];
            if (primGltf.mode != 4 /* TRIANGLES */) continue;

            PrimitiveMesh prim;
            prim.name = mesh.name.empty()
                ? "mesh#" + std::to_string(node.mesh) + "#" + std::to_string(p)
                : mesh.name + "#" + std::to_string(p);

            auto attr = [&primGltf](const char* name) {
                auto it = primGltf.attributes.find(name);
                return it == primGltf.attributes.end() ? -1 : it->second;
            };
            std::vector<float> positions, normals, uvs, uvs1;
            if (!readFloatAccessor(model, attr("POSITION"), 3, positions, outError))
                return false;
            const size_t vertexCount = positions.size() / 3;
            // NORMAL / TEXCOORD_0 / TEXCOORD_1 可选：先判属性存在再读，缺失补零；
            // 存在但读失败（类型 / 越界）才是真错误。
            const bool hasNormals = attr("NORMAL") >= 0;
            const bool hasUvs = attr("TEXCOORD_0") >= 0;
            const bool hasUvs1 = attr("TEXCOORD_1") >= 0;   // #11
            if (hasNormals && !readFloatAccessor(model, attr("NORMAL"), 3, normals, outError))
                return false;
            if (hasUvs && !readFloatAccessor(model, attr("TEXCOORD_0"), 2, uvs, outError))
                return false;
            if (hasUvs1 && !readFloatAccessor(model, attr("TEXCOORD_1"), 2, uvs1, outError))
                return false;
            if (hasNormals && normals.size() / 3 != vertexCount) {
                outError = prim.name + ": NORMAL count disagrees with POSITION"; return false;
            }
            if (hasUvs && uvs.size() / 2 != vertexCount) {
                outError = prim.name + ": TEXCOORD_0 count disagrees with POSITION"; return false;
            }
            if (hasUvs1 && uvs1.size() / 2 != vertexCount) {
                outError = prim.name + ": TEXCOORD_1 count disagrees with POSITION"; return false;
            }

            prim.vertices.resize(vertexCount);
            for (size_t i = 0; i < vertexCount; ++i) {
                MeshVertex& v = prim.vertices[i];
                v.pos[0] = positions[i * 3]; v.pos[1] = positions[i * 3 + 1];
                v.pos[2] = positions[i * 3 + 2];
                if (hasNormals) {
                    v.normal[0] = normals[i * 3]; v.normal[1] = normals[i * 3 + 1];
                    v.normal[2] = normals[i * 3 + 2];
                } else { v.normal[0] = v.normal[1] = v.normal[2] = 0.0f; }
                if (hasUvs) {
                    v.uv[0] = uvs[i * 2]; v.uv[1] = uvs[i * 2 + 1];
                } else { v.uv[0] = v.uv[1] = 0.0f; }
                if (hasUvs1) {   // #11
                    v.uv1[0] = uvs1[i * 2]; v.uv1[1] = uvs1[i * 2 + 1];
                } else { v.uv1[0] = v.uv1[1] = 0.0f; }
                if (bake) {
                    transformPoint(world, v.pos);
                    if (hasNormals) transformNormal(world, v.normal);
                }
            }
            if (!readIndices(model, primGltf.indices, prim.indices, outError)) return false;
            // A21-BISECT（2026-12-12）：sqrt 块临时注释定位 s1-nmesh SEGFAULT。
            // for (int c = 0; c < 3; ++c) {
            //     prim.volumeModelScale[c] = std::sqrt(
            //         world.m[c * 4 + 0] * world.m[c * 4 + 0] +
            //         world.m[c * 4 + 1] * world.m[c * 4 + 1] +
            //         world.m[c * 4 + 2] * world.m[c * 4 + 2]);
            // }
            if (!extractBaseColor(model, primGltf.material, prim, outError)) return false;
            if (!extractMetallicRoughness(model, primGltf.material, prim, outError)) return false;
            if (!extractNormal(model, primGltf.material, prim, outError)) return false;
            if (!extractClearcoat(model, primGltf.material, prim, outError)) return false;
            if (!extractSheen(model, primGltf.material, prim, outError)) return false;
            if (!extractSpecular(model, primGltf.material, prim, outError)) return false;
            if (!extractTransmission(model, primGltf.material, prim, outError)) return false;
            if (!extractAnisotropy(model, primGltf.material, prim, outError)) return false;
            if (!extractVolume(model, primGltf.material, prim, outError)) return false;
            if (!extractEmissiveStrength(model, primGltf.material, prim, outError)) return false;
            if (!extractIridescence(model, primGltf.material, prim, outError)) return false;
            if (!extractIor(model, primGltf.material, prim, outError)) return false;
            // Babylon 对齐：doubleSided → backFaceCulling=false（PBRMaterial
            // doubleSided setter 原文：_twoSidedLighting=e; backFaceCulling=!e）
            // + TWOSIDEDLIGHTING define（背面法线翻向观察者）。spec 缺省 false。
            if (primGltf.material >= 0 &&
                primGltf.material < static_cast<int>(model.materials.size()))
                prim.doubleSided = model.materials[primGltf.material].doubleSided;
            if (!extractOcclusion(model, primGltf.material, prim, outError)) return false;
            if (!extractEmissive(model, primGltf.material, prim, outError)) return false;
            extractTexCoordBits(model, primGltf.material, prim);   // #11
            out.meshes.push_back(std::move(prim));
        }
    }

    for (int child : node.children)
        if (!visitNode(model, child, world, out, outError, depth + 1)) return false;
    return true;
}

} // namespace

// M-EXT1：KHR_lights_punctual 资产方向灯提取（官方 sample viewer usePunctual
// 缺省 true——资产灯是官方口径照明的一部分）。只取 directional（点光/聚光
// 不在模型链光照模型内，遇到跳过不改写）。方向 = 灯 node 局部 -Z 轴（glTF
// spec 口径），换算成「指向光源」约定存 dirW；旋转用 node.rotation 四元数
// （资产灯均为无父变换根节点，matrix/scale 变体暂不支持——遇到按无旋转处理）。
static void extractPunctualLight(const Model& gltf, SceneMeshData& out) {
    for (const auto& node : gltf.nodes) {
        auto lit = node.extensions.find("KHR_lights_punctual");
        if (lit == node.extensions.end()) continue;
        if (!lit->second.Has("light") || !lit->second.Get("light").IsNumber())
            continue;
        const int lightIndex =
            static_cast<int>(lit->second.Get("light").GetNumberAsDouble());
        if (lightIndex < 0 || lightIndex >= static_cast<int>(gltf.lights.size()))
            continue;
        const auto& light = gltf.lights[lightIndex];
        if (light.type != "directional") continue;
        if (light.color.size() >= 3) {
            out.punctualColor[0] = static_cast<float>(light.color[0]);
            out.punctualColor[1] = static_cast<float>(light.color[1]);
            out.punctualColor[2] = static_cast<float>(light.color[2]);
        }
        out.punctualIntensity = static_cast<float>(light.intensity);
        // travel = q·(0,0,-1)·q⁻¹（R(q) 第三列取负项）；dirTo = -travel（指向光源）。
        // R(q) 列主序第三列 = (2(xz+wy), 2(yz-wx), 1-2(x²+y²))，v=(0,0,-1) 时
        // travel = -该列 → dirTo = 该列。恒等 q=(0,0,0,1) → dirTo=(0,0,1) ✓。
        double x = 0.0, y = 0.0, z = 0.0, w = 1.0;
        if (node.rotation.size() >= 4) {
            x = node.rotation[0]; y = node.rotation[1];
            z = node.rotation[2]; w = node.rotation[3];
        }
        out.punctualDirW[0] = static_cast<float>(2.0 * (x * z + w * y));
        out.punctualDirW[1] = static_cast<float>(2.0 * (y * z - w * x));
        out.punctualDirW[2] = static_cast<float>(1.0 - 2.0 * (x * x + y * y));
        out.hasPunctualLight = true;
        return;   // 单灯资产口径：取首个 directional
    }
}

bool loadGltfScene(const char* path, SceneMeshData& out, std::string& outError) {
    out.meshes.clear();
    tinygltf::Model gltf;
    tinygltf::TinyGLTF loader;
    std::string err, warn;

    // 按扩展名选 loader：.glb 二进制，其余当 ASCII（tinygltf 会报具体错）。
    const std::string p = path ? path : "";
    const bool binary = p.size() >= 4 && p.compare(p.size() - 4, 4, ".glb") == 0;
    const bool ok = binary
        ? loader.LoadBinaryFromFile(&gltf, &err, &warn, p.c_str())
        : loader.LoadASCIIFromFile(&gltf, &err, &warn, p.c_str());
    if (!ok) {
        outError = "glTF load (" + p + ") failed: " + err;
        return false;
    }
    if (!warn.empty()) outError = "glTF warning: " + warn;   // 警告不阻断，交给调用方提示

    // vendored tinygltf 是老版本：默认场景字段叫 defaultScene，不是新版的 scene。
    int sceneIndex = gltf.defaultScene >= 0 && gltf.defaultScene < static_cast<int>(gltf.scenes.size())
        ? gltf.defaultScene : (gltf.scenes.empty() ? -1 : 0);
    if (sceneIndex < 0) { outError = "glTF file has no scene"; return false; }

    const Mat4 identity = matIdentity();
    for (int nodeIndex : gltf.scenes[sceneIndex].nodes)
        if (!visitNode(gltf, nodeIndex, identity, out, outError, 0)) return false;
    extractPunctualLight(gltf, out);   // M-EXT1：资产方向灯（官方 usePunctual 缺省 true）
    return true;
}

} // namespace nl::core
