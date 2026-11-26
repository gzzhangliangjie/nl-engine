#include "nl/core/ktx2.hpp"

// M-RG1：KTX2 容器只读解析。只认 GPU 原生 BC7 2D、无超压缩的最小子集；
// 其余（zstd / BasisU / cubemap / 3D / 多 layer）明确报错，不猜、不静默降级。
// 格式常量取自 Khronos KTX2 spec + vendored KTX-Software vkformat_enum.h
// （VK_FORMAT_BC7_UNORM_BLOCK = 145 / _SRGB_BLOCK = 146）。

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>

namespace nl::core::ktx2 {
namespace {

constexpr std::uint32_t kVkFormatBc7Unorm = 145u;
constexpr std::uint32_t kVkFormatBc7Srgb  = 146u;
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
    if (depth != 0 || faceCount != 1 || layerCount > 1)
        return fail(err, "ktx2: only 2D single-face single-layer supported");
    if (scheme != 0)
        return fail(err, "ktx2: supercompression not supported (runtime BC7 upload only)");
    if (levelCount == 0 || levelCount > 32)
        return fail(err, "ktx2: bad levelCount");

    const std::size_t indexBytes = static_cast<std::size_t>(levelCount) * kLevelIndexSize;
    if (size < kHeaderSize + indexBytes)
        return fail(err, "ktx2: buffer truncated at level index");

    out.width  = width;
    out.height = height;
    out.srgb   = (vkFormat == kVkFormatBc7Srgb);
    out.mipCount = levelCount;
    out.levels.resize(levelCount);

    for (std::uint32_t m = 0; m < levelCount; ++m) {
        const std::uint8_t* entry = bytes + kHeaderSize + m * kLevelIndexSize;
        const std::uint64_t byteOffset = readU64(entry);
        const std::uint64_t byteLength = readU64(entry + 8);
        const std::uint64_t rawLength  = readU64(entry + 16);
        if (rawLength != byteLength)
            return fail(err, "ktx2: uncompressed length mismatch (supercompression = 0 expected)");
        if (byteOffset > size || byteLength > size - byteOffset)
            return fail(err, "ktx2: level byte range out of bounds");

        const std::uint32_t mw = std::max(1u, width  >> m);
        const std::uint32_t mh = std::max(1u, height >> m);
        const std::size_t blocks = ((mw + 3u) / 4u) * ((mh + 3u) / 4u);
        const std::size_t expected = blocks * 16u;   // BC7 = 128 bit / 4x4 block
        if (byteLength != expected)
            return fail(err, "ktx2: level size does not match BC7 block layout");
        out.levels[m].assign(bytes + byteOffset, bytes + byteOffset + byteLength);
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
    auto put32 = [&](std::size_t off, std::uint32_t v) {
        std::memcpy(buf.data() + off, &v, sizeof(v));
    };
    auto put64 = [&](std::size_t off, std::uint64_t v) {
        std::memcpy(buf.data() + off, &v, sizeof(v));
    };
    put32(12, kVkFormatBc7Unorm);
    put32(16, 1);
    put32(20, 2); put32(24, 2);
    put32(32, 0); put32(36, 1);
    put32(40, 1); put32(44, 0);
    put64(80, 104); put64(88, 16); put64(96, 16);
    for (std::size_t i = 104; i < 120; ++i) buf[i] = static_cast<std::uint8_t>(i);

    Image img;
    std::string err;
    if (!parse(buf.data(), buf.size(), img, err)) return false;
    if (img.width != 2 || img.height != 2 || img.srgb || img.mipCount != 1) return false;
    if (img.levels.size() != 1 || img.levels[0].size() != 16) return false;
    if (img.levels[0].front() != 104 || img.levels[0].back() != 119) return false;

    // 负向：srgb 变体、坏 identifier、超压缩、错尺寸全都得拒。
    put32(12, kVkFormatBc7Srgb);
    if (!parse(buf.data(), buf.size(), img, err) || !img.srgb) return false;
    buf[0] = 0;
    if (parse(buf.data(), buf.size(), img, err)) return false;
    buf[0] = kIdentifier[0];
    put32(44, 2);
    if (parse(buf.data(), buf.size(), img, err)) return false;
    put32(44, 0);
    put64(88, 32);
    if (parse(buf.data(), buf.size(), img, err)) return false;
    return true;
}

} // namespace nl::core::ktx2
