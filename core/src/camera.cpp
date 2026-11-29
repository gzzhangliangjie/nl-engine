#include "nl/core/camera.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace nl::core {
namespace {

constexpr float kPi = 3.14159265358979323846f;

float clamp(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

Matrix4 multiply(const Matrix4& a, const Matrix4& b) {
    Matrix4 out{};   // out = a * b，列主序
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += a.m[k * 4 + row] * b.m[col * 4 + k];
            out.m[col * 4 + row] = sum;
        }
    }
    return out;
}

// 右手系、look down -Z、深度范围 [0,1]（D3D12 与 Vulkan 都是 0..1，不用两套矩阵）。
Matrix4 perspectiveZO(float fovY, float aspect, float nearZ, float farZ) {
    Matrix4 p{};
    const float f = 1.0f / std::tan(fovY * 0.5f);
    p.m[0]  = f / aspect;
    p.m[5]  = f;
    p.m[10] = farZ / (nearZ - farZ);
    p.m[11] = -1.0f;
    p.m[14] = (nearZ * farZ) / (nearZ - farZ);
    return p;
}

Matrix4 lookAt(const float eye[3], const float center[3], const float up[3]) {
    float zx = eye[0] - center[0], zy = eye[1] - center[1], zz = eye[2] - center[2];
    float len = std::sqrt(zx * zx + zy * zy + zz * zz);
    zx /= len; zy /= len; zz /= len;                 // camera backward

    float xx = up[1] * zz - up[2] * zy;
    float xy = up[2] * zx - up[0] * zz;
    float xz = up[0] * zy - up[1] * zx;
    len = std::sqrt(xx * xx + xy * xy + xz * xz);
    xx /= len; xy /= len; xz /= len;                 // camera right

    const float yx = zy * xz - zz * xy;
    const float yy = zz * xx - zx * xz;
    const float yz = zx * xy - zy * xx;             // camera up

    Matrix4 v{};
    v.m[0] = xx; v.m[1] = yx; v.m[2] = zx; v.m[3] = 0.0f;
    v.m[4] = xy; v.m[5] = yy; v.m[6] = zy; v.m[7] = 0.0f;
    v.m[8] = xz; v.m[9] = yz; v.m[10] = zz; v.m[11] = 0.0f;
    v.m[12] = -(xx * eye[0] + xy * eye[1] + xz * eye[2]);
    v.m[13] = -(yx * eye[0] + yy * eye[1] + yz * eye[2]);
    v.m[14] = -(zx * eye[0] + zy * eye[1] + zz * eye[2]);
    v.m[15] = 1.0f;
    return v;
}

bool finite(const Matrix4& m) {
    for (float v : m.m) if (!std::isfinite(v)) return false;
    return true;
}

bool differs(const Matrix4& a, const Matrix4& b) {
    for (int i = 0; i < 16; ++i) if (std::fabs(a.m[i] - b.m[i]) > 1e-5f) return true;
    return false;
}

} // namespace

void OrbitCamera::reset() {
    yaw_ = 0.21f;
    pitch_ = 0.16f;
    distance_ = 4.2f;
}

void OrbitCamera::setAspect(float aspect) {
    if (aspect > 0.0f && std::isfinite(aspect)) aspect_ = aspect;
}

void OrbitCamera::setOrbit(float yawDegrees, float pitchDegrees, float distance) {
    yaw_ = yawDegrees * kPi / 180.0f;
    pitch_ = clamp(pitchDegrees * kPi / 180.0f, kMinPitch, kMaxPitch);
    distance_ = clamp(distance, kMinDist, kMaxDist);
}

void OrbitCamera::orbit(float deltaX, float deltaY) {
    yaw_ += deltaX * kOrbitGain;
    pitch_ = clamp(pitch_ + deltaY * kOrbitGain, kMinPitch, kMaxPitch);
}

void OrbitCamera::zoom(float scrollDelta) {
    distance_ = clamp(distance_ * std::exp(-scrollDelta * kZoomGain), kMinDist, kMaxDist);
}

void OrbitCamera::setDistance(float distance) {
    distance_ = clamp(distance, kMinDist, kMaxDist);
}

void OrbitCamera::setFovYDegrees(float fovYDegrees) {
    constexpr float kMinFovDeg = 20.0f, kMaxFovDeg = 120.0f;
    fovY_ = clamp(fovYDegrees * kPi / 180.0f, kMinFovDeg * kPi / 180.0f, kMaxFovDeg * kPi / 180.0f);
}

// M-NG1 跟进：轨道 pivot（口径见 camera.hpp setPivot 注释）。只接受有限值，
// NaN/Inf 静默忽略（非法 CLI 输入不污染矩阵）。
void OrbitCamera::setPivot(float x, float z) {
    if (!std::isfinite(x) || !std::isfinite(z)) return;
    pivotX_ = x;
    pivotZ_ = z;
}

// 效果对齐（2026-11-28）：glTF 自带相机直读。非法值静默忽略，保留 orbit 模式。
void OrbitCamera::setDirect(const float eye[3], const float center[3], const float up[3],
                            float fovYRad, float nearZ, float farZ) {
    if (!eye || !center || !up) return;
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(eye[i]) || !std::isfinite(center[i]) || !std::isfinite(up[i])) return;
    }
    if (!std::isfinite(fovYRad) || fovYRad <= 0.0f || fovYRad >= kPi ||
        !std::isfinite(nearZ) || nearZ <= 0.0f ||
        !std::isfinite(farZ) || farZ <= nearZ) return;
    for (int i = 0; i < 3; ++i) {
        dEye_[i] = eye[i]; dCenter_[i] = center[i]; dUp_[i] = up[i];
    }
    dFovY_ = fovYRad; dNear_ = nearZ; dFar_ = farZ;
    direct_ = true;
}

float OrbitCamera::fovYDegrees() const { return fovY_ * 180.0f / kPi; }

Matrix4 OrbitCamera::viewProjection() const {
    if (direct_) {
        nearZ_ = dNear_;
        return multiply(perspectiveZO(dFovY_, aspect_, dNear_, dFar_),
                        lookAt(dEye_, dCenter_, dUp_));
    }
    const float cp = std::cos(pitch_);
    // M-NG1 跟进：eye = pivot + 轨道偏移（pivot=(0,0) 时数值逐位不变）。
    const float eye[3] = {
        pivotX_ + distance_ * cp * std::sin(yaw_),
        pivotY_ + distance_ * std::sin(pitch_),
        pivotZ_ + distance_ * cp * std::cos(yaw_)
    };
    const float center[3] = {pivotX_, pivotY_, pivotZ_};
    const float up[3] = {0.0f, 1.0f, 0.0f};
    // M-A5.4：远平面随距离自适应（kFar=100 只够 dist≤33 的场景）。dist>33 时
    // 模型会被远平面整体裁掉；dist ≤ 33 时取值与旧 kFar 完全一致，历史基线不破。
    // M-C2 merge：fov 用 fovY_ 实例字段（console cam.fov 可写，缺省 45° 不变）。
    const float farZ = std::max(kFar, distance_ * 3.0f);
    // M-DEPTH0：近裁面远景门控（口径见 camera.hpp kNearGate 注释）。与远平面
    // 自适应同一模式：门控内取值与旧常量完全一致 → 历史基线逐位不变。
    nearZ_ = (distance_ > kNearGate) ? std::max(kNear, distance_ * kNearRatio)
                                     : kNear;
    return multiply(perspectiveZO(fovY_, aspect_, nearZ_, farZ), lookAt(eye, center, up));
}

Matrix4 OrbitCamera::view() const {
    if (direct_) return lookAt(dEye_, dCenter_, dUp_);
    // M6.1：与 viewProjection() 的 lookAt 完全同源（同一组 eye/center/up），
    // hiz 遍历的 Mara&Morgan 球投影在 view space 进行（dag.slang g_dagView）。
    const float cp = std::cos(pitch_);
    const float eye[3] = {
        pivotX_ + distance_ * cp * std::sin(yaw_),
        pivotY_ + distance_ * std::sin(pitch_),
        pivotZ_ + distance_ * cp * std::cos(yaw_)
    };
    const float center[3] = {pivotX_, pivotY_, pivotZ_};
    const float up[3] = {0.0f, 1.0f, 0.0f};
    return lookAt(eye, center, up);
}

Matrix4 OrbitCamera::model() const {
    Matrix4 m{};
    m.m[0] = m.m[5] = m.m[10] = m.m[15] = 1.0f;
    return m;
}

float OrbitCamera::yawDegrees() const   { return yaw_ * 180.0f / kPi; }
float OrbitCamera::pitchDegrees() const { return pitch_ * 180.0f / kPi; }
float OrbitCamera::distance() const     { return distance_; }

// M5.0：与 viewProjection() 的 lookAt 完全同一组 eye 数值（公式同源，不另造一套）。
void OrbitCamera::eyePosition(float out[3]) const {
    if (direct_) { out[0] = dEye_[0]; out[1] = dEye_[1]; out[2] = dEye_[2]; return; }
    const float cp = std::cos(pitch_);
    out[0] = pivotX_ + distance_ * cp * std::sin(yaw_);
    out[1] = pivotY_ + distance_ * std::sin(pitch_);
    out[2] = pivotZ_ + distance_ * cp * std::cos(yaw_);
}

float OrbitCamera::projectionYScale() const {
    return 1.0f / std::tan((direct_ ? dFovY_ : fovY_) * 0.5f);
}

bool cameraSelfTest() {
    OrbitCamera cam;
    cam.setAspect(640.0f / 360.0f);
    const Matrix4 base = cam.viewProjection();
    if (!finite(base) || !finite(cam.model())) return false;
    if (!std::isfinite(cam.distance()) || cam.distance() <= 0.0f) return false;

    cam.orbit(40.0f, 10.0f);
    if (!finite(cam.viewProjection()) || !differs(base, cam.viewProjection())) return false;
    if (cam.pitchDegrees() > 90.0f || cam.pitchDegrees() < -90.0f) return false;

    const float before = cam.distance();
    cam.zoom(2.0f);
    if (!(cam.distance() < before)) return false;
    for (int i = 0; i < 200; ++i) cam.zoom(10.0f);
    if (!(cam.distance() >= 0.44f)) return false;      // 下限钳制，可推进模型内部看内壁
    for (int i = 0; i < 400; ++i) cam.zoom(-10.0f);
    if (!(cam.distance() <= 3000.01f)) return false;   // 上限钳制（M-A5.4 500 / M-NG1 跟进 3000）
    if (!finite(cam.viewProjection())) return false;   // 大距离远平面自适应下投影仍有限

    cam.reset();
    if (differs(base, cam.viewProjection())) return false;   // reset 恢复默认（aspect 保持 640/360）
    cam.setAspect(1.0f);
    if (!differs(base, cam.viewProjection())) return false;  // aspect 真的进了投影矩阵
    cam.setAspect(-1.0f);
    if (!(cam.aspect() == 1.0f)) return false;               // 非法 aspect 被忽略
    cam.setAspect(640.0f / 360.0f);                          // 恢复 base 口径，pivot 还原断言才可比

    // M-NG1 跟进：pivot 生效 + 归零还原 + 非法值忽略。
    cam.setPivot(100.0f, -50.0f);
    if (!finite(cam.viewProjection()) || !differs(base, cam.viewProjection())) return false;
    cam.setPivot(std::nanf(""), std::nanf(""));              // NaN 静默忽略
    if (!finite(cam.viewProjection())) return false;
    cam.setPivot(0.0f, 0.0f);
    if (differs(base, cam.viewProjection())) return false;   // pivot=0 逐位还原（容差 1e-5）
    return true;
}

} // namespace nl::core
