// game/anim_gpf.hpp — FOOT G2：GPF .anim 文本 → nl::anim::AnimClip 运行时加载器。
//
// 溯源：GPF .anim 格式（media/animations/templates/*.anim；30fps 逐骨骼四元数关键帧，
// "player" 行为根位移）。解析口径与 football-tools anim-convert / Godot anim_loader.gd 一致。
// 骨骼名映射：GPF 名（body/middle/neck/left_shoulder...）→ 本仓骨架名（pelvis/trunk/...），
// 轨道按骨架拓扑序重排——sampleClip 输出即可直接喂 localToModel。
// 根位移轴换算：max (x, y=forward, z=up) → y-up (x, z, -y)。
//
// 附加产出：nativeSpeed（根位移时长均速）——GPF 移动积分器的播放速率基准（防滑步关键）。

#pragma once

#include <string>

#include "nl/anim/anim.hpp"

namespace gpf_anim {

struct LoadedClip {
    nl::anim::AnimClip clip;
    float nativeSpeed = 0.0f;   // m/s：根位移总长 / duration（循环 clips 的直线近似）
    bool valid = false;
    std::string error;
};

// 解析 GPF .anim 文本。skeletonBoneOrder = 目标骨架骨骼名（拓扑序），
// clip 轨道按该顺序输出；GPF 有而骨架没有的骨骼被丢弃，骨架必需而 clip 缺的骨骼
// 不补轨道（sampleClip 对空轨道回 identity——站立基线语义）。
LoadedClip loadGpfAnim(const std::string& path,
                       const std::vector<std::string>& skeletonBoneOrder);

} // namespace gpf_anim
