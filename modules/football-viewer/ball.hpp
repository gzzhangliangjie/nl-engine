// game/ball.hpp — FOOT G1：GPF 球体解析物理移植（公共头）。
//
// 溯源：vi3itor/GameplayFootball src/onthepitch/ball.{hpp,cpp}
//       （Apache-2.0 / public domain）。CalculatePrediction 逐行移植（含注释位置），
//       渲染/声音/引擎节点面剥离——踢球声经 onKickSound / onGoalpostSound 钩子保留。
// 常量溯源：ball.cpp ctor（bounce 0.62 等 7 个）+ gamedefines.hpp（goal*/pitchHalf*）。

#pragma once

#include "game/gpf_math.hpp"

namespace gpf {

// ball.cpp ctor 逐字
struct BallConstants {
    float bounce = 0.62f;         // 1 = full bounce, 0 = no bounce
    float linearBounce = 0.06f;   // bigger = more brake force
    float drag = 0.015f;          // bigger = more
    float friction = 0.04f;       // bigger = more
    float linearFriction = 1.6f;  // bigger = more, arbitrary scale
    float gravity = -9.81f;
    float grassHeight = 0.025f;
};

struct BallSpatialInfo {
    V3 momentum;
    Quat rotation;
    BallSpatialInfo(const V3 &m, const Quat &r) : momentum(m), rotation(r) {}
};

class Ball {
public:
    explicit Ball(const BallConstants &constants = BallConstants());

    // ball.cpp:91-101 逐字（重设动量并重算预测）
    void Touch(const V3 &target);
    // ball.cpp:105-111 逐字
    void SetPosition(const V3 &target);
    // ball.cpp:114-117 逐字
    void SetMomentum(const V3 &target);
    // 上游测试场景直接灌成员的等价口（oracle 同款：rotation_ms/orientationBuffer = SetAngles）
    void SetRotationAngles(radian x, radian y, radian z);

    // ball.cpp:137-537 逐行移植。inGoal = match->IsBallInGoal() 由调用方在预测前喂入
    //（GPF 在 match 状态机里判；移植层解耦）。
    BallSpatialInfo CalculatePrediction(bool inGoal);

    // 预测轨迹（10ms 步；[0]=当前位置；[300] 未被上游写入——保持同语义）
    const V3 *GetPredictions() const { return predictions; }

    // FOOT G2b：固定 10ms 步推进真实位置（上游 match 每帧跑一次预测后把
    // momentum 回写：CalculatePrediction 返回 10ms 后动量——同款语义）。
    void StepPhysics();

    V3 GetPosition() const { return positionBuffer; }
    V3 GetMomentum() const { return momentum; }
    bool GetBallTouchesNet() const { return ballTouchesNet; }

    // 声音钩子（GPF goalpostsound->SetGain/Poke 与 TriggerBallTouchSound 语义）
    bool (*inGoalCallback)() = nullptr;  // 返回当前 IsBallInGoal 判定  // 由游戏仓喂：返回当前是否球已进门的判定
    void (*onKickSound)(float gain) = nullptr;
    void (*onGoalpostSound)(float gain) = nullptr;

private:
    BallConstants c;
    V3 positionBuffer;
    V3 momentum;
    Quat orientationBuffer;
    Quat rotation_ms;
    bool ballTouchesNet = false;
    V3 predictions[ballPredictionSize_ms / 10 + 1];
    Quat orientPrediction;  // 上游为 Vector3(经 operator=(Quat) 存欧拉角)；本仓直接存四元数，语义等价
};

} // namespace gpf
