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
} // namespace nl::renderer::detail
