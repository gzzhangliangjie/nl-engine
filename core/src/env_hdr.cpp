// M-IBL0：Radiance RGBE 解码实现（见 env_hdr.hpp 头注）。
// 口径参考 Radiance 系 decode（rgbe → 线性 float：e==0 时 m/256，否则
// ldexp(m, e-136)）。扫描线两格式（2026-11-27 逆向 Poly Haven 4k 定案）：
// 新格式：行首魔数 {2,2,w>>8,w&0xff}，一行拆 R/G/B/E 四个通道平面，各平面
//   独立 RLE（byte>128 = 游程 (count-128)+1 字节值；byte≤128 = count 逐字节），
//   四平面拼回 RGBE 像素。
// 旧格式（无魔数）：w 个 4 字节 RGBE 平铺。
#include "nl/core/env_hdr.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace nl::core {

namespace {

bool readFileBytesLocal(const char* path, std::vector<std::uint8_t>& out) {
    std::FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (size <= 0) { std::fclose(f); return false; }
    out.resize(static_cast<size_t>(size));
    const size_t got = std::fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    return got == out.size();
}

inline void rgbeToFloat(const std::uint8_t* p, float* out) {
    const int e = p[3];
    if (e == 0) {
        const float s = 1.0f / 256.0f;
        out[0] = p[0] * s; out[1] = p[1] * s; out[2] = p[2] * s;
    } else {
        const float scale = std::ldexp(1.0f, e - 136);
        out[0] = p[0] * scale; out[1] = p[1] * scale; out[2] = p[2] * scale;
    }
    // 2026-11-28 黑散点破案：HDRI 太阳像素亮度可达 1e8（e=255 → scale=2^119），
    // 上传 RGBA16F（max 65504）变 inf → mip0 82 个 inf 纹素 → shadePbr 采样
    // preC=inf → color=inf → KhronosPbrNeutral peak 段 tc*=newPeak/peak=1/inf
    // → inf*0=NaN → saturate 全 0 = 球面精确黑散点（2026-11-28 追凶两日收口）。
    // 钳到 half 可表示上限：太阳 tonemap 后恒白，视觉零差；prefilter 链不再产 inf。
    constexpr float kHalfMax = 65504.0f;
    for (int i = 0; i < 3; ++i)
        if (!(out[i] < kHalfMax)) out[i] = kHalfMax;   // 同时吃 inf/NaN
}

bool nextLine(const std::uint8_t* data, size_t size, size_t& pos, std::string& line) {
    if (pos >= size) return false;
    size_t end = pos;
    while (end < size && data[end] != '\n') ++end;
    line.assign(reinterpret_cast<const char*>(data + pos), end - pos);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    pos = (end < size) ? end + 1 : size;
    return true;
}

} // namespace

bool decodeHdrRGBE(const char* path, EnvHDR& out, std::string& outError) {
    out.width = out.height = 0;
    out.rgb.clear();
    out.iblBabylon = false;
    out.iblLodGenScale = 0.8f;
    out.iblMipCount = 9;

    std::vector<std::uint8_t> data;
    if (!readFileBytesLocal(path, data)) {
        outError = std::string("failed to read HDR file '") + path + "'";
        return false;
    }
    size_t pos = 0;
    std::string line;

    if (!nextLine(data.data(), data.size(), pos, line) ||
        (line.rfind("#?RADIANCE", 0) != 0 && line.rfind("#?RGBE", 0) != 0)) {
        outError = std::string("not a Radiance HDR file: ") + path;
        return false;
    }
    bool formatOk = false;
    bool sizeOk = false;
    std::uint32_t w = 0, h = 0;
    while (nextLine(data.data(), data.size(), pos, line)) {
        if (line.rfind("FORMAT=", 0) == 0) {
            formatOk = (line.find("32-bit_rle_rgbe") != std::string::npos);
        } else if (line.rfind("#?NL-IBL", 0) == 0) {
            // IBL 链参数自描述行（Babylon 对齐 2026-11-29）：
            //   #?NL-IBL babylon lodGenScale=0.8 mips=9
            // 家族名只认 babylon（其它/缺省 = glTF 官方链保形）。
            char fam[16] = {};
            float lgs = 0.0f;
            unsigned mips = 0;
            if (std::sscanf(line.c_str(), "#?NL-IBL %15s lodGenScale=%f mips=%u",
                            fam, &lgs, &mips) == 3) {
                if (std::strcmp(fam, "babylon") == 0) out.iblBabylon = true;
                if (lgs > 0.0f && lgs <= 4.0f) out.iblLodGenScale = lgs;
                if (mips >= 2 && mips <= 32) out.iblMipCount = mips;
            }
        } else if (!line.empty() && (line[0] == '-' || line[0] == '+')) {
            int hh = 0, ww = 0;
            if (std::sscanf(line.c_str(), "-Y %d +X %d", &hh, &ww) == 2) {
                w = static_cast<std::uint32_t>(ww);
                h = static_cast<std::uint32_t>(hh);
                sizeOk = true;
            } else {
                outError = "unsupported HDR orientation (expect '-Y H +X W')";
                return false;
            }
            break;   // 分辨率行是最后一条头
        }
    }
    if (!formatOk || !sizeOk) {
        outError = "HDR header missing FORMAT/size (expect 32-bit_rle_rgbe, -Y +X)";
        return false;
    }
    if (w == 0 || h == 0 || w > 65536 || h > 65536) {
        outError = "HDR resolution out of range";
        return false;
    }

    out.width = w;
    out.height = h;
    out.rgb.resize(static_cast<size_t>(w) * h * 3);

    // 统一游标扫描：RLE 行变长，逐行顺序推进，不回溯。
    const std::uint8_t* d = data.data();
    const size_t size = data.size();
    size_t cur = pos;
    const std::uint8_t magic[4] = {2, 2, static_cast<std::uint8_t>(w >> 8),
                                   static_cast<std::uint8_t>(w & 0xff)};
    const bool adaptive = (w >= 8 && w <= 0x7fff && cur + 4 <= size &&
                           std::memcmp(d + cur, magic, 4) == 0);

    // 四通道平面 staging（w≤0x7fff 由 adaptive 门控；栈上复用，行循环外声明）。
    std::uint8_t planes[4][32768];
    for (std::uint32_t y = 0; y < h; ++y) {
        float* dst = &out.rgb[static_cast<size_t>(y) * w * 3];
        if (!adaptive) {
            if (cur + static_cast<size_t>(w) * 4 > size) {
                outError = "HDR data truncated (flat scanline)";
                return false;
            }
            for (std::uint32_t x = 0; x < w; ++x)
                rgbeToFloat(d + cur + x * 4, dst + x * 3);
            cur += static_cast<size_t>(w) * 4;
            continue;
        }
        // 新格式：R/G/B/E 四个通道平面，各平面独立 RLE 后拼像素。
        if (cur + 4 > size) { outError = "HDR data truncated (rle magic)"; return false; }
        if (std::memcmp(d + cur, magic, 4) != 0) {
            outError = "HDR RLE row magic mismatch";
            return false;
        }
        cur += 4;
        for (int p = 0; p < 4; ++p) {
            std::uint32_t x = 0;
            while (x < w) {
                if (cur >= size) { outError = "HDR data truncated (rle plane)"; return false; }
                const std::uint8_t c = d[cur++];
                if (c > 128) {
                    // 游程：(count-128) 个相同值，后跟 1 字节值。
                    const std::uint32_t rep = static_cast<std::uint32_t>(c) - 128u;
                    if (cur >= size) { outError = "HDR data truncated (rle run)"; return false; }
                    if (x + rep > w) { outError = "HDR RLE run overflows width"; return false; }
                    const std::uint8_t v = d[cur++];
                    std::memset(planes[p] + x, v, rep);
                    x += rep;
                } else {
                    // 非压缩段：count 个逐字节值。
                    if (cur + c > size) { outError = "HDR data truncated (rle flat)"; return false; }
                    if (x + static_cast<std::uint32_t>(c) > w) {
                        outError = "HDR RLE segment overflows width";
                        return false;
                    }
                    std::memcpy(planes[p] + x, d + cur, c);
                    x += c;
                    cur += c;
                }
            }
        }
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint8_t rgbe[4] = {planes[0][x], planes[1][x],
                                          planes[2][x], planes[3][x]};
            rgbeToFloat(rgbe, dst + x * 3);
        }
    }
    return true;
}

void downsampleRGB2x(const std::vector<float>& src, std::uint32_t w, std::uint32_t h,
                     std::vector<float>& dst) {
    const std::uint32_t dw = w / 2, dh = h / 2;
    dst.assign(static_cast<size_t>(dw) * dh * 3, 0.0f);
    for (std::uint32_t y = 0; y < dh; ++y) {
        for (std::uint32_t x = 0; x < dw; ++x) {
            const size_t si = (static_cast<size_t>(2 * y) * w + 2 * x) * 3;
            float* o = &dst[(static_cast<size_t>(y) * dw + x) * 3];
            for (int c = 0; c < 3; ++c) {
                o[c] = 0.25f * (src[si + c] + src[si + 3 + c]
                              + src[si + static_cast<size_t>(w) * 3 + c]
                              + src[si + static_cast<size_t>(w) * 3 + 3 + c]);
            }
        }
    }
}

std::uint16_t floatToHalf(float v) {
    // IEEE754 binary32 → binary16，舍入到最近偶数（标准 bit 手法）。
    const std::uint32_t bits = [&] {
        std::uint32_t b;
        std::memcpy(&b, &v, 4);
        return b;
    }();
    const std::uint32_t sign = (bits >> 16) & 0x8000u;
    std::int32_t exp = static_cast<std::int32_t>((bits >> 23) & 0xffu) - 127 + 15;
    std::uint32_t man = bits & 0x7fffffu;
    if (exp <= 0) {
        // 次正规 / 归零（粗粒度截断足够——IBL 数据无亚半精度量级）
        if (exp < -10) return static_cast<std::uint16_t>(sign);
        man = (man | 0x800000u) >> (1 - exp);
        return static_cast<std::uint16_t>(sign + ((man + 0x1000u) >> 13));
    }
    if (exp >= 31) return static_cast<std::uint16_t>(sign + 0x7c00u);   // inf（钳溢出）
    return static_cast<std::uint16_t>(sign + (static_cast<std::uint32_t>(exp) << 10)
                                           + ((man + 0x1000u) >> 13));
}

} // namespace nl::core
