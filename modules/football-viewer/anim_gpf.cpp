// game/anim_gpf.cpp — FOOT G2：.anim 解析实现（口径见 anim_gpf.hpp）。

#include "game/anim_gpf.hpp"

#include "game/skeleton.hpp"

#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>

namespace gpf_anim {

namespace {

// GPF 骨骼名 → 本仓 13 骨架名（GPF-FORMULAS §5 / player.object）
const char* kBoneMap[][2] = {
    {"body", "pelvis"},       {"middle", "trunk"},      {"neck", "head"},
    {"left_shoulder", "larm"}, {"right_shoulder", "rarm"},
    {"left_elbow", "lfore"},   {"right_elbow", "rfore"},
    {"left_thigh", "lthigh"},  {"right_thigh", "rthigh"},
    {"left_knee", "lshin"},    {"right_knee", "rshin"},
    {"left_ankle", "lfoot"},   {"right_ankle", "rfoot"},
};

} // namespace

LoadedClip loadGpfAnim(const std::string& path,
                       const std::vector<std::string>& skeletonBoneOrder) {
    LoadedClip result;

    std::ifstream f(path);
    if (!f) {
        result.error = "cannot open " + path;
        return result;
    }

    // GPF 名 → 本仓名
    std::map<std::string, std::string> boneMap;
    for (auto& pair : kBoneMap) boneMap[pair[0]] = pair[1];

    // 解析原始轨道（GPF 名 → 采样点；root=player 为位移）
    struct RawTrack {
        std::string bone;      // 已映射到本仓名；root = "player"
        bool isRoot = false;
        std::vector<float> times;
        std::vector<float> vals;  // quat: x y z w 平铺；root: x y z 平铺
    };
    std::map<std::string, RawTrack> raw;
    double maxFrame = 0.0;

    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t b = line.find_first_not_of(" \t");
        if (b == std::string::npos) continue;
        size_t e = line.find_last_not_of(" \t");
        std::string s = line.substr(b, e - b + 1);
        if (s.empty() || s[0] == '<' || s[0] == '#') continue;

        std::vector<std::string> parts;
        {
            std::stringstream ss(s);
            std::string tok;
            while (std::getline(ss, tok, ',')) parts.push_back(tok);
        }
        if (parts.size() < 6) continue;

        const std::string& gpfName = parts[0];
        auto it = boneMap.find(gpfName);
        const bool isRoot = (gpfName == "player");
        if (!isRoot && it == boneMap.end()) continue;  // 骨架外骨骼（finger 等）丢弃

        RawTrack& t = raw[isRoot ? "player" : it->second];
        t.bone = isRoot ? "player" : it->second;
        t.isRoot = isRoot;
        const size_t stride = isRoot ? 4 : 5;
        size_t i = 1;
        while (i + stride - 1 < parts.size()) {
            const double frame = std::strtod(parts[i].c_str(), nullptr);
            t.times.push_back(static_cast<float>(frame / 30.0));
            t.vals.push_back(static_cast<float>(std::strtod(parts[i + 1].c_str(), nullptr)));
            t.vals.push_back(static_cast<float>(std::strtod(parts[i + 2].c_str(), nullptr)));
            t.vals.push_back(static_cast<float>(std::strtod(parts[i + 3].c_str(), nullptr)));
            if (!isRoot)
                t.vals.push_back(static_cast<float>(std::strtod(parts[i + 4].c_str(), nullptr)));
            if (frame > maxFrame) maxFrame = frame;
            i += stride;
        }
    }

    if (maxFrame <= 0.0) {
        result.error = "no tracks parsed in " + path;
        return result;
    }

    result.clip.duration = static_cast<float>(maxFrame / 30.0);

    // 根位移 → nativeSpeed。max 轴语义：x=右，y=前，z=上 —— 位移取 x/y 两轴
    //（walk.anim 实测位移在 max Y：0 → -1.26 over 24 帧；z 是高度不参与水平速度）
    auto rootIt = raw.find("player");
    if (rootIt != raw.end() && rootIt->second.times.size() >= 2) {
        const RawTrack& r = rootIt->second;
        const size_t n = r.times.size();
        float dx = r.vals[(n - 1) * 3 + 0] - r.vals[0];
        float dy = r.vals[(n - 1) * 3 + 1] - r.vals[1];
        float disp = std::sqrt(dx * dx + dy * dy);
        result.nativeSpeed = disp / result.clip.duration;
    }

    // 轨道按骨架拓扑序输出（sampleClip out 与骨架骨骼序对齐）
    for (const std::string& bone : skeletonBoneOrder) {
        auto it = raw.find(bone);
        if (it == raw.end()) continue;  // 缺失骨骼 = identity（站立基线语义）
        const RawTrack& t = it->second;
        nl::anim::BoneTrack track;
        track.bone = bone;
        // 常量平移轨道 = 关节偏移（nl localToModel 用姿态平移做 FK，GPF 的 node 层级偏移职责移到这里）
        for (const game::JointDef& jd : game::kJointDefs) {
            if (std::string(jd.name) == bone) {
                track.translation.times.push_back(0.0f);
                track.translation.values.push_back({jd.tx, jd.ty, jd.tz});
                break;
            }
        }
        if (t.isRoot) {
            track.translation.times = t.times;
            track.translation.values.resize(t.times.size());
            // 位移已换算 y-up；根位移作为骨骼 translation 轨道（相对骨架原点=自身，不叠加 0.96）
            for (size_t k = 0; k < t.times.size(); ++k) {
                track.translation.values[k].x = t.vals[k * 3 + 0];
                track.translation.values[k].y = 0.0f;  // 根位移只取水平分量（垂直由物理管）
                track.translation.values[k].z = t.vals[k * 3 + 2];
            }
        } else {
            track.rotation.times = t.times;
            track.rotation.values.resize(t.times.size());
            for (size_t k = 0; k < t.times.size(); ++k) {
                track.rotation.values[k].x = t.vals[k * 4 + 0];
                track.rotation.values[k].y = t.vals[k * 4 + 1];
                track.rotation.values[k].z = t.vals[k * 4 + 2];
                track.rotation.values[k].w = t.vals[k * 4 + 3];
            }
        }
        result.clip.tracks.push_back(std::move(track));
    }

    result.valid = (nl::anim::validateClip(result.clip).empty());
    if (!result.valid) result.error = "clip invalid: " + nl::anim::validateClip(result.clip);
    return result;
}

} // namespace gpf_anim
