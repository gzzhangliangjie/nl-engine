// ============================================================================
// scene_internal.hpp — M-RF0：scene.cpp 拆分后跨 TU 共用的文件内 helper（原各
// TU 匿名/文件 static，去 static 化为 inline 收拢于此）。仅 renderer 内部使用。
#pragma once

#include "scene.hpp"

namespace nl::renderer::detail {
// 左手 lookAt（D3D XMMatrixLookAtLH 口径：视线沿 +z，与 shadowOrtho 的 D3D
// z∈[0,1] 深度映射配对——右手 lookAt 会让 clip.z 全负、深度图全被近平面裁掉）。
// 列主序。
inline void shadowLookAt(const float eye[3], const float center[3], const float up[3],
                         float out[16]) {
    float z[3] = { center[0] - eye[0], center[1] - eye[1], center[2] - eye[2] };
    const float zl = std::sqrt(z[0] * z[0] + z[1] * z[1] + z[2] * z[2]);
    for (float& v : z) v /= zl;
    float x[3] = {
        up[1] * z[2] - up[2] * z[1],
        up[2] * z[0] - up[0] * z[2],
        up[0] * z[1] - up[1] * z[0],
    };
    const float xl = std::sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
    for (float& v : x) v /= xl;
    const float y[3] = {
        z[1] * x[2] - z[2] * x[1],
        z[2] * x[0] - z[0] * x[2],
        z[0] * x[1] - z[1] * x[0],
    };
    out[0] = x[0]; out[1] = y[0]; out[2] = z[0]; out[3] = 0.0f;
    out[4] = x[1]; out[5] = y[1]; out[6] = z[1]; out[7] = 0.0f;
    out[8] = x[2]; out[9] = y[2]; out[10] = z[2]; out[11] = 0.0f;
    out[12] = -(x[0] * eye[0] + x[1] * eye[1] + x[2] * eye[2]);
    out[13] = -(y[0] * eye[0] + y[1] * eye[1] + y[2] * eye[2]);
    out[14] = -(z[0] * eye[0] + z[1] * eye[1] + z[2] * eye[2]);
    out[15] = 1.0f;
}

// D3D 正交投影（z 映射 [0,1]），列主序。
inline void shadowOrtho(float l, float r, float b, float t, float n, float f, float out[16]) {
    const float xx = 2.0f / (r - l), yy = 2.0f / (t - b), zz = 1.0f / (f - n);
    out[0] = xx; out[1] = 0.0f; out[2] = 0.0f; out[3] = 0.0f;
    out[4] = 0.0f; out[5] = yy; out[6] = 0.0f; out[7] = 0.0f;
    out[8] = 0.0f; out[9] = 0.0f; out[10] = zz; out[11] = 0.0f;
    out[12] = -(r + l) / (r - l);
    out[13] = -(t + b) / (t - b);
    out[14] = -n / (f - n);
    out[15] = 1.0f;
}

// out = a * b（列主序 4x4）。
inline void shadowMul(const float* a, const float* b, float out[16]) {
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k)
                s += a[k * 4 + r] * b[c * 4 + k];
            out[c * 4 + r] = s;
        }
}

inline bool packRectLightCB(const SceneLightDesc* lights, std::uint32_t lightCount,
                            float* cb) {
    for (int k = 0; k < 16; ++k) cb[k] = 0.0f;
    for (std::uint32_t i = 0; i < lightCount; ++i) {
        if (lights[i].type != 2) continue;
        auto norm3 = [](const float* a, float* o) {
            const float len = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
            if (len > 1e-8f) { o[0] = a[0] / len; o[1] = a[1] / len; o[2] = a[2] / len; }
            else { o[0] = 1.0f; o[1] = 0.0f; o[2] = 0.0f; }   // 零轴兜底 = +X
        };
        cb[0] = lights[i].position[0]; cb[1] = lights[i].position[1];
        cb[2] = lights[i].position[2]; cb[3] = lights[i].intensity;
        norm3(lights[i].rectRight, cb + 4); cb[7] = lights[i].rectHalfW;
        norm3(lights[i].rectUp, cb + 8);    cb[11] = lights[i].rectHalfH;
        cb[12] = lights[i].color[0]; cb[13] = lights[i].color[1];
        cb[14] = lights[i].color[2]; cb[15] = 0.0f;
        return true;
    }
    return false;
}
// M-WAT1：默认波形表（osgw 式显式数组；ω = √(g·k) 深水色散，确定性常量，
// 任务书 §9b 口径：波向/振幅/波长/陡度 CPU 侧单源）。unused 波 amp=0 恒零贡献。
inline const WaterWaveParams kWaterWaves[8] = {
    {{ 1.000f,  0.000f}, 0.140f, 9.0f, 0.28f},
    {{ 0.454f,  0.891f}, 0.090f, 5.2f, 0.30f},
    {{ 0.755f, -0.656f}, 0.060f, 3.1f, 0.32f},
    {{-0.342f,  0.940f}, 0.035f, 1.9f, 0.30f},
    {{ 0.906f,  0.423f}, 0.020f, 1.2f, 0.26f},
    {{-0.866f,  0.500f}, 0.012f, 0.8f, 0.20f},
    {{ 0.174f,  0.985f}, 0.008f, 0.55f, 0.15f},
    {{ 0.966f, -0.259f}, 0.005f, 0.40f, 0.10f},
};
inline const float kWaterBaseColor[3] = {0.05f, 0.23f, 0.30f};  // 深水基色（线性）
inline constexpr float kWaterAmbient = 0.35f;
inline constexpr float kWaterSpecPow = 180.0f;
inline constexpr float kWaterSpecGain = 0.9f;
// M-WAT2（拍板 Q-WA7=A）：折射/吸收/泡沫参数。吸收口径：红光衰减最快
//（0.45/m）→ 厚处偏蓝绿（Beer-Lambert 单调渐变，WATER-PLAN §6.2 验收）；
// 缺省厚度 = bilateral 无邻居（水面中心）fallback。
inline constexpr float kWaterIor = 1.333f;
inline constexpr float kWaterRefractStrength = 0.45f;
inline constexpr float kWaterFoamThreshold = 0.62f;
inline constexpr float kWaterFoamGain = 0.85f;
inline const float kWaterAbsorb[3] = {0.45f, 0.16f, 0.08f};
inline constexpr float kWaterThickMeters = 4.0f;   // M-WAT2：深水 fallback 厚度（bilateral 无邻居时）
// M-WAT2 池底平面参数（解析折射消费；与 initCull 池底网格生成共用口径）。
// 池底在 vis 中被水面深度遮挡 → 方案 A copy 无水后内容 → composite 内对折射
// 光线做 ray-plane 解析求交直接采池底贴图（WATER-PLAN §9c 实现注记）。
inline constexpr float kWaterFloorY = -1.5f;
inline constexpr float kWaterFloorHalf = 26.0f;
// M-WAT3（拍板 A+B）：岸线软化 + 岸线泡沫。fadeDist = 径向差淡出距离（UE
// DistanceToNearestSurface 同构）；shoreFoam = diff 窄带白沫（UE WaterBody
// 岸线泡沫同构）。复用 bilateral 邻域 diff，零新 pass/零新资源。
inline constexpr float kWaterFadeDist = 2.2f;     // 平坦池底 diff~1.5m → fade~0.7 交界可见过渡
inline constexpr float kWaterShoreFoamDist = 2.5f; // 需 > 池深视线差 1.5m，窄带才打开
inline constexpr float kWaterShoreFoamGain = 1.0f;

inline void clusterColor(std::uint32_t id, float out[3]) {
    std::uint32_t h = id * 747796405u + 2891336453u;
    h = ((h >> ((h >> 28u) + 4u)) ^ h) * 277803737u;
    h = (h >> 22u) ^ h;
    out[0] = static_cast<float>(h & 255u) / 255.0f;
    out[1] = static_cast<float>((h >> 8u) & 255u) / 255.0f;
    out[2] = static_cast<float>((h >> 16u) & 255u) / 255.0f;
}

// ---- M-SC-MIP（缓解包①）：CPU mipmap 链。ECS 场景贴图此前单 mip（TextureDesc
// 缺省 mipLevels=1），城市资产 NPOT 大贴图缩小采样无 lod 可退 → 满屏麻点（无
// mipmap 的 aliasing）。GPU 降采样要 pass+barrier 编排；CPU box 滤波 init 期一次
// 预烤：sRGB 语义贴图（baseColor/emissive，shader 内 srgbToLinear）在线性空间
// 平均后重编码（gamma 正确滤波），线性贴图（MR/normal/occl）直接均值。采样器
// 同包升各向异性（min/mag/mip 全线性是 aniso 的 NVRHI 前提，setAllFilters 已满足）。
inline std::uint32_t mipChainCount(std::uint32_t w, std::uint32_t h) {
    std::uint32_t n = 1;
    while (w > 1u || h > 1u) {
        w = (w > 1u) ? (w >> 1) : 1u;
        h = (h > 1u) ? (h >> 1) : 1u;
        ++n;
    }
    return n;
}

// 单级 box 降采样：2×2 均值，边缘 clamp（NPOT 末行/末列复用上一 texel）。
inline void downsampleMipRGBA8(const std::uint8_t* src, std::uint32_t sw, std::uint32_t sh,
                               std::uint8_t* dst, bool srgb) {
    const std::uint32_t dw = (sw > 1u) ? (sw >> 1) : 1u;
    const std::uint32_t dh = (sh > 1u) ? (sh >> 1) : 1u;
    // sRGB↔线性查表（与 slang srgbToLinear / gamma 编码同式）：decode 256 项输入查，
    // encode 4097 项线性 bin 查（pow 换查表，2K² 贴图整链毫秒级）。
    static float kDecode[256];
    static std::uint8_t kEncode[4097];
    static const bool kTablesInit = [] {
        for (int i = 0; i < 256; ++i) {
            const float c = static_cast<float>(i) / 255.0f;
            kDecode[i] = (c <= 0.04045f) ? c / 12.92f
                                         : std::pow((c + 0.055f) / 1.055f, 2.4f);
        }
        for (int i = 0; i <= 4096; ++i) {
            const float c = static_cast<float>(i) / 4096.0f;
            const float s = (c <= 0.0031308f) ? c * 12.92f
                        : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
            kEncode[i] = static_cast<std::uint8_t>(std::lround(
                std::min(1.0f, std::max(0.0f, s)) * 255.0f));
        }
        return true;
    }();
    (void)kTablesInit;
    for (std::uint32_t y = 0; y < dh; ++y) {
        const std::uint32_t y0 = std::min(y * 2u, sh - 1u);
        const std::uint32_t y1 = std::min(y * 2u + 1u, sh - 1u);
        for (std::uint32_t x = 0; x < dw; ++x) {
            const std::uint32_t x0 = std::min(x * 2u, sw - 1u);
            const std::uint32_t x1 = std::min(x * 2u + 1u, sw - 1u);
            const std::uint8_t* p[4] = {
                src + (y0 * sw + x0) * 4u, src + (y0 * sw + x1) * 4u,
                src + (y1 * sw + x0) * 4u, src + (y1 * sw + x1) * 4u };
            std::uint8_t* o = dst + (y * dw + x) * 4u;
            if (srgb) {
                for (int c = 0; c < 3; ++c) {
                    const float avg = 0.25f * (kDecode[p[0][c]] + kDecode[p[1][c]] +
                                               kDecode[p[2][c]] + kDecode[p[3][c]]);
                    o[c] = kEncode[static_cast<int>(avg * 4096.0f + 0.5f)];
                }
            } else {
                for (int c = 0; c < 3; ++c)
                    o[c] = static_cast<std::uint8_t>(
                        (p[0][c] + p[1][c] + p[2][c] + p[3][c] + 2u) >> 2);
            }
            o[3] = static_cast<std::uint8_t>(
                (p[0][3] + p[1][3] + p[2][3] + p[3][3] + 2u) >> 2);
        }
    }
}

// 整条链：mip0 = 原数据原样，逐级 downsampleMipRGBA8 到 1×1。
inline std::vector<std::vector<std::uint8_t>> buildMipChainRGBA8(
        const std::uint8_t* mip0, std::uint32_t w, std::uint32_t h, bool srgb) {
    std::vector<std::vector<std::uint8_t>> mips;
    mips.emplace_back(mip0, mip0 + static_cast<std::size_t>(w) * h * 4u);
    std::uint32_t cw = w, ch = h;
    while (cw > 1u || ch > 1u) {
        const std::uint32_t nw = (cw > 1u) ? (cw >> 1) : 1u;
        const std::uint32_t nh = (ch > 1u) ? (ch >> 1) : 1u;
        std::vector<std::uint8_t> next(static_cast<std::size_t>(nw) * nh * 4u);
        downsampleMipRGBA8(mips.back().data(), cw, ch, next.data(), srgb);
        mips.push_back(std::move(next));
        cw = nw;
        ch = nh;
    }
    return mips;
}
// mipChainCount(w,h) 复用 M-SC-MIP 包既有定义（55 行，级数与上面烤链一致）。

// M-ASG0：toon ramp LUT 纹理（懒建，init/initSkin 共用）。--toon-ramp 给文件
// 则整张加载（N×RGBA8 raw，N∈[1,4096]），否则用旧三段 ramp 复刻当缺省内容
//（旗标关时 shader 不采样，内容只为绑定面合法性存在）。整数 Load 采样路径，
// 无采样器状态 → 双后端逐位一致（§2.8 精神）。

} // namespace nl::renderer::detail
