#pragma once
// M-IBL0：Radiance RGBE (.hdr) 只读解码 —— IBL 环境贴图入口格式（拍板：
// equirect 2D 全程，docs/IBL-PLAN.md）。纯 stdlib（内存流解析，零 IO/图形
// 符号），nl_core 静态库成员（ktx2.cpp 同款归属先例）。
//
// 数据口径：输出线性 RGB（RGBE 的 2^e 还原本就线性，无 sRGB 语义），
// 行主序自顶向下（-Y 起始头）；不支持的朝向头（+Y/-X 等）显式拒收。
#include <cstdint>
#include <string>
#include <vector>

namespace nl::core {

struct EnvHDR {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<float> rgb;   // size = width*height*3，线性，行主序自顶向下

    // ---- IBL 链参数自描述（2026-11-29 Babylon 对齐拍板：参数跟资产走，禁 CLI 旗标）----
    // 源头 = Babylon .env 头 JSON（specular.lodGenerationScale + mipmaps 数量），
    // studioenv2hdr.py 转换时写进 HDR 头注释行：#?NL-IBL babylon lodGenScale=<f> mips=<n>
    // 缺省（无此行）= glTF-Sample-Renderer 官方链（5 级 l/4，lod=r·4），全部既有资产保形。
    bool           iblBabylon = false;     // true = Babylon PMREM 口径
    float          iblLodGenScale = 0.8f;  // .env specular.lodGenerationScale（Babylon 缺省 0.8）
    std::uint32_t  iblMipCount = 9;        // PMREM 级数（Babylon .env 9 级；gltf 官方 6 级）
};

// 解析 Radiance #?RADIANCE 文件（FORMAT=32-bit_rle_rgbe + -Y H +X W 头 +
// RLE/平铺扫描线混合）。失败返回 false 且 outError 带原因（格式/朝向/截断）。
bool decodeHdrRGBE(const char* path, EnvHDR& out, std::string& outError);

// 简单 2:1 盒滤波下采样（w,h → w/2,h/2；奇数维向下取整丢弃末行/列）。
// M-IBL0 CPU 侧 4K→2K 上传降载用（IBL prefilter 后频宽不依赖源 4K）。
void downsampleRGB2x(const std::vector<float>& src, std::uint32_t w, std::uint32_t h,
                     std::vector<float>& dst);

// IEEE754 binary32 → binary16（bit 级舍入到最近偶数，writeTexture RGBA16F
// 上传前 CPU 转换；RGBA16F 纹理无 CPU 侧半精度构造器）。
std::uint16_t floatToHalf(float v);

} // namespace nl::core
