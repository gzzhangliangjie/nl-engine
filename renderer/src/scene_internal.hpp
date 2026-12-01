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

} // namespace nl::renderer::detail
