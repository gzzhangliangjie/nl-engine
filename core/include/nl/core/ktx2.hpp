#pragma once

// M-RG1：KTX2 只读解析（nl/core 纯 CPU 层，零图形 API、零第三方类型）。
//
// 口径（2026-11-26 用户拍板，见 docs/ABSORB-PLAN.md Q5 / M-RG1 任务书；
// M-TOOL2 2026-11-27 扩 cubemap + Zstd 超压缩，用户拍板方案 A）：
//   - 只解析 Khronos KTX2 容器里 **GPU 原生块压缩** 的 2D/cubemap 纹理：
//     vkFormat = 145 (VK_FORMAT_BC7_UNORM_BLOCK) / 146 (..._SRGB_BLOCK)。
//   - supercompressionScheme = 0（无）或 2（Zstd，vendored decode-only
//     单文件解压器 thirdparty/zstd）；BasisU（scheme=1）明确报错不引入
//     转码库。3D volume / 多 layer 拒绝。
//   - cubemap = faceCount 6（KTX2 spec：每 level 6 面顺排）；faceCount
//     其他值（>6 或 0）拒绝。
//   - 运行时零解码：BC7 块字节原样交渲染侧 writeTexture 上传（Zstd 在
//     parse 内即解压，产出仍是 BC7 原始块），由 GPU 硬件解 BC7。
//
// 格式来源 = Khronos KTX File Format Specification（KTX2 identifier + header +
// level index），随 vendored 契约见 thirdparty/ktx-format/VENDOR.md；
// zstd 解压来源见 thirdparty/zstd/VENDOR.md。
// 公开面只有 POD + std 类型，消费方（renderer / viewer / 工具）不接触任何
// 第三方头；const-correct，输入是 (pointer,size) 而非文件路径，便于内存资产。

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace nl::core::ktx2 {

// 支持的最小子集：2D（faceCount=1）或 cubemap（faceCount=6）BC7，≤1 layer，
// 1..N 级 mip，无超压缩或 Zstd 超压缩（parse 内已解压）。
struct Image {
    std::uint32_t width  = 0;
    std::uint32_t height = 0;
    bool          srgb   = false;      // vkFormat=146 → true
    std::uint32_t mipCount = 0;
    std::uint32_t faceCount = 1;       // 1 = 2D；6 = cubemap（face0..face5 顺排）
    // 逐级原始 BC7 字节。levels[m] 长度 = faceCount × ceil(w_m/4)×ceil(h_m/4)×16，
    // 面顺排（face i 起始 = i × 单面字节数）；单面时与 M-RG1 契约逐字节兼容。
    // levels[0] 是最大 mip；空 vector 表示解析失败（成功时每级必非空）。
    std::vector<std::vector<std::uint8_t>> levels;
};

// 从内存中的 KTX2 字节解析。成功 true + out 填充；失败 false + outError 写明原因
// （identifier / 不支持的 vkFormat / 超压缩 / 越界 level offset / mip 尺寸不符）。
bool parse(const std::uint8_t* bytes, std::size_t size, Image& out, std::string& outError);

// 读文件 + parse（供 viewer --ktx2 / 工具卡消费）。
bool loadFile(const char* path, Image& out, std::string& outError);

// 无 GPU 自检：合成最小 KTX2 字节（2x2 BC7 = 1 个 16B block）+ 负向用例，
// 供 viewer --selftest 调用。
bool selfTest();

} // namespace nl::core::ktx2
