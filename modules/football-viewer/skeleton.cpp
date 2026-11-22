// game/skeleton.cpp — FOOT G2：骨架构建实现。

#include "game/skeleton.hpp"

namespace game {

const char* kGpfToSkeleton[][2] = {
    {"body", "pelvis"},       {"middle", "trunk"},      {"neck", "head"},
    {"left_shoulder", "larm"}, {"right_shoulder", "rarm"},
    {"left_elbow", "lfore"},   {"right_elbow", "rfore"},
    {"left_thigh", "lthigh"},  {"right_thigh", "rthigh"},
    {"left_knee", "lshin"},    {"right_knee", "rshin"},
    {"left_ankle", "lfoot"},   {"right_ankle", "rfoot"},
};

const JointDef kJointDefs[13] = {
    {"pelvis", nullptr, 0.f, 0.96f, 0.f},
    {"trunk",  "pelvis", 0.f, 0.15f, 0.f},
    {"head",   "trunk",  0.f, 0.5f, 0.03f},
    {"larm",   "trunk",  0.16f, 0.48f, 0.01f},
    {"rarm",   "trunk", -0.16f, 0.48f, 0.01f},
    {"lfore",  "larm",  -0.01f, -0.33f, 0.f},
    {"rfore",  "rarm",   0.01f, -0.33f, 0.f},
    {"lthigh", "pelvis", 0.087f, -0.01f, 0.f},
    {"rthigh", "pelvis", -0.087f, -0.01f, 0.f},
    {"lshin",  "lthigh", 0.f, -0.42f, 0.f},
    {"rshin",  "rthigh", 0.f, -0.42f, 0.f},
    {"lfoot",  "lshin",  0.f, -0.44f, 0.04f},
    {"rfoot",  "rshin",  0.f, -0.44f, 0.04f},
};

nl::anim::Skeleton buildPlayerSkeleton() {
    using nl::anim::BonePose;
    nl::anim::Skeleton s;
    std::vector<std::string> index;  // 名 → 下标
    for (const JointDef& d : kJointDefs) {
        s.boneNames.push_back(d.name);
        if (d.parent == nullptr) {
            s.parentIndices.push_back(-1);
        } else {
            int idx = -1;
            for (size_t i = 0; i < index.size(); ++i)
                if (index[i] == d.parent) idx = static_cast<int>(i);
            s.parentIndices.push_back(idx);
        }
        BonePose rest;
        rest.translation.x = d.tx;
        rest.translation.y = d.ty;
        rest.translation.z = d.tz;
        s.restPose.push_back(rest);
        index.push_back(d.name);
    }
    return s;
}

std::size_t lfootIndex(const nl::anim::Skeleton& s) {
    return nl::anim::findBoneIndex(s, "lfoot");
}

std::size_t rfootIndex(const nl::anim::Skeleton& s) {
    return nl::anim::findBoneIndex(s, "rfoot");
}

} // namespace game
