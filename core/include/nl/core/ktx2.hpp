#pragma once

// M-RG1：KTX2 只读解析（nl/core 纯 CPU 层，零图形 API、零第三方类型）。
//
// 口径（2026-11-26 用户拍板，见 docs/ABSORB-PLAN.md Q5 / M-RG1 任务书）：
//   - 只解析 Khronos KTX2 容器里 **GPU 原生块压缩** 的 2D 纹理：
//     vkFormat = 145 (VK_FORMAT_BC7_UNORM_BLOCK) / 146 (..._SRGB_BLOCK)。
//   - 运行时零解码：levelIndex 指向的字节块原样交渲染侧 writeTexture 上传，
//     由 GPU 硬件解 BC7（DX12 FL11_0+ / Vulkan textureCompressionBC 均原生支持）。
//   - supercompressionScheme != 0（Zstd=2 / BasisU 等）明确报错，不擅自引入
//     解压/转码库；cubemap / 3D volume / 多 layer 同样拒绝，留后续里程碑。
//
// 格式来源 = Khronos KTX File Format Specification（KTX2 identifier + header +
// level index），随 vendored 契约见 thirdparty/ktx-format/VENDOR.md。
// 公开面只有 POD + std 类型，消费方（renderer / viewer / 工具）不接触任何
// 第三方头；const-correct，输入是 (pointer,size) 而非文件路径，便于内存资产。

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace nl::core::ktx2 {

// 支持的最小子集：2D BC7，单 array layer，1..N 级 mip，无超压缩。
struct Image {
    std::uint32_t width  = 0;
    std::uint32_t height = 0;
    bool          srgb   = false;      // vkFormat=146 → true
    std::uint32_t mipCount = 0;
    // 逐级原始 BC7 字节（block 已按 4x4 排列，长度 = ceil(w/4)*ceil(h/4)*16）。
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
