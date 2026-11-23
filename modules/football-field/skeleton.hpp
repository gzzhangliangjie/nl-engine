// game/skeleton.hpp — FOOT G2：13 骨骼骨架（player.object 平移逐字转录）。
//
// 拓扑序（parent 在前）满足 nl::anim::Skeleton 硬规则；restPose = 关节平移偏移
// （glb 装配脚本 build_player_glb.py JOINTS 同源），旋转 rest = identity
// （动画四元数即关节局部旋转——GPF humanoid nodeMap 同构）。

#pragma once

#include <vector>

#include "nl/anim/anim.hpp"
#include "nl/anim/skeleton.hpp"

namespace game {

// GPF .anim 骨骼名 → 本仓名（anim_gpf 同表；供加载器外的检查用）
extern const char* kGpfToSkeleton[][2];

// 关节偏移表（player.object 转录；anim_gpf 补常量平移轨道与骨架构建共用一份）
struct JointDef {
    const char* name;
    const char* parent;   // nullptr = 根
    float tx, ty, tz;
};
extern const JointDef kJointDefs[13];

// 构建骨架（pelvis 根 + trunk/head/双臂双前臂/双大腿双小腿双足）
nl::anim::Skeleton buildPlayerSkeleton();

// 脚部骨骼下标（滑移率测量点）
std::size_t lfootIndex(const nl::anim::Skeleton& s);
std::size_t rfootIndex(const nl::anim::Skeleton& s);

} // namespace game
