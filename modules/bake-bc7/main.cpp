// ---- M-TOOL0：bake-bc7 —— BC7 离线烘焙 CLI（tools 轨，feat/tools） ----
//
// 输入 PNG/TGA（stb_image 解码，8bit RGBA）-> 生成 mip 链（box filter）->
// CPU 编码 BC7（vendored thirdparty/bc7enc_rdo）-> 写 .ktx2（scheme=0，
// levelIndex 按 thirdparty/ktx-format/VENDOR.md 契约）。
//
// 闭环：写出前后用 nl::core::ktx2::parse()（M-RG1 读端，nl_core）回读校验，
// 写读互证防格式漂移。写出后每级字节必须与编码产物逐字节一致。
//
// 退出码对齐仓内工具约定：0=PASS / 1=失败（IO/编码/校验）/ 2=用法错误。
// 零图形 API、不依赖 renderer / viewer；只链 nl_core。
//
// DFD 常量与布局核对来源：Carrot thirdparty/KTX-Software lib/include/KHR/
// khr_df.h + external/dfdutils/createdfd.c（BC7 行：model=134、samples=1、
// channel=COLOR(0)、bits=128、bytesPlane0=16、block 4x4）。

#include <bc7enc.h>
#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

#include <nl/core/ktx2.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

// KTX2 identifier（规范原文，ktxint.h KTX2_IDENTIFIER_REF 同值）。
constexpr std::uint8_t kIdentifier[12] = {
    0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A };

constexpr std::uint32_t kVkFormatBc7Unorm = 145u;
constexpr std::uint32_t kVkFormatBc7Srgb  = 146u;
constexpr std::uint32_t kMaxMips          = 32u;

// DFD 常量（khr_df.h 权威值，不得就地杜撰）。
constexpr std::uint32_t kDfdModelBc7       = 134u;  // KHR_DF_MODEL_BC7
constexpr std::uint32_t kDfdChannelBc7Data = 0u;    // KHR_DF_CHANNEL_BC7_COLOR
constexpr std::uint32_t kDfdPrimariesBt709 = 1u;    // KHR_DF_PRIMARIES_BT709
constexpr std::uint32_t kDfdTransferLinear = 1u;    // KHR_DF_TRANSFER_LINEAR
constexpr std::uint32_t kDfdTransferSrgb   = 2u;    // KHR_DF_TRANSFER_SRGB
constexpr std::uint32_t kDfdVersionLatest  = 2u;    // KHR_DF_VERSIONNUMBER_LATEST (1.3/1.4)

// ---- mip 链（box filter 2x2，逐通道四舍五入均值，确定性） ----
std::vector<std::uint8_t> downsample2x(const std::uint8_t* src,
                                       std::uint32_t w, std::uint32_t h) {
    const std::uint32_t dw = std::max(1u, w / 2u);
    const std::uint32_t dh = std::max(1u, h / 2u);
    std::vector<std::uint8_t> dst(std::size_t(dw) * dh * 4u);
    for (std::uint32_t y = 0; y < dh; ++y) {
        for (std::uint32_t x = 0; x < dw; ++x) {
            for (int c = 0; c < 4; ++c) {
                // 2x2 求和 + 2 舍入（奇数尾行/尾列边缘重复像素）。
                const std::uint32_t x0 = x * 2u, y0 = y * 2u;
                const std::uint32_t x1 = std::min(x0 + 1u, w - 1u);
                const std::uint32_t y1 = std::min(y0 + 1u, h - 1u);
                const std::uint32_t s =
                    src[(y0 * w + x0) * 4u + c] + src[(y0 * w + x1) * 4u + c] +
                    src[(y1 * w + x0) * 4u + c] + src[(y1 * w + x1) * 4u + c];
                dst[(y * dw + x) * 4u + c] = static_cast<std::uint8_t>((s + 2u) / 4u);
            }
        }
    }
    return dst;
}

// ---- BC7 编码一张 mip（RGBA8 -> 逐 4x4 block 128bit） ----
bool encodeBc7(const std::uint8_t* rgba, std::uint32_t w, std::uint32_t h,
               std::vector<std::uint8_t>& outBlocks,
               const bc7enc_compress_block_params& params) {
    const std::size_t bw = (w + 3u) / 4u;
    const std::size_t bh = (h + 3u) / 4u;
    outBlocks.assign(bw * bh * 16u, 0);
    // 边缘 pad 到 4 倍数（bc7enc 要求块完整；pad 用最后像素重复）。
    std::vector<std::uint8_t> padded;
    const std::uint8_t* src = rgba;
    if (w % 4u || h % 4u) {
        const std::uint32_t pw = bw * 4u, ph = bh * 4u;
        padded.assign(std::size_t(pw) * ph * 4u, 0);
        for (std::uint32_t y = 0; y < ph; ++y) {
            for (std::uint32_t x = 0; x < pw; ++x) {
                const std::uint32_t sx = std::min(x, w - 1u);
                const std::uint32_t sy = std::min(y, h - 1u);
                std::memcpy(&padded[(std::size_t(y) * pw + x) * 4u],
                            &rgba[(std::size_t(sy) * w + sx) * 4u], 4u);
            }
        }
        src = padded.data();
    }
    for (std::size_t by = 0; by < bh; ++by) {
        for (std::size_t bx = 0; bx < bw; ++bx) {
            void* dst = outBlocks.data() + (by * bw + bx) * 16u;
            const void* blk = src + ((by * 4u) * std::size_t(bw) * 4u + bx * 4u) * 4u;
            // 返回值 = 「块内是否有 alpha<255 像素」，不是错误码（bc7enc.h 原文：
            // "This is not an error code - a block is always encoded."）——不能判。
            bc7enc_compress_block(dst, blk, &params);
        }
    }
    return true;
}

// ---- KTX2 容器写出（header 80B + levelIndex N*24 + DFD 44B + data） ----
std::vector<std::uint8_t> buildKtx2(std::uint32_t w, std::uint32_t h,
                                    bool srgb,
                                    const std::vector<std::vector<std::uint8_t>>& levels) {
    const std::uint32_t vkFormat = srgb ? kVkFormatBc7Srgb : kVkFormatBc7Unorm;
    const std::uint32_t levelCount = static_cast<std::uint32_t>(levels.size());
    const std::uint64_t levelIndexOffset = 80u;
    const std::uint64_t dfdOffset = levelIndexOffset + std::uint64_t(levelCount) * 24u;
    const std::uint64_t dataOffset = dfdOffset + 44u;

    std::vector<std::uint8_t> buf;
    buf.resize(std::size_t(dataOffset));
    for (const auto& lv : levels) buf.insert(buf.end(), lv.begin(), lv.end());

    auto put32 = [&](std::size_t off, std::uint32_t v) {
        std::memcpy(buf.data() + off, &v, 4u);
    };
    auto put64 = [&](std::size_t off, std::uint64_t v) {
        std::memcpy(buf.data() + off, &v, 8u);
    };

    std::memcpy(buf.data(), kIdentifier, 12u);
    put32(12, vkFormat);
    put32(16, 1u);                 // typeSize：BC7 = 1
    put32(20, w);
    put32(24, h);
    put32(28, 0u);                 // pixelDepth = 0（2D）
    put32(32, 0u);                 // layerCount = 0（单 layer）
    put32(36, 1u);                 // faceCount = 1
    put32(40, levelCount);
    put32(44, 0u);                 // supercompressionScheme = 0
    put64(48, dfdOffset);
    put64(56, 44u);                // dfdByteLength
    put64(64, 0u);                 // kvdByteOffset = 0（无 KVD）
    put64(72, 0u);                 // kvdByteLength = 0

    // levelIndex：levels[0] = 最大 mip（与读端 parse 口径一致）。
    std::uint64_t off = dataOffset;
    for (std::uint32_t m = 0; m < levelCount; ++m) {
        const std::uint64_t len = levels[m].size();
        put64(std::size_t(levelIndexOffset + m * 24u + 0u), off);
        put64(std::size_t(levelIndexOffset + m * 24u + 8u), len);
        put64(std::size_t(levelIndexOffset + m * 24u + 16u), len);  // rawLength == byteLength（scheme=0）
        off += len;
    }

    // DFD（44 字节，BC7 单 sample；布局 = khr_df.h word/shift 权威定义）。
    put32(std::size_t(dfdOffset + 0u), 44u);                      // dfdTotalSize
    put32(std::size_t(dfdOffset + 4u), 0u);                       // vendorId(0)<<0 | descriptorType(0)<<17
    put32(std::size_t(dfdOffset + 8u),
          40u | (kDfdVersionLatest << 16u));                      // blockSize 40 | version 1.3
    put32(std::size_t(dfdOffset + 12u),
          kDfdModelBc7 | (kDfdPrimariesBt709 << 8u) |
              ((srgb ? kDfdTransferSrgb : kDfdTransferLinear) << 16u) |
              (0u << 24u));                                       // model|primaries|transfer|flags
    put32(std::size_t(dfdOffset + 16u), 3u | (3u << 8u));         // texelBlockDimension 4x4x1
    put32(std::size_t(dfdOffset + 20u), 16u);                     // bytesPlane0..3 = 16,0,0,0
    put32(std::size_t(dfdOffset + 24u), 0u);                      // bytesPlane4..7 = 0
    put32(std::size_t(dfdOffset + 28u),
          (0u << 0u) | (127u << 8u) | (kDfdChannelBc7Data << 24u)); // bitOffset0 bitLength127 channel
    put32(std::size_t(dfdOffset + 32u), 0u);                      // samplePositions 全 0
    put32(std::size_t(dfdOffset + 36u), 0u);                      // lower
    put32(std::size_t(dfdOffset + 40u), 0xFFFFFFFFu);             // upper
    return buf;
}

// ---- selftest：合成纹理全链（编码->容器->读端回读）+ 两个负向用例 ----
int selftest() {
    bc7enc_compress_block_init();
    bc7enc_compress_block_params params;
    bc7enc_compress_block_params_init(&params);
    bc7enc_compress_block_params_init_linear_weights(&params);

    // 8x8 确定性梯度（含 alpha 变化，逼 alpha 路径）。
    constexpr std::uint32_t kW = 8u, kH = 8u;
    std::vector<std::uint8_t> src(std::size_t(kW) * kH * 4u);
    for (std::uint32_t y = 0; y < kH; ++y)
        for (std::uint32_t x = 0; x < kW; ++x) {
            std::uint8_t* p = &src[(std::size_t(y) * kW + x) * 4u];
            p[0] = static_cast<std::uint8_t>(x * 36u);
            p[1] = static_cast<std::uint8_t>(y * 36u);
            p[2] = static_cast<std::uint8_t>((x * 36u + y * 36u) / 2u);
            p[3] = static_cast<std::uint8_t>(255u - y * 36u);
        }

    std::vector<std::vector<std::uint8_t>> levels;
    std::vector<std::uint8_t> b0, b1;
    if (!encodeBc7(src.data(), kW, kH, b0, params)) { std::fprintf(stderr, "selftest: encode mip0 failed\n"); return 1; }
    auto half = downsample2x(src.data(), kW, kH);
    if (!encodeBc7(half.data(), kW / 2u, kH / 2u, b1, params)) { std::fprintf(stderr, "selftest: encode mip1 failed\n"); return 1; }
    levels.push_back(std::move(b0));
    levels.push_back(std::move(b1));

    // 正向：容器写出 -> 读端 parse -> 逐级字节一致（写读互证）。
    for (bool srgb : { true, false }) {
        std::vector<std::uint8_t> ktx2 = buildKtx2(kW, kH, srgb, levels);
        nl::core::ktx2::Image img;
        std::string err;
        if (!nl::core::ktx2::parse(ktx2.data(), ktx2.size(), img, err)) {
            std::fprintf(stderr, "selftest: parse(%s) failed: %s\n", srgb ? "srgb" : "linear", err.c_str());
            return 1;
        }
        if (img.width != kW || img.height != kH || img.srgb != srgb || img.mipCount != 2u) {
            std::fprintf(stderr, "selftest: header mismatch (%s)\n", srgb ? "srgb" : "linear");
            return 1;
        }
        for (int m = 0; m < 2; ++m)
            if (img.levels[m] != levels[m]) { std::fprintf(stderr, "selftest: level %d bytes differ\n", m); return 1; }
    }

    // 负向 1：levelIndex 长度改坏（scheme=0 下 rawLength != byteLength 必须被读端拒绝）。
    {
        std::vector<std::uint8_t> ktx2 = buildKtx2(kW, kH, false, levels);
        std::uint64_t len;
        std::memcpy(&len, ktx2.data() + 80u + 8u, 8u);
        len += 1u;                                   // byteLength 破坏
        std::memcpy(ktx2.data() + 80u + 8u, &len, 8u);
        nl::core::ktx2::Image img;
        std::string err;
        if (nl::core::ktx2::parse(ktx2.data(), ktx2.size(), img, err)) {
            std::fprintf(stderr, "selftest: corrupted levelIndex accepted (negative 1)\n");
            return 1;
        }
    }
    // 负向 2：vkFormat 改成非 BC7（145/146 之外）必须被拒绝。
    {
        std::vector<std::uint8_t> ktx2 = buildKtx2(kW, kH, false, levels);
        std::uint32_t bad = 77u;
        std::memcpy(ktx2.data() + 12u, &bad, 4u);
        nl::core::ktx2::Image img;
        std::string err;
        if (nl::core::ktx2::parse(ktx2.data(), ktx2.size(), img, err)) {
            std::fprintf(stderr, "selftest: bad vkFormat accepted (negative 2)\n");
            return 1;
        }
    }

    std::printf("bake-bc7 selftest: PASS\n");
    return 0;
}

int run(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage:\n"
                    "  bake-bc7 <in.png|in.tga> <out.ktx2> [--linear] [--mips N]\n"
                    "    default: sRGB (vkFormat 146); --linear = BC7_UNORM (145)\n"
                    "    --mips N: mip count 1..%u (default: full chain)\n"
                    "  bake-bc7 selftest\n", kMaxMips);
        return argc == 1 ? 2 : 2;
    }
    if (std::strcmp(argv[1], "selftest") == 0) return selftest();
    if (argc < 3) {
        std::fprintf(stderr, "bake-bc7: need <input> <output.ktx2>\n");
        return 2;
    }

    bool srgb = true;
    std::uint32_t mipsArg = 0u;
    const char* inPath = nullptr;
    const char* outPath = nullptr;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--linear") srgb = false;
        else if (a == "--mips") {
            if (i + 1 >= argc) { std::fprintf(stderr, "bake-bc7: --mips needs a value\n"); return 2; }
            mipsArg = static_cast<std::uint32_t>(std::atoi(argv[++i]));
            if (mipsArg == 0u || mipsArg > kMaxMips) {
                std::fprintf(stderr, "bake-bc7: --mips must be 1..%u\n", kMaxMips);
                return 2;
            }
        } else if (!a.empty() && a[0] == '-') {
            std::fprintf(stderr, "bake-bc7: unknown option '%s'\n", argv[i]);
            return 2;
        } else if (!inPath) inPath = argv[i];
        else if (!outPath) outPath = argv[i];
        else { std::fprintf(stderr, "bake-bc7: too many positional args\n"); return 2; }
    }
    if (!inPath || !outPath) { std::fprintf(stderr, "bake-bc7: need <input> <output.ktx2>\n"); return 2; }

    int w = 0, h = 0, comp = 0;
    std::uint8_t* rgba = stbi_load(inPath, &w, &h, &comp, 4);
    if (!rgba) {
        std::fprintf(stderr, "bake-bc7: cannot decode '%s' (%s)\n", inPath,
                     stbi_failure_reason() ? stbi_failure_reason() : "unknown");
        return 1;
    }
    if (w <= 0 || h <= 0) { stbi_image_free(rgba); std::fprintf(stderr, "bake-bc7: zero-size image\n"); return 1; }

    std::uint32_t mipCount = mipsArg;
    if (mipCount == 0u) {
        const std::uint32_t side = static_cast<std::uint32_t>(std::max(w, h));
        mipCount = static_cast<std::uint32_t>(std::floor(std::log2(double(side)))) + 1u;
    }
    mipCount = std::min(mipCount, kMaxMips);

    bc7enc_compress_block_init();
    bc7enc_compress_block_params params;
    bc7enc_compress_block_params_init(&params);
    bc7enc_compress_block_params_init_linear_weights(&params);  // 非感知域：原始字节值 MSE

    std::vector<std::vector<std::uint8_t>> levels;
    levels.reserve(mipCount);
    {
        std::vector<std::uint8_t> cur(rgba, rgba + std::size_t(w) * h * 4u);
        std::uint32_t cw = static_cast<std::uint32_t>(w), ch = static_cast<std::uint32_t>(h);
        for (std::uint32_t m = 0; m < mipCount; ++m) {
            std::vector<std::uint8_t> blocks;
            if (!encodeBc7(cur.data(), cw, ch, blocks, params)) {
                stbi_image_free(rgba);
                std::fprintf(stderr, "bake-bc7: BC7 encode failed at mip %u\n", m);
                return 1;
            }
            levels.push_back(std::move(blocks));
            if (m + 1u < mipCount) {
                auto nxt = downsample2x(cur.data(), cw, ch);
                cw = std::max(1u, cw / 2u);
                ch = std::max(1u, ch / 2u);
                cur = std::move(nxt);
            }
        }
    }
    stbi_image_free(rgba);

    std::vector<std::uint8_t> ktx2 = buildKtx2(static_cast<std::uint32_t>(w),
                                               static_cast<std::uint32_t>(h), srgb, levels);

    // 闭环校验：读端 parse 回读 + 逐级字节比对（写读互证）。
    nl::core::ktx2::Image img;
    std::string err;
    if (!nl::core::ktx2::parse(ktx2.data(), ktx2.size(), img, err)) {
        std::fprintf(stderr, "bake-bc7: self-verify failed: %s\n", err.c_str());
        return 1;
    }
    if (img.width != std::uint32_t(w) || img.height != std::uint32_t(h) ||
        img.srgb != srgb || img.mipCount != mipCount) {
        std::fprintf(stderr, "bake-bc7: self-verify header mismatch\n");
        return 1;
    }
    for (std::uint32_t m = 0; m < mipCount; ++m) {
        if (img.levels[m] != levels[m]) {
            std::fprintf(stderr, "bake-bc7: self-verify level %u bytes differ\n", m);
            return 1;
        }
    }

    {
        std::ofstream f(outPath, std::ios::binary | std::ios::trunc);
        if (!f) { std::fprintf(stderr, "bake-bc7: cannot write '%s'\n", outPath); return 1; }
        f.write(reinterpret_cast<const char*>(ktx2.data()),
                static_cast<std::streamsize>(ktx2.size()));
        if (!f) { std::fprintf(stderr, "bake-bc7: short write '%s'\n", outPath); return 1; }
    }
    std::printf("bake-bc7: wrote %s (%dx%d, mips=%u, %s, %zu bytes, self-verify OK)\n",
                outPath, w, h, mipCount, srgb ? "BC7_SRGB" : "BC7_UNORM", ktx2.size());
    return 0;
}

} // namespace

int main(int argc, char** argv) { return run(argc, argv); }
