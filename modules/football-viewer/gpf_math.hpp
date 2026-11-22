// game/gpf_math.hpp — FOOT G1：GPF base/math 忠实移植（数值保序转写）。
//
// 溯源：vi3itor/GameplayFootball src/base/math/{Vector3,Quaternion}.{hpp,cpp}
//       （Bastiaan Konings Schuiling，public domain；Google fork 头为 Apache-2.0）。
// 移植纪律：逐函数保持运算顺序与精度口径（float real），blunted::clamp /
// NormalizedClamp / signSide 语义同 bluntmath.cpp。改动处（仅适配）逐行注释。
//
// 本头只覆盖 ball.cpp 所需子集；G2 起按需扩充。

#pragma once

#include <cmath>

namespace gpf {

typedef float real;
typedef float radian;

// bluntmath.cpp:64-70 逐字
inline real clamp(const real value, const real min, const real max) {
    if (min > value) return min;
    if (max < value) return max;
    return value;
}
// bluntmath.cpp:34-39 逐字（assert 去掉，headless 门禁不适用）
inline real NormalizedClamp(const real value, const real min, const real max) {
    real banana = clamp(value, min, max);
    banana = (banana - min) / (max - min);
    return banana;
}
// bluntmath.cpp:60-62 逐字
inline signed int signSide(real n) {
    return n >= 0 ? 1 : -1;
}
// bluntmath.hpp:21 逐字
const real pi = 3.1415926535897932384626433832795028841972f;

// GPF gamedefines.hpp:56, 271-279 逐字
const unsigned int ballPredictionSize_ms = 3000;
const float pitchHalfW = 55;
const float pitchHalfH = 36;
const float goalDepth = 2.55f;
const float goalHeight = 2.5f;
const float goalHalfWidth = 3.7f;

// ---- Vector3（ball.cpp 所需子集，运算顺序逐字）----
struct V3 {
    real coords[3];

    V3() { coords[0] = coords[1] = coords[2] = 0; }
    V3(real x, real y, real z) { coords[0] = x; coords[1] = y; coords[2] = z; }
    explicit V3(real xyz) { coords[0] = coords[1] = coords[2] = xyz; }  // GetNormalized(0) 的隐式转换面

    void Set(real xyz) { coords[0] = xyz; coords[1] = xyz; coords[2] = xyz; }
    void Set(real x, real y, real z) { coords[0] = x; coords[1] = y; coords[2] = z; }
    void Set(const V3 &v) { coords[0] = v.coords[0]; coords[1] = v.coords[1]; coords[2] = v.coords[2]; }

    V3 operator*(const real scalar) const { return V3(coords[0] * scalar, coords[1] * scalar, coords[2] * scalar); }
    V3 &operator*=(const real scalar) {
        coords[0] *= scalar; coords[1] *= scalar; coords[2] *= scalar;
        return *this;
    }
    V3 operator*(const V3 &scalar) const {
        return V3(coords[0] * scalar.coords[0], coords[1] * scalar.coords[1], coords[2] * scalar.coords[2]);
    }
    V3 operator+(const V3 &v) const {
        return V3(coords[0] + v.coords[0], coords[1] + v.coords[1], coords[2] + v.coords[2]);
    }
    V3 operator-(const V3 &v) const {
        return V3(coords[0] - v.coords[0], coords[1] - v.coords[1], coords[2] - v.coords[2]);
    }
    V3 operator-() const { return V3(-coords[0], -coords[1], -coords[2]); }
    V3 &operator+=(const V3 &v) {
        coords[0] += v.coords[0]; coords[1] += v.coords[1]; coords[2] += v.coords[2];
        return *this;
    }
    V3 &operator-=(const V3 &v) {
        coords[0] -= v.coords[0]; coords[1] -= v.coords[1]; coords[2] -= v.coords[2];
        return *this;
    }

    real GetDotProduct(const V3 &fac) const {
        return coords[0] * fac.coords[0] + coords[1] * fac.coords[1] + coords[2] * fac.coords[2];
    }
    V3 GetCrossProduct(const V3 &fac) const {
        return V3(coords[1] * fac.coords[2] - coords[2] * fac.coords[1],
                  coords[2] * fac.coords[0] - coords[0] * fac.coords[2],
                  coords[0] * fac.coords[1] - coords[1] * fac.coords[0]);
    }
    real GetLength() const { return std::sqrt(GetDotProduct(*this)); }
    V3 Get2D() const { return V3(coords[0], coords[1], 0); }
    V3 GetAbsolute() const {
        return V3(std::fabs(coords[0]), std::fabs(coords[1]), std::fabs(coords[2]));
    }
    // Vector3.cpp:170-179 逐字
    void Normalize(const V3 &ifNull) {
        if (std::fabs(coords[0]) < 0.000001f && std::fabs(coords[1]) < 0.000001f &&
            std::fabs(coords[2]) < 0.000001f) {
            coords[0] = ifNull.coords[0];
            coords[1] = ifNull.coords[1];
            coords[2] = ifNull.coords[2];
        } else {
            real f = 1.0f / std::sqrt(GetDotProduct(*this));
            coords[0] *= f;
            coords[1] *= f;
            coords[2] *= f;
        }
    }
    // Vector3.cpp:183-188 逐字
    void Normalize() {
        real f = 1.0f / std::sqrt(GetDotProduct(*this));
        coords[0] *= f;
        coords[1] *= f;
        coords[2] *= f;
    }
    // Vector3.cpp:206-216 逐字
    V3 GetNormalized(const V3 &ifNull) const {
        V3 tmp(*this);
        tmp.Normalize(ifNull);
        return tmp;
    }
    V3 GetNormalized() const {
        V3 tmp(*this);
        tmp.Normalize();
        return tmp;
    }
    // GetNormalized(0)：上游经隐式 ctor Vector3(real) 走 ifNull=(0,0,0) 路径，等价封装
    V3 GetNormalized(real ifNullScalar) const {
        return GetNormalized(V3(ifNullScalar));
    }
};

// ---- Quaternion（ball.cpp 所需子集；elements[0..3] = x y z w，运算顺序逐字）----
struct Quat {
    real elements[4];

    Quat() { elements[0] = elements[1] = elements[2] = 0; elements[3] = 1; }
    Quat(real x, real y, real z, real w) {
        elements[0] = x; elements[1] = y; elements[2] = z; elements[3] = w;
    }

    void Set(real x, real y, real z, real w) {
        elements[0] = x; elements[1] = y; elements[2] = z; elements[3] = w;
    }

    // Quaternion.cpp:133-139 逐字
    Quat operator*(const Quat &fac) const {
        Quat result;
        result.elements[0] = elements[3] * fac.elements[0] + elements[0] * fac.elements[3] + elements[1] * fac.elements[2] - elements[2] * fac.elements[1];
        result.elements[1] = elements[3] * fac.elements[1] + elements[1] * fac.elements[3] + elements[2] * fac.elements[0] - elements[0] * fac.elements[2];
        result.elements[2] = elements[3] * fac.elements[2] + elements[2] * fac.elements[3] + elements[0] * fac.elements[1] - elements[1] * fac.elements[0];
        result.elements[3] = elements[3] * fac.elements[3] - elements[0] * fac.elements[0] - elements[1] * fac.elements[1] - elements[2] * fac.elements[2];
        return result;
    }

    // Quaternion.cpp:314-321 逐字
    real GetMagnitude() const {
        if (elements[0] == 0.0f && elements[1] == 0.0f && elements[2] == 0.0f && elements[3] == 0.0f) return 0.0f;
        real magnitude = std::sqrt(elements[0] * elements[0] + elements[1] * elements[1] +
                                   elements[2] * elements[2] + elements[3] * elements[3]);
        if (magnitude < 0.000001) return 0.0f;
        return magnitude;
    }

    // Quaternion.hpp:75-78 逐字
    radian GetRotationAngle(const Quat &to) const {
        return 2.0f * std::acos(clamp(GetDotProduct(to), -1.0f, 1.0f));
    }

    // Quaternion.cpp:159-167 逐字
    Quat GetInverse() const {
        real fnorm = GetMagnitude();
        if (fnorm < 0.000001f) {
            return Quat(0, 0, 0, 1);  // QUATERNION_IDENTITY
        } else {
            real finvnorm = 1.0 / fnorm;
            return Quat(-elements[0] * finvnorm, -elements[1] * finvnorm,
                        -elements[2] * finvnorm, elements[3] * finvnorm);
        }
    }

    float GetDotProduct(const Quat &subject) const {
        return (elements[0] * subject.elements[0] + elements[1] * subject.elements[1] +
                elements[2] * subject.elements[2] + elements[3] * subject.elements[3]);
    }

    // Quaternion.cpp:323-336 逐字（近单位四元数分支是数值保真关键，勿简化）
    void Normalize() {
        double qmagsq = elements[0] * elements[0] + elements[1] * elements[1] +
                        elements[2] * elements[2] + elements[3] * elements[3];
        if (qmagsq < 0.000001f) {
            Set(0, 0, 0, 1);
        } else {
            if (std::fabs(1.0 - qmagsq) < 2.107342e-08) {
                scale(2.0 / (1.0 + qmagsq));
            } else {
                scale(1.0 / std::sqrt(qmagsq));
            }
        }
    }
    void scale(real factor) {
        elements[0] *= factor; elements[1] *= factor;
        elements[2] *= factor; elements[3] *= factor;
    }
    Quat GetNormalized() const {
        Quat tmp(*this);
        tmp.Normalize();
        return tmp;
    }

    // Quaternion.cpp:197-227 逐字（注意 x/y/z 轴映射非常规——勿"修正"）
    void GetAngles(radian &X, radian &Y, radian &Z) const {
        int x = 0;
        int y = 2;
        int z = 1;

        float singularityTest = elements[x] * elements[y] + elements[z] * elements[3];
        if (singularityTest > 0.49999 || singularityTest < -0.49999) { // north and south pole
            if (singularityTest > 0) {
                Z = 2 * std::atan2(elements[x], elements[z]);
                Y = pi * 0.5;
            }
            if (singularityTest < 0) {
                Z = -2 * std::atan2(elements[x], elements[z]);
                Y = -pi * 0.5;
            }
            X = 0;
            return;
        }
        real sqx = elements[x] * elements[x];
        real sqy = elements[y] * elements[y];
        real sqz = elements[z] * elements[z];
        Z = std::atan2(2 * elements[y] * elements[3] - 2 * elements[x] * elements[z],
                       1 - 2 * sqy - 2 * sqz);
        Y = std::asin(2 * elements[x] * elements[y] + 2 * elements[z] * elements[3]);
        X = std::atan2(2 * elements[x] * elements[3] - 2 * elements[y] * elements[z],
                       1 - 2 * sqx - 2 * sqz);
    }

    // Quaternion.cpp:228-241 逐字
    void SetAngles(radian X, radian Y, radian Z) {
        float c1 = std::cos(Y / 2.0);
        float s1 = std::sin(Y / 2.0);
        float c2 = std::cos(Z / 2.0);
        float s2 = std::sin(Z / 2.0);
        float c3 = std::cos(X / 2.0);
        float s3 = std::sin(X / 2.0);
        float c1c2 = c1 * c2;
        float s1s2 = s1 * s2;
        elements[3] = c1c2 * c3 - s1s2 * s3;
        elements[0] = c1c2 * s3 + s1s2 * c3;
        elements[1] = s1 * c2 * c3 + c1 * s2 * s3;
        elements[2] = c1 * s2 * c3 - s1 * c2 * s3;
    }

    // Quaternion.cpp:284-293 逐字
    void SetAngleAxis(const radian &rfangle, const V3 &rkaxis) {
        radian fhalfangle = 0.5f * rfangle;
        real fsin = std::sin(fhalfangle);
        elements[0] = fsin * rkaxis.coords[0];
        elements[1] = fsin * rkaxis.coords[1];
        elements[2] = fsin * rkaxis.coords[2];
        elements[3] = std::cos(fhalfangle);
    }

    // Quaternion.cpp:295-312 逐字
    void GetAngleAxis(radian &rfangle, V3 &rkaxis) const {
        rfangle = 2.0f * std::acos(elements[3]);
        double div = std::sqrt(1.0f - elements[3] * elements[3]);
        if (div < 0.000001f) {
            rkaxis.coords[0] = elements[0];
            rkaxis.coords[1] = elements[1];
            rkaxis.coords[2] = elements[2];
        } else {
            rkaxis.coords[0] = elements[0] / div;
            rkaxis.coords[1] = elements[1] / div;
            rkaxis.coords[2] = elements[2] / div;
        }
    }

    // Quaternion.cpp:403-406 逐字
    Quat GetRotationTo(const Quat &to) const {
        return to * GetInverse();
    }

    // Quaternion.cpp:408-425 逐字
    Quat GetRotationMultipliedBy(float factor) const {
        Quat result;
        V3 axis;
        radian angle;
        GetAngleAxis(angle, axis);
        if (angle > pi) angle -= 2.0f * pi; // range -pi .. pi
        angle = std::fmod(angle * factor, 2.0f * pi);
        result.SetAngleAxis(angle, axis);
        return result.GetNormalized();
    }
};

} // namespace gpf
