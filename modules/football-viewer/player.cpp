// game/player.cpp — FOOT G2：Player 实现（积分器/动画/FK/滑移率）。

#include "game/player.hpp"

#include "game/gpf_math.hpp"

#include <algorithm>
#include <cstdio>
#include <cmath>

namespace game {

using gpf::clamp;   // GPF 数学的 clamp（ball 同款语义）

namespace {
inline float wrapAngleDiff(float a) {
    while (a > 3.14159265f) a -= 6.28318531f;
    while (a < -3.14159265f) a += 6.28318531f;
    return a;
}
} // namespace

Player::Player() {
    skeleton_ = buildPlayerSkeleton();
    lfoot_ = lfootIndex(skeleton_);
    rfoot_ = rfootIndex(skeleton_);
}

bool Player::loadClips(const std::string& animsDir) {
    const char* kClips[] = {"idle", "walk", "sprint", "dribble", "accel", "decel"};
    for (const char* name : kClips) {
        auto loaded = gpf_anim::loadGpfAnim(animsDir + "/" + name + ".anim",
                                            skeleton_.boneNames);
        if (!loaded.valid) {
            std::fprintf(stderr, "[g2] clip %s INVALID: %s\n", name, loaded.error.c_str());
            continue;  // dribble/accel/decel 可缺
        }
        clips_[name] = std::move(loaded);
    }
    // 诊断：walk 的轨道数 / nativeSpeed / 大腿旋转首帧
    if (clips_.count("walk")) {
        const auto& c = clips_["walk"].clip;
        std::size_t ti = nl::anim::findTrackIndex(c, "lthigh");
        std::fprintf(stderr, "[g2] walk native=%.2f tracks=%zu lthigh=%zu rotKeys=%zu q0=%.3f,%.3f,%.3f,%.3f\n",
                     clips_["walk"].nativeSpeed, c.tracks.size(), ti,
                     ti < c.tracks.size() ? c.tracks[ti].rotation.times.size() : 999,
                     ti < c.tracks.size() && !c.tracks[ti].rotation.values.empty() ? c.tracks[ti].rotation.values[0].x : -9.f,
                     ti < c.tracks.size() && !c.tracks[ti].rotation.values.empty() ? c.tracks[ti].rotation.values[0].y : -9.f,
                     ti < c.tracks.size() && !c.tracks[ti].rotation.values.empty() ? c.tracks[ti].rotation.values[0].z : -9.f,
                     ti < c.tracks.size() && !c.tracks[ti].rotation.values.empty() ? c.tracks[ti].rotation.values[0].w : -9.f);
    }
    return clips_.count("idle") && clips_.count("walk") && clips_.count("sprint");
}

float Player::currentNativeSpeed() const {
    auto it = clips_.find(currentClip_);
    return it != clips_.end() ? it->second.nativeSpeed : 0.0f;
}

void Player::pickClip() {
    const char* name = "idle";
    switch (loco_) {
        case LocoClass::Sprint:  name = "sprint";  break;
        case LocoClass::Walk:    name = "walk";    break;
        case LocoClass::Dribble: name = "walk";    break;  // dribble clip 载入后换
        case LocoClass::Idle:    name = "idle";    break;
    }
    if (clips_.count(name)) {
        if (currentClip_ != name) {
            currentClip_ = name;
            animTime_ = 0.0f;
            prevValid_ = false;
        }
    } else if (!clips_.count(currentClip_)) {
        currentClip_ = "idle";
        animTime_ = 0.0f;
        prevValid_ = false;
    }
}

void Player::integrateAnim(float dt, float desiredVelo, float desiredDirX, float desiredDirZ) {
    const gpf_anim::LoadedClip& clip = clips_[currentClip_];
    const float animVelo = clip.nativeSpeed;

    // 上游 2322 行：adaptedAnimVelo = clamp(desired, animVelo − maxSlower, animVelo + maxFaster)
    const float maxSlower = 1.6f;   // 触球帧 1.2 —— G3 接入
    float maxFaster = 0.0f;
    if (vel_ > animVelo) maxFaster = std::min(1.0f, vel_ - animVelo);  // 已更快，允许维持
    if (desiredVelo > animVelo) maxFaster = std::max(maxFaster, desiredVelo - animVelo);
    float adaptedAnimVelo = clamp(desiredVelo, animVelo - maxSlower, animVelo + maxFaster);

    // mod_MaxCornering mode1：急转弯掉速（Godot 校准阈值 0.4）
    if (vel_ > kIdleDribbleSwitch && desiredVelo > kIdleDribbleSwitch) {
        float curVX = std::sin(heading_) * vel_;
        float curVZ = std::cos(heading_) * vel_;
        float dot = (curVX * desiredDirX + curVZ * desiredDirZ) / (vel_ + 0.0001f);
        float ang = std::acos(clamp(dot, -1.0f, 1.0f));
        if (ang > 0.4f) {
            adaptedAnimVelo *= 1.0f - clamp((ang - 0.4f) / gpf::pi * 3.0f, 0.0f, 1.0f);
        }
    }

    // mod_MaxChange：加速度/减速度 20 m/s² 封顶（上游 maxAccelMPS/maxDecelMPS）
    float newVelo = clamp(adaptedAnimVelo, vel_ - 20.0f * dt, vel_ + 20.0f * dt);

    // mod_AirResistance：> 1.8 m/s 段线性等效 2.5 m/s²（Godot 校准）
    if (newVelo > kIdleDribbleSwitch) {
        newVelo = std::max(kIdleDribbleSwitch, newVelo - 2.5f * dt);
    }

    // heading 转向：角速度随速度衰减（高速难转；掉速由 maxCornering 承担）
    if (desiredVelo > 0.1f) {
        float want = std::atan2(desiredDirX, desiredDirZ);
        float diff = wrapAngleDiff(want - heading_);
        float turnRate = 14.0f / (1.0f + vel_ * 0.25f);
        heading_ += diff * std::min(1.0f, turnRate * dt);
    }

    vel_ = newVelo;
    x_ += std::sin(heading_) * vel_ * dt;
    z_ += std::cos(heading_) * vel_ * dt;
}

void Player::accumulateSlip(float dt) {
    if (!nl::anim::sampleClip(clips_[currentClip_].clip, animTime_, localPose_)) return;
    if (!nl::anim::localToModel(localPose_, skeleton_, modelPose_)) return;
    {
        static int dbgN = 0;
        if (dbgN < 4 && vel_ > 1.0f) {
            FILE* f = fopen("g2_rot_dump.txt", "a");
            if (f) {
                const auto& q = localPose_[7].rotation;  // lthigh
                std::fprintf(f, "t=%.3f localSize=%zu skelBones=%zu modelSize=%zu\n",
                             animTime_, localPose_.size(), skeleton_.boneCount(), modelPose_.size());
                for (std::size_t bi = 0; bi < modelPose_.size() && bi < 13; ++bi) {
                    const auto& t = modelPose_[bi].translation;
                    std::fprintf(f, "  bone[%zu]=%s model=(%.3f,%.3f,%.3f)\n",
                                 bi, skeleton_.boneNames[bi].c_str(), t.x, t.y, t.z);
                }
                fclose(f);
            }
            ++dbgN;
        }
    }

    // 本帧两脚世界位（玩家原点 + 骨架 model 平移）
    float fw[2][2];
    float fy[2];
    const std::size_t feet[2] = {lfoot_, rfoot_};
    for (int k = 0; k < 2; ++k) {
        fw[k][0] = x_ + modelPose_[feet[k]].translation.x;
        fw[k][1] = z_ + modelPose_[feet[k]].translation.z;
        fy[k] = modelPose_[feet[k]].translation.y;
    }

    if (prevValid_) {
        for (int k = 0; k < 2; ++k) {
            if (fy[k] < 0.18f) {  // 触地
                float dx = fw[k][0] - prevFoot_[k][0];
                float dz = fw[k][1] - prevFoot_[k][1];
                float slip = std::sqrt(dx * dx + dz * dz) / std::max(dt, 0.0001f);
                slip_.plantedFrames += 1.0;
                slip_.slipSum += slip;
            }
        }
    }
    prevFoot_[0][0] = fw[0][0]; prevFoot_[0][1] = fw[0][1];
    prevFoot_[1][0] = fw[1][0]; prevFoot_[1][1] = fw[1][1];
    prevValid_ = true;
    {
        static int n = 0;
        if (vel_ > 3.0f && n % 3 == 0) {
            FILE* f = fopen("g2_footpath.txt", "a");
            if (f) {
                std::fprintf(f, "%.3f %.3f %.3f %.3f %.3f\n",
                             animTime_, modelPose_[lfoot_].translation.x,
                             modelPose_[lfoot_].translation.y,
                             modelPose_[lfoot_].translation.z, vel_);
                fclose(f);
            }
        }
        ++n;
    }
}

void Player::step(float desiredSpeed, float desiredDirX, float desiredDirZ) {
    const float dt = 0.01f;  // GPF 10ms 固定步

    // 档位（gamedefines 阈值）
    if (desiredSpeed >= kWalkSprintSwitch) loco_ = LocoClass::Sprint;
    else if (desiredSpeed >= kIdleDribbleSwitch) loco_ = LocoClass::Walk;
    else loco_ = LocoClass::Idle;

    pickClip();
    integrateAnim(dt, desiredSpeed, desiredDirX, desiredDirZ);
    accumulateSlip(dt);

    // 动画推进：播放速率 = 玩家速度 / clip nativeSpeed（防滑步关键）
    const gpf_anim::LoadedClip& clip = clips_[currentClip_];
    const float native = std::max(clip.nativeSpeed, 0.6f);
    const float rate = (vel_ > kIdleDribbleSwitch) ? clamp(vel_ / native, 0.55f, 8.0f) : 1.0f;  // 上限放宽：native 与 vel 比值可达 3+（walkD000 native=1.575）
    animTime_ += dt * rate;
}

} // namespace game
