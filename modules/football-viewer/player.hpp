// game/player.hpp — FOOT G2：GPF 移动积分器移植 + 动画驱动 + 脚步滑移率。
//
// 溯源：humanoidbase.cpp Process() 核心段（2230-2420）忠实子集：
//   - adaptedAnimVelo = clamp(desired, animVelo − maxSlower, animVelo + maxFaster)
//     （maxSlower 1.6/触球 1.2——上游 ball.cpp touch 分支在 G3 接）
//   - mod_MaxChange：速度变化 20 m/s² 封顶（GPF maxAccelMPS/maxDecelMPS；
//     curve ramp 160ms 细化留 G8，本步用恒定上限——Godot 校准 trio）
//   - mod_MaxCornering mode1：急转弯掉速（超角 → 按比例扣速度）
//   - mod_AirResistance：>1.8 m/s 线性等效 2.5 m/s²（Godot 校准）
//   - 速度档位切换阈值 1.8/4.2/6.0（gamedefines.hpp）+ clip 按档位选择
//   - 播放速率 = 玩家速度 / clip nativeSpeed（防滑步关键：脚贴地速度=位移速度）
//
// 滑移率：触地帧（脚模型 y < 阈值）内脚底水平速度均值——G8 收紧到 ≈0。

#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "game/anim_gpf.hpp"
#include "game/skeleton.hpp"
#include "nl/anim/anim.hpp"
#include "nl/anim/skeleton.hpp"

namespace game {

enum class LocoClass { Idle, Dribble, Walk, Sprint };

struct SlipStats {
    double plantedFrames = 0;
    double slipSum = 0;          // m/s 累计
    double avg() const { return plantedFrames > 0 ? slipSum / plantedFrames : 0.0; }
};

class Player {
public:
    Player();

    // 加载步态 clips（idle/walk/sprint 必需；dribble/accel/decel 可缺）
    bool loadClips(const std::string& animsDir);

    // 每固定步（10ms）推进：desiredDir 单位向量，desiredSpeed m/s
    void step(float desiredSpeed, float desiredDirX, float desiredDirZ);

    // 状态读取
    float x() const { return x_; }
    float z() const { return z_; }
    float speed() const { return vel_; }   // 水平速度标量
    float heading() const { return heading_; }
    const std::vector<nl::anim::BonePose>& modelPose() const { return modelPose_; }
    const nl::anim::Skeleton& skeleton() const { return skeleton_; }

    LocoClass loco() const { return loco_; }
    float animTime() const { return animTime_; }
    float currentNativeSpeed() const;
    const SlipStats& slip() const { return slip_; }
    void resetSlip() { slip_ = SlipStats{}; }

    // 速度档位阈值（gamedefines.hpp:24-26 逐字）
    static constexpr float kIdleDribbleSwitch = 1.8f;
    static constexpr float kDribbleWalkSwitch = 4.2f;
    static constexpr float kWalkSprintSwitch = 6.0f;

private:
    void pickClip();                          // 档位 -> clip（加速度过渡 clip G2 后半接）
    void integrateAnim(float dt, float desiredVelo, float desiredDirX, float desiredDirZ);
    void accumulateSlip(float dt);

    nl::anim::Skeleton skeleton_;
    std::size_t lfoot_ = 0, rfoot_ = 0;
    std::map<std::string, gpf_anim::LoadedClip> clips_;

    // clip 状态
    std::string currentClip_;
    float animTime_ = 0.0f;
    std::vector<nl::anim::BonePose> localPose_, modelPose_;
    float prevFoot_[2][2] = {{0, 0}, {0, 0}};  // 上帧两脚世界位（滑移差分）
    bool prevValid_ = false;
    bool slipDebugOnce_ = false;

    // 运动状态
    float x_ = 0.f, z_ = 0.f;
    float vel_ = 0.f;             // 水平速度标量（沿 heading）
    float heading_ = 0.f;         // 弧度（绕 y）
    LocoClass loco_ = LocoClass::Idle;

    SlipStats slip_;
    bool firstPose_ = true;
};

} // namespace game
