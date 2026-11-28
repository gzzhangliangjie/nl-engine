#include "nl/core/ktx2.hpp"

// M-RG1：KTX2 容器只读解析。只认 GPU 原生 BC7 的 2D/cubemap 子集；
// 其余（BasisU / 3D / 多 layer / 奇异 faceCount）明确报错，不猜、不静默降级。
// M-TOOL2（2026-11-27）：扩 supercompressionScheme=2（Zstd）与 faceCount=6
// （cubemap）；zstd 用 vendored decode-only 单文件解压器（thirdparty/zstd/
// VENDOR.md），parse 内即解压——产出恒为 BC7 原始块，渲染侧仍零解码。
// 格式常量取自 Khronos KTX2 spec + vendored KTX-Software vkformat_enum.h
// （VK_FORMAT_BC7_UNORM_BLOCK = 145 / _SRGB_BLOCK = 146）。

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>

#include <zstd.h>

namespace nl::core::ktx2 {
namespace {

constexpr std::uint32_t kVkFormatBc7Unorm = 145u;
constexpr std::uint32_t kVkFormatBc7Srgb  = 146u;
constexpr std::uint32_t kSchemeNone       = 0u;
constexpr std::uint32_t kSchemeZstd       = 2u;
constexpr std::size_t   kHeaderSize       = 80u;   // identifier(12) + 68B fields
constexpr std::size_t   kLevelIndexSize   = 24u;   // 3 x uint64 per level

const std::array<std::uint8_t, 12> kIdentifier = {
    0xAB, 'K', 'T', 'X', ' ', '2', '0', 0xBB, 0x0D, 0x0A, 0x1A, 0x0A
};

std::uint32_t readU32(const std::uint8_t* p) {
    std::uint32_t v;
    std::memcpy(&v, p, sizeof(v));  // KTX2 全 little-endian；本机 x64 同序
    return v;
}

std::uint64_t readU64(const std::uint8_t* p) {
    std::uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

bool fail(std::string& err, const std::string& msg) { err = msg; return false; }

// 单 level 的 BC7 总字节 = faceCount × 单面块字节（M-TOOL2：cube 面 0..5 顺排）。
std::size_t levelBytes(std::uint32_t width, std::uint32_t height,
                       std::uint32_t mip, std::uint32_t faces) {
    const std::uint32_t mw = std::max(1u, width  >> mip);
    const std::uint32_t mh = std::max(1u, height >> mip);
    const std::size_t blocks = (static_cast<std::size_t>((mw + 3u) / 4u)) *
                               (static_cast<std::size_t>((mh + 3u) / 4u));
    return blocks * 16u * faces;   // BC7 = 128 bit / 4x4 block
}

// zstd 单级解压（M-TOOL2）：校验帧内容大小与 KTX2 levelIndex 的
// uncompressedByteLength 一致，解压结果长度严格相等才放行。
bool zstdDecompressLevel(const std::uint8_t* src, std::size_t srcSize,
                         std::uint64_t uncompressedByteLength, std::size_t expected,
                         std::vector<std::uint8_t>& out, std::string& err) {
    if (uncompressedByteLength != expected)
        return fail(err, "ktx2: zstd level uncompressedByteLength != BC7 block layout");
    const unsigned long long n = ZSTD_getFrameContentSize(src, srcSize);
    if (n == ZSTD_CONTENTSIZE_ERROR || n == ZSTD_CONTENTSIZE_UNKNOWN)
        return fail(err, "ktx2: zstd level is not a valid frame (or content size unknown)");
    if (n != expected)
        return fail(err, "ktx2: zstd frame content size != BC7 block layout");
    out.resize(static_cast<std::size_t>(n));
    const std::size_t rc = ZSTD_decompress(out.data(), out.size(), src, srcSize);
    if (ZSTD_isError(rc))
        return fail(err, std::string("ktx2: zstd decompress failed: ") + ZSTD_getErrorName(rc));
    if (rc != out.size())
        return fail(err, "ktx2: zstd decompress short output");
    return true;
}

} // namespace

bool parse(const std::uint8_t* bytes, std::size_t size, Image& out, std::string& err) {
    out = Image{};
    err.clear();
    if (!bytes || size < kHeaderSize + kLevelIndexSize)
        return fail(err, "ktx2: buffer too small for header + level index");
    if (!std::equal(kIdentifier.begin(), kIdentifier.end(), bytes))
        return fail(err, "ktx2: bad identifier (not a KTX2 file)");

    const std::uint32_t vkFormat   = readU32(bytes + 12);
    const std::uint32_t typeSize   = readU32(bytes + 16);
    const std::uint32_t width      = readU32(bytes + 20);
    const std::uint32_t height     = readU32(bytes + 24);
    const std::uint32_t depth      = readU32(bytes + 28);
    const std::uint32_t layerCount = readU32(bytes + 32);
    const std::uint32_t faceCount  = readU32(bytes + 36);
    const std::uint32_t levelCount = readU32(bytes + 40);
    const std::uint32_t scheme     = readU32(bytes + 44);

    if (vkFormat != kVkFormatBc7Unorm && vkFormat != kVkFormatBc7Srgb)
        return fail(err, "ktx2: vkFormat is not BC7_UNORM/BC7_SRGB (145/146)");
    if (typeSize != 1) return fail(err, "ktx2: BC7 requires typeSize = 1");
    if (width == 0 || height == 0) return fail(err, "ktx2: zero width/height");
    if (depth != 0 || layerCount > 1)
        return fail(err, "ktx2: 3D volume / multi-layer not supported");
    if (faceCount != 1 && faceCount != 6)
        return fail(err, "ktx2: only single-face 2D or 6-face cubemap supported");
    if (scheme != kSchemeNone && scheme != kSchemeZstd)
        return fail(err, "ktx2: supercompression scheme not supported (BasisU etc.)");
    if (levelCount == 0 || levelCount > 32)
        return fail(err, "ktx2: bad levelCount");

    const std::size_t indexBytes = static_cast<std::size_t>(levelCount) * kLevelIndexSize;
    if (size < kHeaderSize + indexBytes)
        return fail(err, "ktx2: buffer truncated at level index");

    out.width     = width;
    out.height    = height;
    out.srgb      = (vkFormat == kVkFormatBc7Srgb);
    out.mipCount  = levelCount;
    out.faceCount = faceCount;
    out.levels.resize(levelCount);

    for (std::uint32_t m = 0; m < levelCount; ++m) {
        const std::uint8_t* entry = bytes + kHeaderSize + m * kLevelIndexSize;
        const std::uint64_t byteOffset = readU64(entry);
        const std::uint64_t byteLength = readU64(entry + 8);
        const std::uint64_t rawLength  = readU64(entry + 16);
        if (byteOffset > size || byteLength > size - byteOffset)
            return fail(err, "ktx2: level byte range out of bounds");

        const std::size_t expected =
            levelBytes(width, height, m, faceCount);
        if (scheme == kSchemeNone) {
            if (rawLength != byteLength)
                return fail(err, "ktx2: uncompressed length mismatch (scheme = 0 expected)");
            if (byteLength != expected)
                return fail(err, "ktx2: level size does not match BC7 block layout");
            out.levels[m].assign(bytes + byteOffset, bytes + byteOffset + byteLength);
        } else {
            // scheme=2（Zstd）：byteLength = 压缩流大小，rawLength = 解压后大小。
            // 解压后仍是 BC7 原始块（6 面顺排），渲染侧零解码不变。
            if (!zstdDecompressLevel(bytes + byteOffset, static_cast<std::size_t>(byteLength),
                                     rawLength, expected, out.levels[m], err))
                return false;
        }
    }
    return true;
}

bool loadFile(const char* path, Image& out, std::string& err) {
    out = Image{};
    err.clear();
    if (!path || !*path) return fail(err, "ktx2: empty path");
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return fail(err, std::string("ktx2: cannot open ") + path);
    const auto n = f.tellg();
    if (n <= 0) return fail(err, std::string("ktx2: empty file ") + path);
    std::vector<std::uint8_t> data(static_cast<std::size_t>(n));
    f.seekg(0);
    f.read(reinterpret_cast<char*>(data.data()), n);
    if (!f) return fail(err, std::string("ktx2: short read ") + path);
    return parse(data.data(), data.size(), out, err);
}

bool selfTest() {
    // 合成最小 KTX2：2x2 BC7 (1 block = 16B)，vk=145，1 level，无超压缩。
    std::array<std::uint8_t, 80 + 24 + 16> buf{};
    std::copy(kIdentifier.begin(), kIdentifier.end(), buf.begin());
    // 基址显式传入（坑：闭包捕获单一数组会令后续第二张卡的写全部落错数组）。
    auto put32 = [](void* base, std::size_t off, std::uint32_t v) {
        std::memcpy(static_cast<std::uint8_t*>(base) + off, &v, sizeof(v));
    };
    auto put64 = [](void* base, std::size_t off, std::uint64_t v) {
        std::memcpy(static_cast<std::uint8_t*>(base) + off, &v, sizeof(v));
    };
    auto id = [](void* base) {
        std::memcpy(base, kIdentifier.data(), kIdentifier.size());
    };
    id(buf.data());
    put32(buf.data(), 12, kVkFormatBc7Unorm);
    put32(buf.data(), 16, 1);
    put32(buf.data(), 20, 2); put32(buf.data(), 24, 2);
    put32(buf.data(), 32, 0); put32(buf.data(), 36, 1);
    put32(buf.data(), 40, 1); put32(buf.data(), 44, 0);
    put64(buf.data(), 80, 104); put64(buf.data(), 88, 16); put64(buf.data(), 96, 16);
    for (std::size_t i = 104; i < 120; ++i) buf[i] = static_cast<std::uint8_t>(i);

    Image img;
    std::string err;
    if (!parse(buf.data(), buf.size(), img, err)) return false;
    if (img.width != 2 || img.height != 2 || img.srgb || img.mipCount != 1) return false;
    if (img.faceCount != 1) return false;
    if (img.levels.size() != 1 || img.levels[0].size() != 16) return false;
    if (img.levels[0].front() != 104 || img.levels[0].back() != 119) return false;

    // 负向：srgb 变体、坏 identifier、奇异 faceCount、非 zstd 超压缩全得拒。
    put32(buf.data(), 12, kVkFormatBc7Srgb);
    if (!parse(buf.data(), buf.size(), img, err) || !img.srgb) return false;
    buf[0] = 0;
    if (parse(buf.data(), buf.size(), img, err)) return false;
    buf[0] = kIdentifier[0];
    put32(buf.data(), 36, 3);
    if (parse(buf.data(), buf.size(), img, err)) return false;
    put32(buf.data(), 36, 1);
    put32(buf.data(), 44, 2);   // scheme=2 但 level 数据不是合法 zstd 帧 → 必拒
    if (parse(buf.data(), buf.size(), img, err)) return false;
    put32(buf.data(), 44, 0);
    put64(buf.data(), 88, 32);
    if (parse(buf.data(), buf.size(), img, err)) return false;
    put64(buf.data(), 88, 16);

    // M-TOOL2 正向：4x4 cubemap（6 面 × 1 block = 96B/level）+ zstd 超压缩。
    // zstd 流手工合成 = 最小 raw block 帧：
    //   magic(4) 28 B5 2F FD | FHD(1) 0x20（Single_Segment，FCS_flag=00）
    //   | FCS(1) 0x60（坑：Single_Segment=1 时 FCS_flag=00 仍是 1 字节内容大小）
    //   | block header(3 LE) last=1 type=Raw size=96 → (96<<3)|1 = 769
    //   | 96 字节字面量。
    constexpr std::size_t kPayload = 96;
    constexpr std::size_t kFrame   = 4 + 1 + 1 + 3 + kPayload;   // 105
    std::array<std::uint8_t, 80 + 24 + kFrame> cube{};
    id(cube.data());
    put32(cube.data(), 12, kVkFormatBc7Srgb);
    put32(cube.data(), 16, 1);
    put32(cube.data(), 20, 4); put32(cube.data(), 24, 4);
    put32(cube.data(), 32, 0); put32(cube.data(), 36, 6);
    put32(cube.data(), 40, 1); put32(cube.data(), 44, kSchemeZstd);
    put64(cube.data(), 80, 104); put64(cube.data(), 88, kFrame); put64(cube.data(), 96, kPayload);
    cube[104] = 0x28; cube[105] = 0xB5; cube[106] = 0x2F; cube[107] = 0xFD;
    cube[108] = 0x20;                    // FHD: Single_Segment=1, 其余 0
    cube[109] = 0x60;                    // FCS: 96（单段必填 1 字节）
    cube[110] = 0x01; cube[111] = 0x03; cube[112] = 0x00;   // block header LE
    for (std::size_t i = 0; i < kPayload; ++i)
        cube[113 + i] = static_cast<std::uint8_t>(i * 7 + 1);
    if (!parse(cube.data(), cube.size(), img, err)) return false;
    if (img.faceCount != 6 || img.mipCount != 1 || !img.srgb) return false;
    if (img.levels.size() != 1 || img.levels[0].size() != kPayload) return false;
    if (img.levels[0][0] != 1 || img.levels[0][kPayload - 1] !=
        static_cast<std::uint8_t>((kPayload - 1) * 7 + 1)) return false;

    // 负向：faceCount=6 但 rawLength 谎报 → 拒。
    put64(cube.data(), 96, kPayload + 1);
    if (parse(cube.data(), cube.size(), img, err)) return false;
    return true;
}

} // namespace nl::core::ktx2
