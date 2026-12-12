#define NOMINMAX           // min/max macro guard (main.cpp parity)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "json.hpp"                // M-TOOL1：NFX1 doc ↔ msgpack Value 桥（nl_core PUBLIC tinygltf 链）
#include "nl/core/assert.hpp"
#include "nl/core/camera.hpp"
#include "nl/core/console.hpp"
#include "nl/core/game_clock.hpp"  // P8 M-GL1：双帧模型（逻辑帧 60Hz accumulator）
#include "nl/core/lod_error.hpp"
#include "nl/core/log.hpp"
#include "nl/core/paths.hpp"  // 发版打包：路径双层解析（B1 拍板 2026-11-15）
#include "nl/core/file_dialog.hpp"  // M-ABS0：原生文件/文件夹对话框（NFDe）
#include "nl/core/gamepad.hpp"      // M-ABS1：手柄震动（XInput 槽位寻址）
#include "nl/core/modes.hpp"
#include "nl/core/ktx2.hpp"  // M-RG1：KTX2 只读解析自检
#include "nl/core/hotwatch.hpp"  // M-EFF1：资产热重载监听自检
#include "nl/core/profiler.hpp"    // M-TR0：NL_PROFILE_* 薄封装（OFF 空转）
#include "nl/core/weather.hpp"     // M-WEA1：天气链（evaluateWeather 纯函数消费）
#include "nl/core/profiler_memory.hpp"  // M-TR1 K2：进程内存查询（始终可用）
#include "renderdoc_app.h"              // M-TR2：RenderDoc 进程内抓帧（单头，零链接）
#include "nl/core/input.hpp"       // P8 M-I2：input-hud 模式（注入路径；单消费者铁律）
#include "nl/core/action_map.hpp"  // P8 M-I2：驾驶映射表（默认组态 + 冻结值快照）
#include "nl/core/window.hpp"
#include "nl/scene/AssetName.hpp"  // M-SC7：白名单单源（本 lambda 原为语义复制点）
#include "nl/core/meshlet_io.hpp"  // M-E5：scene.getMaterials 读 .nmesh NSUB 子网格/材质表
#include "nl/renderer/editor.hpp"
#include "nl/renderer/nav_panel.hpp"   // P8 M-N2：--nav-panel 面板（ImGui 在 renderer 内）
#include "nl/nav/Nav.hpp"              // P8 M-N2：面板烘焙（nl/nav 纯 CPU 集成层）
#include "nl/nav/Arena.hpp"            // P8 M-N6：--nav-crowd 合成 arena 几何
#include "nl/nav/Crowd.hpp"            // P8 M-N6：增量 Crowd 配置（固定 dt）
#include "nl/nav/NavAgentSystem.hpp"   // P8 M-N6：E1 ECS 固定步长系统
#include "nl/scene/NavAgentComponent.hpp"  // P8 M-N6：E1 ECS NavAgent 组件
#include "nl/audio/DebugController.hpp"  // P8 M-S2：audio.* CVar 注册（零图形）
#include "nl/core/camera_director.hpp"    // M-D3 Q-D3-4: ChassisState hook
#include "camera_mode.hpp"                 // P8 M-CAM b-segment：ViewerCamera 调度封装（orbit/free/chase/track）
#include "pick.hpp"                        // M-I4：屏幕拾取（--pick / --pick-at；纯 CPU 反投影 + slab AABB）
#include "nl/audio/AudioWorld.hpp"       // P8 M-GL2/M-S3：场景音频（声源挂实体）
#include "nl/renderer/renderer.hpp"
#include "nl/physics/World.hpp"   // M-P3：物理调试场景（DebugScene，PIMPL 把 Jolt 头挡在 cpp 内）
#include "nl/physics/query.hpp"   // M-W2A：script 查询夹具世界（QueryScene，M-PQ0 探针）
#include "nl/sprite/sprite_desc.hpp"  // M-SP1：--sprite-demo（SpriteDesc POD，帧内确定性阵列）
#include "nl/net/Sync.hpp"        // NET M-NET2：同步层会话（服务器权威最小闭环）
#include "nl/scene/Component.hpp"   // M-E1b.0：--scene 组件库注册 + World 反序列化
#include "nl/scene/System.hpp"      // M-E1b.5：SpinSystem（Write/Read 读写集系统）
#include "nl/scene/TrafficCarComponent.hpp"  // P8 M-T3：--traffic-city 交通车组件
#include "nl/scene/SignalLampComponent.hpp"  // P8 M-T4：红绿灯摆件组件
#include "nl/traffic/TrafficCarSystem.hpp"   // P8 M-T3：ECS 交通车系统
#include "nl/scene/World.hpp"
#include "nl/script/Vm.hpp"         // M-GL4：--script 脚本宿主（OnTick 接逻辑帧）
#include "nl/script/ScriptHost.hpp"
#include "nl/script/Bindings.hpp"   // ecsSetWorld（宿主侧 World 绑定）
#include "nl/core/crash.hpp"        // M-CRASH0：进程级崩溃捕获（main 第一行 install）
#include <algorithm>
#include <array>      // P8 M-N3 补充：NavPanel 障碍/折线 POD 数组的镜像
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>              // M-E1b.0：--scene 场景文件直读
#include <functional>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>   // NET M-NET2：client interp 日志 tick 去重
#include "rpc_bridge.hpp"
#include "embed_window.hpp"
#include "viewer_internal.hpp"  // M-RF1：共享声明（ns 由 hpp 提供）

namespace nl::renderer::detail {  // M-RF1: same ns as hpp declarations



// ---------------------------------------------------------------------------
// P8 M-GL3：渲染帧插值（帧间插值，alpha = accumulator/step）。
// 参考口径（2026-11-10 实读）：bevy v0.16.1 crates/bevy_time/src/fixed.rs:178-183
// —— Fixed 时钟暴露 overstep()/timestep() 分数即插值 alpha（与 GameClock::alpha()
// 同构）；bevy core 全树无内建 transform 插值器（git ls-tree 0 命中，插值本体是
// 社区 crate bevy_transform_interpolation）。采用其公开设计纪律：插值结果
// **渲染专用、绝不回写 sim state**（组件态只在逻辑帧内变化）。Carrot/UE 不插值
// （PLAN §3 既有结论）。世界空间 TRS 插值（非局部递归）：E1a 层级子实体无需重算
// 父链；均匀 scale 场景下分解严格成立（与 Component::setWorldTransform 同口径）。
// 截图模式恒走不插值原路径（截图=确定性产物，PNG 与不插值逐字节同）；
// 插值数值证据走捕获帧 probe 日志（verify.py 孪生复算）。
// ---------------------------------------------------------------------------
struct WorldSample {
    nl::math::Vec3 pos{};
    nl::math::Quat rot{};
    nl::math::Vec3 scale{1.0f, 1.0f, 1.0f};
};

static WorldSample decomposeWorldTRS(const nl::math::Mat4& m) {
    WorldSample s;
    s.pos = {m.m[12], m.m[13], m.m[14]};
    const float sx = std::sqrt(m.m[0] * m.m[0] + m.m[1] * m.m[1] + m.m[2] * m.m[2]);
    const float sy = std::sqrt(m.m[4] * m.m[4] + m.m[5] * m.m[5] + m.m[6] * m.m[6]);
    const float sz = std::sqrt(m.m[8] * m.m[8] + m.m[9] * m.m[9] + m.m[10] * m.m[10]);
    s.scale = {sx, sy, sz};
    if (sx < 1e-8f || sy < 1e-8f || sz < 1e-8f) return s;  // 退化：单位旋转
    const float r[3][3] = {
        {m.m[0] / sx, m.m[4] / sy, m.m[8] / sz},
        {m.m[1] / sx, m.m[5] / sy, m.m[9] / sz},
        {m.m[2] / sx, m.m[6] / sy, m.m[10] / sz},
    };
    const float tr = r[0][0] + r[1][1] + r[2][2];
    nl::math::Quat q{};   // Quat{} = identity（quatIdentity 同默认）
    if (tr > 0.0f) {
        const float t = std::sqrt(tr + 1.0f) * 2.0f;
        q.w = 0.25f * t;
        q.x = (r[2][1] - r[1][2]) / t;
        q.y = (r[0][2] - r[2][0]) / t;
        q.z = (r[1][0] - r[0][1]) / t;
    } else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) {
        const float t = std::sqrt(1.0f + r[0][0] - r[1][1] - r[2][2]) * 2.0f;
        q.w = (r[2][1] - r[1][2]) / t;
        q.x = 0.25f * t;
        q.y = (r[0][1] + r[1][0]) / t;
        q.z = (r[0][2] + r[2][0]) / t;
    } else if (r[1][1] > r[2][2]) {
        const float t = std::sqrt(1.0f + r[1][1] - r[0][0] - r[2][2]) * 2.0f;
        q.w = (r[0][2] - r[2][0]) / t;
        q.x = (r[0][1] + r[1][0]) / t;
        q.y = 0.25f * t;
        q.z = (r[1][2] + r[2][1]) / t;
    } else {
        const float t = std::sqrt(1.0f + r[2][2] - r[0][0] - r[1][1]) * 2.0f;
        q.w = (r[1][0] - r[0][1]) / t;
        q.x = (r[0][2] + r[2][0]) / t;
        q.y = (r[1][2] + r[2][1]) / t;
        q.z = 0.25f * t;
    }
    s.rot = nl::math::normalizeQuat(q);
    return s;
}

// ---------------------------------------------------------------------------
// M-E1b.0：ECS 场景模式（--scene <file>）。场景文件不是 assets 白名单资产，
// 按传入路径直读；组件库显式注册后 World::deserialise（负向 = 用法错误码 2，
// 与 nanite-scene deserialise-check 口径一致），O(N) 遍历实体收集
// SceneObjectDesc / SceneLightDesc，sceneMode=true 的 Renderer + loadEcsScene。
// ---------------------------------------------------------------------------

// ---- M-SC6：相机适配源（nl::script::CameraSource 函数指针实现；ctx = &ViewerCamera）----
// 模式感知落点（Bindings.hpp 口径）：orbit = yaw/pitch + dist=|eye|（pivot 原点球坐标
// 口径）经 ViewerCamera::setOrbit（自带 seedFromOrbit，切姿不跳变）；free = setPose
// 直接落；chase = snapEyeTo + setPitch（yaw 由车体航向驱动，脚本 yaw 入参忽略——
// Chase 跟车语义）；track = 轨迹数据主权，脚本不可写 → kCamModeUnsupported。
// setFov clamp [20,120]（OrbitCamera::setFovYDegrees 同口径）后透传（模式统一生效）。
static void camSourceGetPose(void* ctx, float outEye[3], float* outYawDeg, float* outPitchDeg,
                             float* outFovY, int* outMode) {
    auto& c = *static_cast<nl::viewer::ViewerCamera*>(ctx);
    c.eyePosition(outEye);
    if (outYawDeg) *outYawDeg = c.yawDegrees();
    if (outPitchDeg) *outPitchDeg = c.pitchDegrees();
    if (outFovY) *outFovY = c.fovYDegrees();
    if (outMode) *outMode = static_cast<int>(c.modeOf());
}
static int camSourceSetPose(void* ctx, const float eye[3], float yawDeg, float pitchDeg) {
    using namespace nl::script;
    auto& c = *static_cast<nl::viewer::ViewerCamera*>(ctx);
    switch (c.modeOf()) {
        case nl::viewer::CameraMode::Orbit: {
            const float dist = std::sqrt(eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2]);
            c.setOrbit(yawDeg, pitchDeg, dist);
            return kCamOk;
        }
        case nl::viewer::CameraMode::Free:
            c.director.free().setPose(eye, yawDeg, pitchDeg);
            return kCamOk;
        case nl::viewer::CameraMode::Chase:
            c.director.chase().snapEyeTo(eye);
            c.director.chase().setPitchDegrees(pitchDeg);
            return kCamOk;
        case nl::viewer::CameraMode::Track:
        default:
            return kCamModeUnsupported;
    }
}
static float camSourceGetFov(void* ctx) {
    return static_cast<nl::viewer::ViewerCamera*>(ctx)->fovYDegrees();
}
static void camSourceSetFov(void* ctx, float fovYDeg) {
    constexpr float kLo = 20.0f, kHi = 120.0f;
    static_cast<nl::viewer::ViewerCamera*>(ctx)->setFovYDegrees(
        fovYDeg < kLo ? kLo : (fovYDeg > kHi ? kHi : fovYDeg));
}
// file-static：脚本 OnTick 在 runScene 主循环内逐帧调用，CameraSource 指针必须
// 活过整个循环——ctx 在脚本装载点填（runScene 的 camera 实例活过循环）。
static nl::script::CameraSource g_viewerCamSource{
    nullptr, &camSourceGetPose, &camSourceSetPose, &camSourceGetFov, &camSourceSetFov};

// ============================================================================
// M-ASG1 §3：TOD 曲线（--tod <小时> + --tod-curve <json>；缺省 = 内建曲线）。
// 时间 t∈[0,24) 折线插值驱动：太阳方位/仰角、光色/强度、ambient、雾密度、
// 天穹两色——纯 CPU 侧改写既有灯/天气参数面（复用 updateEcsLights + fp.weather*
// 链路，不新建 pass、不碰 shader）。键按 h 升序、尾部补 h=24 环回插值；
// 同参重采样确定性（bytes 回归可用）。JSON 缺键容错：数值键缺省取内建同位值。
// ============================================================================
struct TodKey {
    double h = 0.0;          // 时刻（小时，[0,24)）
    double az = 45.0;        // 太阳方位角（度；cvar light.sunAzimuth 同口径）
    double el = 50.0;        // 仰角（度；负 = 夜）
    double intensity = 2.2;  // 键光强度
    double color[3] = {1.0, 1.0, 1.0};
    double ambient = 0.28;
    double fog = 0.008;
    double zenith[3]  = {0.35, 0.55, 0.90};
    double horizon[3] = {0.80, 0.85, 0.95};
};

// 内建缺省曲线（确定性 8 键：夜→日出→上午→正午→下午→日落→黄昏→夜环回）。
static const TodKey kDefaultTodCurve[] = {
    { 0.0, 120.0, -35.0, 0.0, {0.25, 0.30, 0.45}, 0.08, 0.012, {0.02, 0.03, 0.08}, {0.05, 0.06, 0.10} },
    { 5.0, 100.0, -10.0, 0.0, {0.30, 0.30, 0.40}, 0.10, 0.014, {0.03, 0.04, 0.10}, {0.08, 0.08, 0.14} },
    { 6.5,  92.0,   8.0, 1.6, {1.0, 0.62, 0.35}, 0.30, 0.020, {0.25, 0.35, 0.60}, {0.85, 0.55, 0.35} },
    { 9.0,  78.0,  35.0, 2.2, {1.0, 0.95, 0.85}, 0.45, 0.010, {0.30, 0.50, 0.85}, {0.75, 0.80, 0.90} },
    {12.0,  45.0,  65.0, 2.6, {1.0, 0.98, 0.92}, 0.55, 0.008, {0.35, 0.55, 0.90}, {0.80, 0.85, 0.95} },
    {15.0,  30.0,  40.0, 2.3, {1.0, 0.95, 0.85}, 0.48, 0.010, {0.30, 0.50, 0.85}, {0.78, 0.82, 0.92} },
    {18.0, -20.0,   6.0, 1.4, {1.0, 0.55, 0.30}, 0.28, 0.020, {0.20, 0.25, 0.50}, {0.90, 0.50, 0.28} },
    {20.0,  60.0, -12.0, 0.0, {0.30, 0.30, 0.40}, 0.10, 0.014, {0.03, 0.04, 0.10}, {0.08, 0.08, 0.14} },
};

static bool todLoadCurve(const std::string& path, std::vector<TodKey>& out,
                         std::string& err) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { err = "cannot open " + path; return false; }
    nlohmann::json doc;
    try { f >> doc; }
    catch (const nlohmann::json::exception& ex) { err = ex.what(); return false; }
    if (!doc.contains("keys") || !doc["keys"].is_array() || doc["keys"].empty()) {
        err = "missing keys[]";
        return false;
    }
    for (const auto& it : doc["keys"]) {
        TodKey k;
        // 数值键缺省 = 内建曲线首个键的对应值（容错；h 必填）。
        const TodKey& dflt = kDefaultTodCurve[4];   // 正午键作缺省源
        k.h = it.value("h", -1.0);
        k.az = it.value("az", dflt.az);
        k.el = it.value("el", dflt.el);
        k.intensity = it.value("intensity", dflt.intensity);
        if (it.contains("color") && it["color"].is_array() && it["color"].size() >= 3)
            for (int c = 0; c < 3; ++c) k.color[c] = it["color"][c].get<double>();
        else std::memcpy(k.color, dflt.color, sizeof(k.color));
        k.ambient = it.value("ambient", dflt.ambient);
        k.fog = it.value("fog", dflt.fog);
        if (it.contains("zenith") && it["zenith"].is_array() && it["zenith"].size() >= 3)
            for (int c = 0; c < 3; ++c) k.zenith[c] = it["zenith"][c].get<double>();
        else std::memcpy(k.zenith, dflt.zenith, sizeof(k.zenith));
        if (it.contains("horizon") && it["horizon"].is_array() && it["horizon"].size() >= 3)
            for (int c = 0; c < 3; ++c) k.horizon[c] = it["horizon"][c].get<double>();
        else std::memcpy(k.horizon, dflt.horizon, sizeof(k.horizon));
        if (k.h < 0.0 || k.h >= 24.0) { err = "key h out of [0,24)"; return false; }
        out.push_back(k);
    }
    std::sort(out.begin(), out.end(), [](const TodKey& a, const TodKey& b) { return a.h < b.h; });
    return true;
}

// 折线插值采样（keys 升序；尾部环回 keys.front()+24h）。frame 平滑端点对齐。
static void todSample(const std::vector<TodKey>& keys, double hour, TodKey& out) {
    if (keys.empty()) return;
    if (keys.size() == 1) { out = keys.front(); return; }
    const double h = std::fmod(hour, 24.0);
    const TodKey* a = &keys.back();
    const TodKey* b = &keys.front();
    double ta = keys.back().h - 24.0, tb = keys.front().h;   // 环回段（h 在首键之前）
    for (std::size_t i = 0; i + 1 < keys.size(); ++i) {
        if (h >= keys[i].h && h < keys[i + 1].h) {
            a = &keys[i]; b = &keys[i + 1];
            ta = a->h; tb = b->h;
            break;
        }
    }
    if (h < keys.front().h || h >= keys.back().h) {
        // 环回：a=末键（-24h）→ b=首键（+24h 视为下一日）
        a = &keys.back(); b = &keys.front();
        ta = keys.back().h - 24.0; tb = keys.front().h;
        if (h >= keys.back().h) { ta = keys.back().h; tb = keys.front().h + 24.0; }
    }
    const double t = (tb > ta) ? std::clamp((h - ta) / (tb - ta), 0.0, 1.0) : 0.0;
    out.h = h;
    out.az = a->az + (b->az - a->az) * t;
    out.el = a->el + (b->el - a->el) * t;
    out.intensity = a->intensity + (b->intensity - a->intensity) * t;
    for (int c = 0; c < 3; ++c) {
        out.color[c]  = a->color[c]  + (b->color[c]  - a->color[c])  * t;
        out.zenith[c] = a->zenith[c] + (b->zenith[c] - a->zenith[c]) * t;
        out.horizon[c] = a->horizon[c] + (b->horizon[c] - a->horizon[c]) * t;
    }
    out.ambient = a->ambient + (b->ambient - a->ambient) * t;
    out.fog = a->fog + (b->fog - a->fog) * t;
}

int runScene(const Options& o) {
    NL_PROFILE_THREAD("Main");   // M-TR0：主线程命名
    // ---- 1. 读场景文件 + World 反序列化 ----
    const std::string& scenePath = o.scenePath;
    if (scenePath.empty()) { nl::core::log::errorCh("viewer", "--scene: path is empty"); return 2; }
    for (const char c : scenePath) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u > 0x7E) {
            nl::core::log::errorCh("viewer", "--scene: path must be printable ASCII: ", scenePath);
            return 2;
        }
    }
    {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(std::filesystem::path(scenePath), ec) || ec) {
            nl::core::log::errorCh("viewer", "--scene: file not found: ", scenePath);
            return 2;
        }
    }
    nl::scene::World world;
    float ambient = 0.28f;   // 场景文件缺省（ambient 为场景级扩展键，World 格式不感知）
    {
        std::ifstream f(scenePath, std::ios::binary);
        if (!f) { nl::core::log::errorCh("viewer", "--scene: cannot open ", scenePath); return 2; }
        nlohmann::json doc;
        try {
            f >> doc;
        } catch (const nlohmann::json::exception& ex) {
            nl::core::log::errorCh("viewer", "--scene: malformed json: ", ex.what());
            return 2;
        }
        // 注册组件库（与 nanite-scene 同款显式注册）→ World::deserialise。
        world.getComponentLibrary().registerComponent<nl::scene::TransformComponent>();
        world.getComponentLibrary().registerComponent<nl::scene::ModelComponent>();
        world.getComponentLibrary().registerComponent<nl::scene::LightComponent>();
        std::string err;
        bool ok = false;
        try {
            ok = world.deserialise(doc, err);
        } catch (const std::exception& ex) {
            nl::core::log::errorCh("viewer", "--scene: deserialise threw: ", ex.what());
            return 2;
        }
        if (!ok) {
            nl::core::log::errorCh("viewer", "--scene: deserialise rejected: ", err);
            return 2;
        }
        if (doc.contains("ambient") && doc["ambient"].is_number())
            ambient = doc["ambient"].get<float>();

        // M-E7：--preview-model 覆写 preview-model 实体 meshFile。白名单与 scene
        // 收集链同口径（.glb）；实体缺失 / 白名单拒绝 = 用法错误 exit 2（不静默）。
        if (!o.previewModel.empty()) {
            const std::string want = o.previewModel;
            for (const char c : want) {
                const auto u = static_cast<unsigned char>(c);
                if (u < 0x20 || u > 0x7E) {
                    nl::core::log::errorCh("viewer", "--preview-model: name must be printable ASCII");
                    return 2;
                }
            }
            auto ent = world.findEntityByName("preview-model");
            if (!ent.has_value()) {
                nl::core::log::errorCh("viewer", "--preview-model: no entity named 'preview-model' in scene");
                return 2;
            }
            auto* model = world.getComponent<nl::scene::ModelComponent>(ent->id);
            if (!model) {
                nl::core::log::errorCh("viewer", "--preview-model: entity 'preview-model' has no Model component");
                return 2;
            }
            if (want.size() < 5 || want.compare(want.size() - 4, 4, ".glb") != 0) {
                nl::core::log::errorCh("viewer", "--preview-model: '", want.c_str(),
                                     "' rejected by asset whitelist (.glb)");
                return 2;
            }
            model->meshFile = want;
            nl::core::log::infoCh("viewer", "preview-model overridden: ", want.c_str());
        }
    }

    // ---- M-E1b.5 渲染用例：--tick serial|parallel（帧循环逐帧 tick + 刷实例）----
    // SpinSystem（Write<TransformComponent>）绕 Y 轴旋转，角速度按实体序号差异化
    // （画面可辨：各物体转速不同）；ReadCountSystem（Read<TransformComponent>）
    // 纯读统计——与 SpinSystem 无组件冲突，tickParallel 求解器让两者并行。
    // 渲染结果只由 SpinSystem 决定：parallel 与 serial 同固定 dt 序列下
    // 逐字节一致（浮点确定性由 tickParallel 串行对拍契约保证）。
    // Spin 基础角速度 rad/s（首实体），逐实体 ×(1+0.5k)——转速差异画面可辨。
    constexpr float kSpinBaseSpeed = 0.9f;
    class SpinSystem final : public nl::scene::SignedSystem<nl::scene::Write<nl::scene::TransformComponent>> {
    public:
        using Base = nl::scene::SignedSystem<nl::scene::Write<nl::scene::TransformComponent>>;
        explicit SpinSystem(nl::scene::World& w) : Base(w) {}
        const char* getName() const override { return "Spin"; }
        // duplicate = 无状态拷贝（SpinSystem 无数据成员）。
        std::unique_ptr<nl::scene::System> duplicate(nl::scene::World& newOwner) const override {
            return std::make_unique<SpinSystem>(newOwner);
        }
        // 局部类禁静态数据成员（C2871），基础角速度用函数级常量 kSpinBaseSpeed。
        void tick(double dt) override {
            const float baseAngle = static_cast<float>(dt) * kSpinBaseSpeed;
            std::uint32_t idx = 0;
            forEachEntity([baseAngle, &idx](nl::scene::Entity,
                                            nl::scene::TransformComponent& t) {
                const float angle = baseAngle * (1.0f + 0.5f * static_cast<float>(idx++));
                const auto q = nl::math::quatFromAxisAngle(
                    nl::math::Vec3{0.0f, 1.0f, 0.0f}, angle);
                t.local.rotation = nl::math::mulQuat(q, t.local.rotation);
            });
        }
    };
    class ReadCountSystem final : public nl::scene::SignedSystem<nl::scene::Read<nl::scene::TransformComponent>> {
    public:
        using Base = nl::scene::SignedSystem<nl::scene::Read<nl::scene::TransformComponent>>;
        explicit ReadCountSystem(nl::scene::World& w) : Base(w) {}
        const char* getName() const override { return "ReadCount"; }
        std::unique_ptr<nl::scene::System> duplicate(nl::scene::World& newOwner) const override {
            auto copy = std::make_unique<ReadCountSystem>(newOwner);
            copy->count = count;
            return copy;
        }
        void tick(double) override {
            count = 0;
            forEachEntity([this](nl::scene::Entity, const nl::scene::TransformComponent&) {
                ++count;
            });
        }
        int count = 0;
    };
    const bool ticking = (o.tickMode != "off");
    const bool trafficCity = !o.trafficCityDir.empty();   // P8 M-T3
    if (ticking && !trafficCity) {
        world.registerSystem(std::make_unique<SpinSystem>(world));
        world.registerSystem(std::make_unique<ReadCountSystem>(world));
        nl::core::log::infoCh("viewer", "ecs tick: ", o.tickMode,
                            " | systems=Spin(Write<Transform>)+ReadCount(Read<Transform>)",
                            " | fixed dt=1/60");
    }

    // ---- P8 M-T3：--traffic-city 城市交通激活（TRAFFIC-PLAN §11.2）----
    // ticking 已由 args 解析处隐含 serial；Spin/ReadCount 不注册（Write<Transform>
    // 与交通系统冲突，车位姿由 sim 独占）。car_* 实体挂 TrafficCarComponent +
    // 注册 TrafficCarSystem；roadnet.json 缺失/init 失败 = 显式报错退出 2。
    nl::traffic::TrafficCarSystem* trafficSystem = nullptr;
    if (trafficCity) {
        world.getComponentLibrary().registerComponent<nl::scene::TrafficCarComponent>();
        // 给 car_* 前缀实体挂组件（city2engine 产物命名契约 car_%02u）。
        int carsTagged = 0;
        for (nl::scene::EntityID id : world.getEntityIDs()) {
            if (world.getName(id).rfind("car_", 0) != 0) continue;
            world.addComponent(
                id, std::make_unique<nl::scene::TrafficCarComponent>(
                        nl::scene::Entity{id, &world}));
            ++carsTagged;
        }
        if (carsTagged == 0) {
            nl::core::log::errorCh("viewer", "traffic-city: no car_* entities in ",
                                 o.scenePath);
            return 2;
        }
        // World flush（新建实体落表时序前提；组件增删即时，见 World.hpp 头注）。
        world.flushEntityCreationAndRemoval();
        world.registerSystem(std::make_unique<nl::traffic::TrafficCarSystem>(world));
        trafficSystem = static_cast<nl::traffic::TrafficCarSystem*>(
            world.findSystem(nl::traffic::TrafficCarSystem::kName));
        // roadnet.json 读取（与 city.scene.engine 同目录，citygen 接口铁律产物）。
        const std::string roadnetPath =
            (std::filesystem::path(o.trafficCityDir) / "roadnet.json").string();
        std::ifstream rf(roadnetPath, std::ios::binary);
        if (!rf) {
            nl::core::log::errorCh("viewer", "traffic-city: cannot open ",
                                 roadnetPath);
            return 2;
        }
        std::string jsonBytes((std::istreambuf_iterator<char>(rf)),
                              std::istreambuf_iterator<char>());
        nl::traffic::LaneGraph laneGraph;
        std::string gerr;
        if (!nl::traffic::buildLaneGraphFromRoadnetJson(
                jsonBytes.data(), jsonBytes.size(), &laneGraph, &gerr)) {
            nl::core::log::errorCh("viewer", "traffic-city: lane graph failed: ",
                                 gerr);
            return 2;
        }
        nl::traffic::TrafficSimParams simParams{};   // 默认 dt/accel/brake/minGap
        simParams.loop = true;                       // §11.2：闭合 route 永续行驶
        std::string ierr;
        if (!trafficSystem->init(laneGraph, simParams, o.trafficSeed, ierr)) {
            nl::core::log::errorCh("viewer", "traffic-city: system init failed: ",
                                 ierr);
            return 2;
        }
        // ---- P8 M-T4（Q-T15/16/17=A，TRAFFIC-PLAN §12）：信号挂接 + 红绿灯
        // 摆件，默认开（修复 M-T1/T2 调度在引擎内不可见）。initControl 失败 =
        // 显式报错退出 2；摆件 = 每受控节点 × 每进入边一盏（停车线右侧路缘外，
        // +Z 面板向来车），SignalLampComponent 溯源 + registerLamp 显式注册。
        if (!trafficSystem->initControl(jsonBytes.data(), jsonBytes.size(),
                                        true, ierr)) {
            nl::core::log::errorCh("viewer", "traffic-city: control init failed: ",
                                 ierr);
            return 2;
        }
        world.getComponentLibrary().registerComponent<nl::scene::SignalLampComponent>();
        int lampsCreated = 0;
        for (const nl::traffic::NodeControl& nc :
             trafficSystem->control().nodes) {
            if (!nc.signal) continue;   // lock-only 节点无灯
            for (int grp = 0; grp < 2; ++grp) {
                for (std::int32_t edgeId : nc.groups[grp]) {
                    // 该进入边中 offset 最大的 lane = 最靠右路缘（右行口径）
                    const nl::traffic::Lane* lane = nullptr;
                    for (const nl::traffic::Lane& L : laneGraph.lanes) {
                        if (L.edgeId != edgeId) continue;
                        if (!lane || L.offset > lane->offset) lane = &L;
                    }
                    if (!lane || lane->points.size() < 2) continue;
                    const auto& pts = lane->points;
                    const float ex = pts.back().x, ez = pts.back().z;
                    float fx = ex - pts[pts.size() - 2].x;
                    float fz = ez - pts[pts.size() - 2].z;
                    const float fl = std::sqrt(fx * fx + fz * fz);
                    if (fl < 1e-6f) continue;
                    fx /= fl; fz /= fl;               // 行进方向（指向节点）
                    const float rx = fz, rz = -fx;    // 右行 right=(fz,-fx)
                    const float off = lane->offset > 0.0f ? lane->offset : 0.0f;
                    // 停车线（entryStop 距节点）右侧：路缘外 1.2m
                    const float px = ex - fx * 2.5f + rx * (off + 1.2f);
                    const float pz = ez - fz * 2.5f + rz * (off + 1.2f);
                    // +Z 面板向来车 = 模型 +Z 指向 -forward
                    const float vyaw = std::atan2(-fx, -fz) * 0.5f;
                    auto ent = world.newEntity(
                        "signal_" + std::to_string(nc.nodeId) + "_" +
                        std::to_string(edgeId));
                    auto* tr = static_cast<nl::scene::TransformComponent*>(
                        &ent.addComponent(
                            std::make_unique<nl::scene::TransformComponent>(
                                ent)));
                    tr->local.position = {px, 0.0f, pz};
                    tr->local.rotation = {0.0f, std::sin(vyaw), 0.0f,
                                          std::cos(vyaw)};
                    auto* mo = static_cast<nl::scene::ModelComponent*>(
                        &ent.addComponent(
                            std::make_unique<nl::scene::ModelComponent>(ent)));
                    mo->meshFile = "signal_post.glb";
                    mo->tint = {0.10f, 0.85f, 0.15f};   // 初色绿（首 tick 覆写）
                    ent.addComponent(
                        std::make_unique<nl::scene::SignalLampComponent>(ent));
                    if (!trafficSystem->registerLamp(
                            ent.getID(), nc.nodeId, edgeId, ierr)) {
                        nl::core::log::errorCh(
                            "viewer", "traffic-city: registerLamp failed: ",
                            ierr);
                        return 2;
                    }
                    ++lampsCreated;
                }
            }
        }
        world.flushEntityCreationAndRemoval();   // newEntity 落表（灯实体）
        nl::core::log::infoCh("viewer", "traffic-city: ", carsTagged,
                            " cars registered | lanes=", laneGraph.laneCount(),
                            " | signal lamps=", lampsCreated,
                            " | seed=", o.trafficSeed,
                            " | steps/frame=", o.trafficSteps);
    }

    // ---- 2. O(N) 遍历实体收集渲染描述 ----
    // meshFile 白名单校验：M-SC7 起实现单源 = nl::scene::validGlbAssetName
    //（本 lambda 历史上与 renderer.cpp/scene.cpp 互为复制，收编后删除）；
    // 非法 = 显式报错退出 2，不静默跳过。
    std::vector<nl::renderer::SceneLightDesc> lights;
    std::vector<nl::scene::EntityID> lightIds;   // M-E9：lights[i] 来源实体（0=preview key）
    std::vector<std::string> meshFiles;
    std::vector<nl::scene::EntityID> modelIds;
    for (nl::scene::EntityID id : world.getEntityIDs()) {
        const auto* light = world.getComponent<nl::scene::LightComponent>(id);
        if (light) {
            nl::renderer::SceneLightDesc l{};
            const float len = std::sqrt(light->direction.x * light->direction.x +
                                        light->direction.y * light->direction.y +
                                        light->direction.z * light->direction.z);
            if (len > 1e-8f) {   // 归一化（零向量保原样，退化灯交给 shader abs(dot) 口径）
                l.dir[0] = light->direction.x / len;
                l.dir[1] = light->direction.y / len;
                l.dir[2] = light->direction.z / len;
            }
            l.color[0] = light->color.x;
            l.color[1] = light->color.y;
            l.color[2] = light->color.z;
            l.intensity = light->intensity;
            // M-E1b.2：点光字段透传 + 显式拒绝（非法 type / 非正 range 退出码 2）
            l.type = light->type;
            if (l.type != 0 && l.type != 1) {
                nl::core::log::errorCh("viewer", "--scene: entity ", id, " has unknown light type ", l.type);
                return 2;
            }
            l.position[0] = light->position.x;
            l.position[1] = light->position.y;
            l.position[2] = light->position.z;
            l.range = light->range;
            if (l.type == 1 && l.range <= 0.0f) {
                nl::core::log::errorCh("viewer", "--scene: entity ", id, " point light range must be > 0");
                return 2;
            }
            // M-E1b.4：方向灯阴影开关透传；点光不投阴影（2D shadow map 只做方向灯），
            // 带键显式拒绝（不静默忽略，五路负向口径）。
            l.shadow = light->shadow;
            if (l.type == 1 && l.shadow) {
                nl::core::log::errorCh("viewer", "--scene: entity ", id,
                                     " point light does not support shadow (directional only)");
                return 2;
            }
            // M-ASG1 §2：光照组透传（0=场景/1=角色；缺省 0 = 旧行为逐字节一致）。
            l.group = light->group;
            lights.push_back(l);
            lightIds.push_back(id);
        }
        const auto* model = world.getComponent<nl::scene::ModelComponent>(id);
        if (model) {
            if (!world.getComponent<nl::scene::TransformComponent>(id)) {
                nl::core::log::errorCh("viewer", "--scene: entity ", id, " has Model without Transform");
                return 2;
            }
            if (!nl::scene::validGlbAssetName(model->meshFile.c_str())) {
                nl::core::log::errorCh("viewer", "--scene: entity ", id, " meshFile '",
                                     model->meshFile, "' rejected by asset whitelist (.glb)");
                return 2;
            }
            meshFiles.push_back(model->meshFile);   // 指针先落到稳定存储再填 POD
            modelIds.push_back(id);
        }
    }
    std::vector<nl::renderer::SceneObjectDesc> objects;
    objects.reserve(modelIds.size());
    for (std::size_t k = 0; k < modelIds.size(); ++k) {
        const auto* model = world.getComponent<nl::scene::ModelComponent>(modelIds[k]);
        const auto* t = world.getComponent<nl::scene::TransformComponent>(modelIds[k]);
        nl::renderer::SceneObjectDesc d{};
        const auto wm = t->getWorldMatrix();   // nl::math Mat4 列主序 m[col*4+row]，按列直拷
        std::memcpy(d.world, wm.m, sizeof(d.world));
        d.tint[0] = model->tint.x;
        d.tint[1] = model->tint.y;
        d.tint[2] = model->tint.z;
        d.roughness = model->roughness;   // M-E1b.3：逐实例 PBR 材质（缺省 1/0）
        d.metallic  = model->metallic;
        d.hasPbrOverride = model->hasPbrOverride;   // P9 V2：GLB 因子做缺省的优先级依据
        d.meshFile = meshFiles[k].c_str();
        objects.push_back(d);
    }

    // ---- P8 M-GL3：插值样本（prev/curr 世界 TRS，per modelId）----
    // 每渲染帧 tick 前 snapshot prev（上一 tick 边界态）、tick 后 snapshot curr；
    // 无条件维护（开销 = 每实体两次矩阵分解），game.interp 运行时切换零毛刺。
    std::vector<WorldSample> interpPrev(modelIds.size());
    std::vector<WorldSample> interpCurr(modelIds.size());
    for (std::size_t k = 0; k < modelIds.size(); ++k) {
        const auto* t = world.getComponent<nl::scene::TransformComponent>(modelIds[k]);
        interpPrev[k] = interpCurr[k] = decomposeWorldTRS(t->getWorldMatrix());
    }

    // ---- 3. 窗口 + sceneMode Renderer ----
    nl::core::log::resetCounters();
    nl::core::WindowDesc desc;
    desc.width  = o.width;
    desc.height = o.height;
    desc.title  = "nl-engine | starting...";
    // 截图回归模式隐藏窗口（与 runNormal 同口径：可见窗口会抢前台焦点）。
    desc.visible = !o.screenshot;
    nl::core::Window window(desc);
    if (!window.valid()) {
        nl::core::log::errorCh("viewer", "window creation failed");
        return 1;
    }
    // M-I3 指针锁定（--mouse-capture，缺省关=零漂移）：初始捕获；F10 边沿切换。
    if (o.mouseCapture) {
        window.setMouseCaptured(true);
        nl::core::log::infoCh("viewer", "mouse capture -> on (--mouse-capture)");
    }

    // M-E2：外置编辑器嵌入（--editor-bridge；连不上自动降级单机）。
    EditorEmbed edEmbed;
    edEmbed.start(window.nativeHandle(), o.editorBridge && !o.screenshot,
                  o.editorEndpoint, o.viewId);   // M-E4a/M-E6：enabled 内部判定，pump 统一重试

    const auto nativeSize = window.framebufferSize();
    const nl::renderer::Extent extent{
        static_cast<std::uint32_t>(nativeSize.width),
        static_cast<std::uint32_t>(nativeSize.height)
    };
    // M-ASG2 步①：--scene-nanite "nmesh1,glb1;nmesh2,glb2;..." → 场景模式显式
    // nanite pulling 链（gz-drive 三链接线同款，renderer.hpp NaniteAssetDesc 约定：
    // 各链材质槽求和 ≤ kMaxVisMaterials(8)，首链 nmesh 名须过白名单）。
    // 缺省空 = 既有 forward ECS 路径，bytes 保形。
    // ⚠️ Desc 持 const char*——先建 string 保活容器再取 c_str()（substr 临时串
    // 与 vector 重分配的 SSO 搬移都会悬垂）。
    std::vector<std::string> sceneChainStrs;
    std::vector<nl::renderer::NaniteAssetDesc> sceneChains;
    if (!o.sceneNanite.empty()) {
        size_t pos = 0;
        while (pos < o.sceneNanite.size()) {
            const size_t segEnd = o.sceneNanite.find(';', pos);
            const std::string seg = (segEnd == std::string::npos)
                ? o.sceneNanite.substr(pos)
                : o.sceneNanite.substr(pos, segEnd - pos);
            const size_t comma = seg.find(',');
            if (comma == std::string::npos || comma == 0 || comma + 1 >= seg.size()) {
                nl::core::log::errorCh("viewer",
                    "invalid --scene-nanite segment (expect nmesh,glb): ", seg);
                return 1;
            }
            sceneChainStrs.push_back(seg.substr(0, comma));
            sceneChainStrs.push_back(seg.substr(comma + 1));
            if (segEnd == std::string::npos) break;
            pos = segEnd + 1;
        }
        for (size_t k = 0; k + 1 < sceneChainStrs.size(); k += 2)
            sceneChains.push_back({sceneChainStrs[k].c_str(),
                                   sceneChainStrs[k + 1].c_str()});
        if (sceneChains.empty()) {
            nl::core::log::errorCh("viewer", "--scene-nanite: no chain parsed");
            return 1;
        }
        nl::core::log::infoCh("viewer", "scene nanite chains: ", sceneChains.size());
    }
    auto renderer = nl::renderer::Renderer::create(window.nativeHandle(), extent, o.debug,
                                                   /*modelFile=*/sceneChains.empty()
                                                       ? nullptr
                                                       : sceneChains.front().nmeshFile,
                                                   /*cluster=*/false, /*cullMode=*/false,
                                                   /*frustumCull=*/false, /*dagMode=*/false,
                                                   /*skinMode=*/false, /*hizMode=*/false,
                                                   /*sceneMode=*/true, /*visbufMode=*/false,
                                                   /*pullingMode=*/!sceneChains.empty(),
                                                   /*rtMode=*/false,
                                                   /*shadowMode=*/false, /*referenceMode=*/false,
                                                   /*probeMode=*/false, /*clusterBlas=*/false,
                                                   /*waterEnable=*/false, /*restirMode=*/false,
                                                   /*probeAdaptiveMode=*/false,
                                                   o.rmluiDemo,   // M-UI0
                                                   // M-ASG1 §0：ramp 文件透传（--toon-ramp，
                                                   // shadeToonScene 场景链 t8 消费；缺省空 =
                                                   // 旧三段复刻纹理，逐字节保形）。
                                                   o.toonRampFile.c_str(),
                                                   // M-ASG2 步①：多链 nanite pulling
                                                   //（sceneMode+pulling 组合；空 = 不走，
                                                   // 既有 ECS forward 基线零扰动）。
                                                   sceneChains.empty() ? nullptr
                                                                       : sceneChains.data(),
                                                   static_cast<std::uint32_t>(sceneChains.size()));
    if (!renderer->valid()) {
        nl::core::log::errorCh("viewer", "renderer init failed: ", renderer->lastError());
        return 1;
    }
    // M-EFF1：--hot-reload（默认关）。监听 shader 字节码 + 当前场景文件。
    if (o.hotReload) renderer->enableHotReload(scenePath.c_str());
    if (o.hotReload && !o.ktx2Path.empty()) {
        renderer->addHotWatchTexture(o.ktx2Path.c_str());   // M-EFF1.2：参考图热更
    }
    const std::string sceneName =
        std::filesystem::path(scenePath).filename().string();
    // M-E7（Q-E7-1 拍板 A）：preview 场景内建一盏方向灯（JSON 不放灯——psScene 的
    // ambient/灯向走灯缓冲，光照实时链 = light.* cvar → updateEcsLights）。初值方向
    // 与 light.* cvar 初值（az 42°/el 49.9°）同源换算、传播方向取反；强度/色温取
    // ecs-e1b key-light 已知观感值。
    if (o.preview && lights.empty()) {
        nl::renderer::SceneLightDesc key{};
        key.dir[0] = -0.4314f; key.dir[1] = -0.7649f; key.dir[2] = -0.4792f;  // 传播方向（向下）
        key.color[0] = 4.2f; key.color[1] = 3.99f; key.color[2] = 3.696f;
        key.intensity = 2.2f;
        key.type = 0;
        lights.push_back(key);
        lightIds.push_back(nl::scene::kInvalidEntity);   // M-E9：key 非实体灯
        nl::core::log::infoCh("viewer", "preview: built-in key light injected (light.* cvar driven)");
    }
    // M-LTC0：--rect-light 测试矩形面光（type=2）——追加到灯集尾（不覆盖场景灯）。
    // 缺省口径：原点上方 4m、2×2 面、朝下（right×up = -Y 被照侧）、暖白 8 强度。
    // 仅 shadeScenePBR 消费（toon 场景忽略）；updateEcsLights 每帧重打包会经
    // updateLights 同步 b3 快照（scene.cpp packRectLightCB）。
    if (o.rectLight) {
        nl::renderer::SceneLightDesc rect{};
        rect.type = 2;
        rect.position[0] = 0.0f; rect.position[1] = 4.0f; rect.position[2] = 0.0f;
        rect.color[0] = 1.0f; rect.color[1] = 0.95f; rect.color[2] = 0.85f;
        rect.intensity = 8.0f;
        rect.rectRight[0] = 1.0f; rect.rectRight[1] = 0.0f; rect.rectRight[2] = 0.0f;
        rect.rectUp[0] = 0.0f; rect.rectUp[1] = 0.0f; rect.rectUp[2] = 1.0f;
        rect.rectHalfW = 2.0f; rect.rectHalfH = 2.0f;
        lights.push_back(rect);
        lightIds.push_back(nl::scene::kInvalidEntity);
        nl::core::log::infoCh("viewer", "--rect-light: test rect light injected (type=2)");
    }
    // 机器出口（run.bat findstr 断言）：对象数 / 灯数（含点光计数）/ ambient 一行。
    std::uint32_t pointLights = 0;
    for (const auto& l : lights) if (l.type == 1) ++pointLights;
    // M-E7：preview 光照 cvar 变化检测缓存（-999 = 必不等于合法值 → 首帧对齐一次）。
    double prevAz_ = -999.0, prevEl_ = -999.0, prevAmb_ = -999.0;
    nl::core::log::infoCh("viewer", "ecs scene: ", objects.size(), " objects | ", lights.size(),
                        " lights (", pointLights, " point) | ambient ", ambient);
    if (!renderer->loadEcsScene(objects.data(),
                                static_cast<std::uint32_t>(objects.size()),
                                lights.empty() ? nullptr : lights.data(),
                                static_cast<std::uint32_t>(lights.size()),
                                ambient, sceneName.c_str())) {        nl::core::log::errorCh("viewer", "ecs scene load failed: ", renderer->lastError());
        return 1;
    }

    // M-ASG1 §1：--obj-attrs 逐实例属性表（场景加载后一次上传；短表尾部补 0）。
    // 格式 {"instances":[{"index":N,"mode":M,"group":G},...]}——index = 实例打包序
    //（对象按 sceneBatchObjects_ 顺序进实例表），mode 0 = 跟随全局。
    if (!o.objAttrsFile.empty()) {
        std::ifstream af(o.objAttrsFile, std::ios::binary);
        if (!af) { nl::core::log::errorCh("viewer", "--obj-attrs: cannot open ", o.objAttrsFile); return 2; }
        nlohmann::json adoc;
        try { af >> adoc; }
        catch (const nlohmann::json::exception& ex) {
            nl::core::log::errorCh("viewer", "--obj-attrs: malformed json: ", ex.what());
            return 2;
        }
        std::vector<std::uint32_t> attrs;
        if (adoc.contains("instances")) {
            for (const auto& it : adoc["instances"]) {
                const long long ix = it.value("index", -1ll);
                const long long md = it.value("mode", 0ll);
                const long long gr = it.value("group", 0ll);
                if (ix < 0 || md < 0 || md > 6 || gr < 0 || gr > 255) {
                    nl::core::log::errorCh("viewer", "--obj-attrs: invalid entry index=", ix,
                                         " mode=", md, " group=", gr);
                    return 2;
                }
                if (static_cast<std::size_t>(ix) >= attrs.size())
                    attrs.resize(static_cast<std::size_t>(ix) + 1u, 0u);
                attrs[static_cast<std::size_t>(ix)] =
                    (static_cast<std::uint32_t>(md) & 0xFFu)
                    | ((static_cast<std::uint32_t>(gr) & 0xFFu) << 8u);
            }
        }
        if (!renderer->setEcsObjectAttrs(attrs)) {
            nl::core::log::errorCh("viewer", "--obj-attrs upload failed: ", renderer->lastError());
            return 1;
        }
        nl::core::log::infoCh("viewer", "obj-attrs uploaded: ", attrs.size(), " entries");
    }

    // M-ASG1 §3：TOD 曲线加载（--tod 缺省 = 内建确定性曲线；--tod-curve 覆盖）。
    std::vector<TodKey> todKeys;
    if (o.todHour >= 0.0) {
        if (!o.todCurveFile.empty()) {
            std::string terr;
            if (!todLoadCurve(o.todCurveFile, todKeys, terr)) {
                nl::core::log::errorCh("viewer", "--tod-curve: ", terr);
                return 2;
            }
            nl::core::log::infoCh("viewer", "tod curve loaded: ", todKeys.size(), " keys from ", o.todCurveFile);
        } else {
            todKeys.assign(std::begin(kDefaultTodCurve), std::end(kDefaultTodCurve));
            nl::core::log::infoCh("viewer", "tod: built-in default curve (", todKeys.size(), " keys)");
        }
    }

    // ---- M-SC7：Model 集合签名 + 帧边界整场景重建（拍板方案 A）----
    // 脚本运行期 ecsAttachModel/ecsDetachModel 只动 World 组件（binding 层已做
    // 白名单/Transform/重复挂校验）；渲染侧每帧 tick 后比对签名（实体 ID +
    // meshFile，按 world.getEntityIDs() 出现序稳定），变了 = 重跑收集 +
    // loadEcsScene（initScene 已可重入：开头 shutdownEcsScene 释放上一份）。
    // 实例矩阵每帧更新走既有 M-GL3 插值链不动。无脚本/无增删时每帧 O(N) 只读
    // 扫描，零重建。
    // M-E9：签名扩灯实体 id 序（编辑 RPC 增删灯实体 → 灯缓冲随 rebuild 重建；
    // 灯参数面不走本路径——setProp 直写 lights[i] + updateEcsLights 单 upload），
    // rebuild 补灯重收集 + preview key 重注入 + 重建后实例当帧上屏。
    std::vector<std::pair<unsigned long long, std::string>> modelSig;
    auto computeModelSig = [&world]() {
        std::vector<std::pair<unsigned long long, std::string>> sig;
        for (nl::scene::EntityID id : world.getEntityIDs()) {
            if (const auto* m = world.getComponent<nl::scene::ModelComponent>(id))
                sig.emplace_back(id, m->meshFile);
        }
        return sig;
    };
    modelSig = computeModelSig();
    std::vector<unsigned long long> lightIdsSig;
    auto rebuildLightsFromWorld = [&]() {
        lights.clear();
        lightIds.clear();
        for (nl::scene::EntityID id : world.getEntityIDs()) {
            const auto* light = world.getComponent<nl::scene::LightComponent>(id);
            if (!light) continue;
            // 运行期语义（同模型段：跳过 + 显式日志，不硬退出）。
            nl::renderer::SceneLightDesc l{};
            const float len = std::sqrt(light->direction.x * light->direction.x +
                                        light->direction.y * light->direction.y +
                                        light->direction.z * light->direction.z);
            if (len > 1e-8f) {
                l.dir[0] = light->direction.x / len;
                l.dir[1] = light->direction.y / len;
                l.dir[2] = light->direction.z / len;
            }
            l.color[0] = light->color.x;
            l.color[1] = light->color.y;
            l.color[2] = light->color.z;
            l.intensity = light->intensity;
            l.type = light->type;
            if (l.type != 0 && l.type != 1) {
                nl::core::log::errorCh("viewer", "ecs rebuild: entity ", id,
                                     " has unknown light type ", l.type, " (skipped)");
                continue;
            }
            l.position[0] = light->position.x;
            l.position[1] = light->position.y;
            l.position[2] = light->position.z;
            l.range = light->range;
            if (l.type == 1 && l.range <= 0.0f) {
                nl::core::log::errorCh("viewer", "ecs rebuild: entity ", id,
                                     " point light range must be > 0 (skipped)");
                continue;
            }
            l.shadow = light->shadow;
            if (l.type == 1 && l.shadow) {
                nl::core::log::errorCh("viewer", "ecs rebuild: entity ", id,
                                     " point light does not support shadow (skipped)");
                continue;
            }
            // M-ASG1 §2：光照组透传（与初始收集段同口径）。
            l.group = light->group;
            lights.push_back(l);
            lightIds.push_back(id);
        }
        if (o.preview && lights.empty()) {   // preview key 注入语义同初始收集
            nl::renderer::SceneLightDesc key{};
            key.dir[0] = -0.4314f; key.dir[1] = -0.7649f; key.dir[2] = -0.4792f;
            key.color[0] = 4.2f; key.color[1] = 3.99f; key.color[2] = 3.696f;
            key.intensity = 2.2f;
            key.type = 0;
            lights.push_back(key);
            lightIds.push_back(nl::scene::kInvalidEntity);
        }
        // M-LTC0：rebuild 路径同步 --rect-light 注入（语义同初始收集段尾，
        // 否则编辑 RPC 触发灯集重建会静默丢测试面光）。
        if (o.rectLight) {
            nl::renderer::SceneLightDesc rect{};
            rect.type = 2;
            rect.position[0] = 0.0f; rect.position[1] = 4.0f; rect.position[2] = 0.0f;
            rect.color[0] = 1.0f; rect.color[1] = 0.95f; rect.color[2] = 0.85f;
            rect.intensity = 8.0f;
            rect.rectRight[0] = 1.0f; rect.rectRight[1] = 0.0f; rect.rectRight[2] = 0.0f;
            rect.rectUp[0] = 0.0f; rect.rectUp[1] = 0.0f; rect.rectUp[2] = 1.0f;
            rect.rectHalfW = 2.0f; rect.rectHalfH = 2.0f;
            lights.push_back(rect);
            lightIds.push_back(nl::scene::kInvalidEntity);
        }
    };
    rebuildLightsFromWorld();   // M-E9：初建灯集（实体序与初始收集一致，幂等）
    // M-E9：灯实体签名从 World 现算（lightIds 只在 rebuild 更新，不能当签名源）。
    auto computeLightIdsSig = [&world]() {
        std::vector<unsigned long long> sig;
        for (nl::scene::EntityID id : world.getEntityIDs())
            if (world.getComponent<nl::scene::LightComponent>(id))
                sig.push_back(static_cast<unsigned long long>(id));
        return sig;
    };
    lightIdsSig = computeLightIdsSig();   // 初值对齐（防首帧空签名误重建）
    auto rebuildSceneObjects = [&]() -> bool {
        meshFiles.clear();
        modelIds.clear();
        for (nl::scene::EntityID id : world.getEntityIDs()) {
            const auto* model = world.getComponent<nl::scene::ModelComponent>(id);
            if (!model) continue;
            // 运行期防崩（不 return 2——初始 --scene 硬失败口径不适用于帧边界）：
            // 无 Transform / 白名单拒绝 = 逐实体跳过 + 显式日志（不静默画半套）。
            if (!world.getComponent<nl::scene::TransformComponent>(id)) {
                nl::core::log::errorCh("viewer", "ecs rebuild: entity ", id,
                                     " has Model without Transform (skipped)");
                continue;
            }
            if (!nl::scene::validGlbAssetName(model->meshFile.c_str())) {
                nl::core::log::errorCh("viewer", "ecs rebuild: entity ", id,
                                     " meshFile '", model->meshFile,
                                     "' rejected by asset whitelist (skipped)");
                continue;
            }
            meshFiles.push_back(model->meshFile);   // 指针先落到稳定存储再填 POD
            modelIds.push_back(id);
        }
        objects.clear();
        objects.reserve(modelIds.size());
        for (std::size_t k = 0; k < modelIds.size(); ++k) {
            const auto* model = world.getComponent<nl::scene::ModelComponent>(modelIds[k]);
            const auto* t = world.getComponent<nl::scene::TransformComponent>(modelIds[k]);
            nl::renderer::SceneObjectDesc d{};
            const auto wm = t->getWorldMatrix();
            std::memcpy(d.world, wm.m, sizeof(d.world));
            d.tint[0] = model->tint.x;
            d.tint[1] = model->tint.y;
            d.tint[2] = model->tint.z;
            d.roughness = model->roughness;
            d.metallic  = model->metallic;
            d.hasPbrOverride = model->hasPbrOverride;
            d.meshFile = meshFiles[k].c_str();
            objects.push_back(d);
        }
        // M-GL3 插值样本重置：新集合没有上一 tick 样本，prev=curr=当前 TRS
        //（从当前态起步，无历史可插——重建帧不引入毛刺，下帧起恢复正常采样）。
        interpPrev.assign(modelIds.size(), WorldSample{});
        interpCurr.assign(modelIds.size(), WorldSample{});
        for (std::size_t k = 0; k < modelIds.size(); ++k) {
            const auto* t = world.getComponent<nl::scene::TransformComponent>(modelIds[k]);
            interpPrev[k] = interpCurr[k] = decomposeWorldTRS(t->getWorldMatrix());
        }
        if (!renderer->loadEcsScene(objects.data(),
                                    static_cast<std::uint32_t>(objects.size()),
                                    lights.empty() ? nullptr : lights.data(),
                                    static_cast<std::uint32_t>(lights.size()),
                                    ambient, sceneName.c_str())) {
            nl::core::log::errorCh("viewer", "ecs scene rebuild failed: ", renderer->lastError());
            return false;
        }
        modelSig = computeModelSig();
        lightIdsSig = computeLightIdsSig();   // 纯实体 id 序（不含 preview key 哨兵）
        // M-E9：重建后实例数据当帧上屏（本块现于 ticking 上传点之后执行——
        // 不补一次，增删实体的本帧实例缓冲是旧集合）。
        if (!objects.empty() &&
            !renderer->updateEcsObjects(objects.data(),
                                        static_cast<std::uint32_t>(objects.size()))) {
            nl::core::log::errorCh("viewer", "ecs rebuild updateEcsObjects failed: ",
                                 renderer->lastError());
            return false;
        }
        // 机器出口（run.bat findstr 断言）：重建帧对象数一行。
        nl::core::log::infoCh("viewer", "ecs scene rebuilt: ", objects.size(),
                            " objects ", lights.size(), " lights (frame-boundary rebuild)");
        return true;
    };

    // ---- M-EFF1.3：场景 json 热重载（Scene 事件帧边界消费，主循环调 consumeHotSceneReload）----
    // World::deserialise 内部 = 结构校验 + 清空重建：version/nextID 校验失败发生在
    // 清空**之前**（保旧）；语法错误在解析 doc 时拦截（保旧）。已知限制：语义错
    // 中途失败 = 半新（可接受——改坏 json 本就是要修的状态，log 显式报错）。
    // traffic-city 场景不重建（路网/交通系统重挂不在本轮范围，提示重启）。
    // 灯/模型重收集 + loadEcsScene（M-SC7 可重入）+ interp 重置走 rebuild* 现成通道。
    auto reloadWorldFromJson = [&]() -> bool {
        if (trafficCity) {
            nl::core::log::warnCh("viewer",
                                 "hot reload: traffic-city scene change needs restart (not supported)");
            return false;
        }
        std::ifstream f(scenePath, std::ios::binary);
        if (!f) {
            nl::core::log::errorCh("viewer", "hot reload: cannot open ", scenePath);
            return false;
        }
        nlohmann::json doc;
        try {
            f >> doc;
        } catch (const nlohmann::json::exception& ex) {
            nl::core::log::errorCh("viewer", "hot reload: malformed json (kept old scene): ",
                                 ex.what());
            return false;
        }
        std::string derr;
        bool ok = false;
        try {
            ok = world.deserialise(doc, derr);
        } catch (const std::exception& ex) {
            nl::core::log::errorCh("viewer", "hot reload: deserialise threw: ", ex.what());
            return false;
        }
        if (!ok) {
            nl::core::log::errorCh("viewer", "hot reload: deserialise rejected: ", derr);
            return false;
        }
        if (doc.contains("ambient") && doc["ambient"].is_number())
            ambient = doc["ambient"].get<float>();
        // --preview-model 覆写重跑（与初始段同口径；失败不终止热更，仅报错）。
        if (!o.previewModel.empty()) {
            const std::string want = o.previewModel;
            auto ent = world.findEntityByName("preview-model");
            if (!ent) {
                nl::core::log::errorCh("viewer",
                                     "hot reload: --preview-model entity missing");
            } else {
                auto* model = world.getComponent<nl::scene::ModelComponent>(ent->id);
                if (!model) {
                    nl::core::log::errorCh("viewer",
                                         "hot reload: preview-model has no Model component");
                } else if (want.size() < 5 ||
                           want.compare(want.size() - 4, 4, ".glb") != 0) {
                    nl::core::log::errorCh("viewer", "hot reload: preview-model '",
                                         want.c_str(), "' rejected by whitelist (.glb)");
                } else {
                    model->meshFile = want;
                }
            }
        }
        // demo 系统重注册（deserialise 清空 systems_；SpinSystem/ReadCountSystem
        // 为函数局部类，同作用域可见）。
        if (ticking && !trafficCity) {
            world.registerSystem(std::make_unique<SpinSystem>(world));
            world.registerSystem(std::make_unique<ReadCountSystem>(world));
        }
        rebuildLightsFromWorld();
        return rebuildSceneObjects();
    };


    const bool hudOn = o.hudEnabled || o.profilingHud || o.propPanelOn;   // M-TR0 + M-SC10 additive
    // 相机：用 assetSphere 自动取景（未显式 --dist 时；skin 模式 skinRadius 同款
    // 系数 2.4——assetSphere 是场景联合球，N 物体铺开尺度由它自适应）。
    float camDist = o.distance;
    if (!o.distSet) {
        const float* sph = renderer->info().assetSphere;
        if (sph[3] > 0.0f) camDist = std::max(camDist, sph[3] * 2.4f);
    }
    nl::viewer::ViewerCamera camera;
    camera.setAspect(static_cast<float>(extent.width) / static_cast<float>(extent.height));
    camera.setOrbit(o.yawDeg, o.pitchDeg, camDist);
    // M-NG1 跟进：--pivot x,z（nmesh 局部空间）把轨道中心挪到建成区。
    if (o.pivotSet) {
        camera.setPivot(o.pivotX, o.pivotZ);
        nl::core::log::infoCh("viewer", "orbit pivot: ", o.pivotX, ", ", o.pivotZ);
    }
    // 效果对齐：--pivot-y（贴地 glb 球心 y≈0.49；不改缺省行为，逐位兼容）。
    if (o.pivotYSet) {
        camera.setPivotY(o.pivotY);
        nl::core::log::infoCh("viewer", "orbit pivotY: ", o.pivotY);
    }
    // P8 M-CAM b-segment：加载可选轨迹并按 CLI 选择相机模式（orbit 缺省 = 零回归）
    if (!o.cameraTrack.empty()) {
        if (!camera.loadTrack(o.cameraTrack.c_str()))
            nl::core::log::warnCh("viewer", "camera track load failed: ", o.cameraTrack);
    }
    {
        nl::viewer::CameraMode m = nl::viewer::CameraMode::Orbit;
        if (o.cameraMode == "free")       m = nl::viewer::CameraMode::Free;
        else if (o.cameraMode == "chase") m = nl::viewer::CameraMode::Chase;
        else if (o.cameraMode == "track" || !o.cameraTrack.empty()) m = nl::viewer::CameraMode::Track;
        if (m != nl::viewer::CameraMode::Orbit) camera.setMode(m);
    }
    edEmbed.bindCamera(&camera);   // M-E3：相机 RPC handler（scene 模式）
    edEmbed.bindScene(&objects, &world, &modelIds);   // M-E8：场景树数据源（World 全集 + idx 映射）
    edEmbed.bindMaterials(nullptr, &world, &modelIds);   // M-E5 材质读写 + M-E8 World 写回
    // M-E9/M-E10：场景编辑通道（编辑 RPC + 泛化描述表；灯缓冲/ambient/renderer
    // 指针供 setProp 灯同步与集合重建联动）。
    edEmbed.bindSceneEdit(&world, &lights, &lightIds, &ambient, o.preview, renderer.get());
    edEmbed.bindParticles(renderer.get());   // M-TOOL1：粒子调参 RPC（与 scene edit 同 renderer）

    // M-E8：sceneChanged 指纹——每渲染帧对 World 全集算 FNV1a（id/name/parent/
    // Model 参数/Light 参数），变化才 notify editor.sceneChanged（编辑器置 dirty
    // 自动刷新，替换手动 Refresh）。指纹覆盖所有变更源（脚本/系统/RPC 改参）。
    std::uint64_t sceneFpPrev = 0;
    bool sceneFpInit = false;
    auto sceneFingerprint = [&world]() -> std::uint64_t {
        std::uint64_t h = 1469598103934665603ull;
        auto mix = [&h](std::uint64_t v) { h ^= v; h *= 1099511628211ull; };
        auto mixF = [&mix](float f) {
            static_assert(sizeof(float) == 4, "float32 assumed");
            std::uint32_t b = 0;
            std::memcpy(&b, &f, 4);
            mix(static_cast<std::uint64_t>(b));
        };
        const auto& ids = world.getEntityIDs();
        mix(static_cast<std::uint64_t>(ids.size()));
        for (nl::scene::EntityID id : ids) {
            mix(static_cast<std::uint64_t>(id));
            auto par = world.getParentID(id);
            mix(par ? static_cast<std::uint64_t>(*par) : 0ull);
            for (char c : world.getName(id)) mix(static_cast<unsigned char>(c));
            if (const auto* mc = world.getComponent<nl::scene::ModelComponent>(id)) {
                mix(1);
                for (char c : mc->meshFile) mix(static_cast<unsigned char>(c));
                mixF(mc->tint.x); mixF(mc->tint.y); mixF(mc->tint.z);
                mixF(mc->roughness); mixF(mc->metallic);
            }
            if (const auto* lc = world.getComponent<nl::scene::LightComponent>(id)) {
                mix(2);
                mix(static_cast<std::uint64_t>(lc->type));
                mixF(lc->intensity);
                mixF(lc->color.x); mixF(lc->color.y); mixF(lc->color.z);
                mixF(lc->direction.x); mixF(lc->direction.y); mixF(lc->direction.z);
                mixF(lc->position.x); mixF(lc->position.y); mixF(lc->position.z);   // M-E10
                mixF(lc->range);                                                    // M-E10
                mix(lc->shadow ? 1ull : 0ull);                                      // M-E10
            }
            if (const auto* tc = world.getComponent<nl::scene::TransformComponent>(id)) {
                mix(3);   // M-E10：Transform 进指纹（泛化编辑 → sceneChanged 推送）
                mixF(tc->local.position.x); mixF(tc->local.position.y); mixF(tc->local.position.z);
                mixF(tc->local.scale.x); mixF(tc->local.scale.y); mixF(tc->local.scale.z);
                mixF(tc->local.rotation.x); mixF(tc->local.rotation.y);
                mixF(tc->local.rotation.z); mixF(tc->local.rotation.w);
            }
        }
        return h;
    };

    // ---- P8 M-GL2：场景模式双帧时钟 + game.* console + M-S3 音频场景集成 ----
    nl::core::GameClock gameClock;
    // M-UI0：UiSink 装配提前到脚本装载之前（runNormal 同修——Entry 装载期就调 Ui.*）。
    ViewerRmlUiSink rmlUiSink;
    rmlUiSink.renderer = renderer.get();
    nl::script::uiSetSink(o.rmluiDemo ? &rmlUiSink : nullptr);   // M-UI0：未开 = 解绑
    nl::core::console::Console& sceneConsole = nl::core::console::Console::get();
    registerGameConsole(&gameClock);          // game.pause/timeScale/status
    nl::audio::registerAudioConsole(sceneConsole);
    // P8 M-CAM b-segment：相机 cvars（cam.mode/cam.smooth.*/cam.shake.*/cam.chase.*/cam.free.*）
    bool viewerHudEnabled = o.hudEnabled;
    registerViewerConsole(&camera, &viewerHudEnabled, window.nativeHandle());
    // M-S3：AudioWorld（realtime；设备不可用降级 offline——位置读回同步不依赖设备，
    // 截图自动化无扬声器也能跑）。声源绑定实体（按名），每个逻辑帧同步位置。
    nl::audio::AudioConfig audioCfg{};
    audioCfg.offline = false;
    audioCfg.spatialization = true;
    std::unique_ptr<nl::audio::AudioWorld> audioWorld;
    struct AudioBind { std::uint32_t src = 0; nl::scene::Entity ent{}; std::string name; };
    std::vector<AudioBind> audioBinds;
    auto ensureAudioWorld = [&]() -> nl::audio::AudioWorld* {
        if (audioWorld) return audioWorld.get();
        auto w = std::make_unique<nl::audio::AudioWorld>(audioCfg);
        if (!w->ok()) {
            nl::core::log::infoCh("viewer", "audio: device init failed (", w->error(), ") -> offline fallback");
            audioCfg.offline = true;
            w = std::make_unique<nl::audio::AudioWorld>(audioCfg);
        }
        if (!w->ok()) {
            nl::core::log::errorCh("viewer", "audio: AudioWorld init failed: ", w->error());
            return nullptr;
        }
        audioWorld = std::move(w);
        return audioWorld.get();
    };
    sceneConsole.registerCommand("audio.play",
        "create+start a looping spatial source bound to a scene entity: audio.play <wav> <entityName>",
        [&](const std::vector<std::string>& args) -> nl::core::console::CommandResult {
            if (args.size() != 2)
                return {false, "usage: audio.play <wav> <entityName>"};
            auto* w = ensureAudioWorld();
            if (!w) return {false, "audio.play: AudioWorld unavailable"};
            std::string createErr;
            const auto id = w->createSource(args[0], &createErr);
            if (id == 0) return {false, "audio.play: createSource failed: " + createErr};
            const auto ent = world.findEntityByName(args[1]);
            if (!ent) return {false, "audio.play: entity not found: " + args[1]};
            const auto* t = world.getComponent<nl::scene::TransformComponent>(ent->id);
            if (!t) return {false, "audio.play: entity has no Transform: " + args[1]};
            const auto p = t->getWorldPosition();
            w->configureSource(id, 1.0f, /*looping=*/true);
            w->setSourcePosition(id, {p.x, p.y, p.z});
            w->startSource(id);
            audioBinds.push_back({id, *ent, args[1]});
            char buf[128];
            std::snprintf(buf, sizeof(buf), "audio.play: src %u <-> %s @(%.3f, %.3f, %.3f)",
                          id, args[1].c_str(), p.x, p.y, p.z);
            return {true, std::string(buf)};
        });
    // M-GL3：渲染帧插值开关（--interp 初值；game.interp 运行时切换）。
    bool interpOn = o.interp;
    sceneConsole.registerCommand("game.interp",
        "toggle/set render-frame interpolation (on|off); render-only, never written back to sim",
        [&](const std::vector<std::string>& args) -> nl::core::console::CommandResult {
            if (args.size() == 1) {
                const auto& v = args[0];
                if (v == "on" || v == "1" || v == "true") interpOn = true;
                else if (v == "off" || v == "0" || v == "false") interpOn = false;
                else return {false, "usage: game.interp [on|off]"};
            } else if (args.size() > 1) {
                return {false, "usage: game.interp [on|off]"};
            } else {
                interpOn = !interpOn;   // 无参 = 翻转（game.pause 同款）
            }
            return {true, std::string("game.interp -> ") + (interpOn ? "on" : "off")};
        });
    // ---- M-GL4：脚本宿主装载（--script，scene 模式）----
    // 时序：exec lines 之前（脚本 Entry 注册的命令对 --console-exec 立即可用）；
    // ecsSetWorld 绑定后 OnTick/ECS 导出才可用。产物定位 = nl-script 工具同款
    //（proj/bin/Debug/net8.0/，GenerateRuntimeConfigurationFiles 保证唯一 rtc）。
    std::unique_ptr<nl::script::Vm> scriptVm;
    bool scriptLoaded = false;
    if (!o.scriptProject.empty()) {
        namespace fs = std::filesystem;
        const fs::path proj = o.scriptProject;
        const fs::path buildDir = proj / "bin" / "Debug" / "net8.0";
        // 产物定位（nl-script 工具同款 glob 口径）：runtimeconfig 唯一，dll 名
        // 按 AssemblyName（= runtimeconfig 名）——不按工程目录名（两者可不同）。
        fs::path rtc, dll;
        if (fs::is_directory(buildDir)) {
            for (const auto& e : fs::directory_iterator(buildDir)) {
                const std::string n = e.path().filename().string();
                if (n.size() >= 19 && n.rfind(".runtimeconfig.json") == n.size() - 19)
                    rtc = e.path();
            }
            if (!rtc.empty()) {
                // dll 名 = runtimeconfig 名去掉 ".runtimeconfig.json" 后缀 + ".dll"
                //（不能 replace_extension——那会从最后一个点替换成 *.runtimeconfig.dll）。
                const std::string n = rtc.filename().string();
                dll = buildDir / (n.substr(0, n.size() - 19) + ".dll");
            }
        }
        if (rtc.empty() || !fs::is_regular_file(dll)) {
            nl::core::log::errorCh("viewer", "script: build outputs missing under ", buildDir.string(),
                                 " (*.runtimeconfig.json + *.dll) — run: dotnet build ", proj.string());
            return 1;
        }
        nl::script::Result vr;
        // hosting API 口径：assembly/runtimeconfig 路径一律绝对化（相对路径在
        // load_assembly_and_get_function_pointer 一步可能 0x80131509）。
        scriptVm = nl::script::Vm::create(fs::absolute(rtc).string(), &vr);
        if (!scriptVm) {
            nl::core::log::errorCh("viewer", "script: Vm::create failed: ", vr.message);
            return 1;
        }
        const auto ir = nl::script::ScriptHost::get().init(
            scriptVm.get(), fs::absolute(o.scriptBootstrap).string());
        if (!ir.ok) {
            nl::core::log::errorCh("viewer", "script: ScriptHost init failed: ", ir.message);
            return 1;
        }
        // typeName 缺省推导（nl-script 工具同款双锚约定）：类名 = 工程目录名
        // 首字母大写 + "Script"，程序集名 = AssemblyName（= rtc 文件名，dll 同名）。
        std::string dirStem = proj.filename().string();
        if (!dirStem.empty())
            dirStem[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(dirStem[0])));
        // 程序集名 = rtc 文件名去掉 ".runtimeconfig.json"（19 字符）；stem() 只去
        // ".json" 会残留 ".runtimeconfig"（BootCall -101 的教训）。
        const std::string asmName = rtc.filename().string().substr(0, rtc.filename().string().size() - 19);
        const std::string typeName = o.scriptType.empty()
            ? ("NlScript.Examples." + dirStem + "Script, " + asmName) : o.scriptType;
        // World 绑定必须先于 loadScript：Entry（装载期）就会 FindByName，
        // 未绑 World = EcsCode.NoWorld → Entry 返回非 0（M-GL4 实证教训）。
        // M-SC5：Clock 同批绑定（Time 导出）；Input 不隐式建表（拍板口径）——
        // scene 模式无注入管线，脚本调 Input.* 得 kInputNoSource 即正确语义。
        nl::script::ecsSetWorld(&world);
        nl::script::timeSetClock(&gameClock);
        nl::script::inputSetWindow(&window);   // M-I5：inputTextPop 操作目标（scene 模式接现役窗口）
        // M-W2A：Audio 活实例 + 查询夹具世界（波 2 绑定域；仅 --script 装载段注入，
        // 零渲染符号零渲染路径；ensureAudioWorld() 设备失败降级 offline 已内建）。
        nl::script::audioSetWorld(ensureAudioWorld());
        static nl::physics::QueryScene scriptQueryScene;   // M-PQ0 fixture（5 静态体，build 一次）
        {
            std::string qErr;
            const bool qOk = scriptQueryScene.build(&qErr);
            nl::script::querySetScene(qOk ? &scriptQueryScene : nullptr);   // 失败 = 未绑语义
            if (!qOk)
                nl::core::log::warnCh("viewer", "script: query fixture build failed: ", qErr);
        }
        // M-SC6：现役相机适配源（ctx = runScene 的 ViewerCamera；orbit/free/chase
        // 模式感知落点 + fov clamp，见 camSourceSetPose 注释；未绑 = kCamNoSource）。
        g_viewerCamSource.ctx = &camera;
        nl::script::cameraSetSource(&g_viewerCamSource);
        const auto lr2 = nl::script::ScriptHost::get().loadScript(
            fs::absolute(dll).string(), typeName);
        if (!lr2.ok) {
            nl::core::log::errorCh("viewer", "script: loadScript failed: ", lr2.message);
            return 1;
        }
        scriptLoaded = true;
        nl::core::log::infoCh("viewer", "script: loaded ", dll.string(), " type=", typeName,
                            " (host-level OnTick on logic frame)");
    }
    // P8 M-SC10：属性面板帧外持久 State（帧前拷入 hud / 帧后拷回编辑——
    // drawWindow 编辑落在 hud 副本，不拷回 = 编辑丢失；M-T5 SignalPanel 同族纪律）。
    nl::renderer::PropPanel propPanel;
    nl::renderer::PropPanel::State propPanelState{};
    std::uint32_t propPanelBuiltGen = 0;   // 已重建的描述表代数（0 = 未重建）
    sceneConsole.registerCommand("game.script",
        "script host status (loaded dll/type, tick enabled/count); requires --script",
        [&](const std::vector<std::string>&) -> nl::core::console::CommandResult {
            if (!scriptLoaded) return {false, "game.script: no script loaded (run with --script <projectDir>)"};
            const auto& h = nl::script::ScriptHost::get();
            char sbuf[256];
            std::snprintf(sbuf, sizeof(sbuf),
                          "script: %s type=%s tick=%s count=%llu",
                          h.scriptDll().c_str(), h.scriptType().c_str(),
                          h.tickEnabled() ? "on" : "off",
                          static_cast<unsigned long long>(h.tickCount()));
            return {true, std::string(sbuf)};
        });
    // P8 M-GL5：TickGroup 注册制——逻辑帧组序的显式契约（tick_groups.hpp）。
    // 注册必须在 console-exec 预执行之前（否则 game.tickgroups 读到全 off——
    // 本轮实测教训：首版注册放帧循环前、预执行后，验收第一跑即暴露）。
    // M-GL2 既有执行顺序原样固化到组序：script OnTick → ECS world.tick → audio
    // 声源同步，映射为 PrePhysics → PostPhysics → PostUpdateWork（Physics 组本
    // 模式不注册；空组 runTick 时跳过）。语义逐位同旧 lambda：
    //   - scriptTick(dt) 先行（spawn/remove 排队，tick 开头 flush 语义不变）；
    //   - tickParallel 失败置 failed（原 return 跳过当帧 audio → audio 组以
    //     failed 为闸保持同语义）；
    //   - audioBinds 运行期可被 audio.play 追加 → 各 lambda 按引用读活值。
    bool failed = false;
    gameClock.scheduler().set(nl::core::TickGroup::PrePhysics,
                              [&scriptLoaded](double dt, std::uint64_t) {
        if (!scriptLoaded) return;
        const auto sr = nl::script::ScriptHost::get().scriptTick(dt);
        if (!sr.ok)
            nl::core::log::errorCh("viewer", "script: ", sr.message);
    });
    gameClock.scheduler().set(nl::core::TickGroup::PostPhysics,
                              [&o, &world, &failed](double dt, std::uint64_t) {
        if (o.tickMode == "serial") {
            world.tick(dt);
        } else {
            std::string tickErr;
            if (!world.tickParallel(dt, 4, tickErr)) {
                nl::core::log::errorCh("viewer", "ecs tickParallel failed: ", tickErr);
                failed = true;
            }
        }
    });
    gameClock.scheduler().set(nl::core::TickGroup::PostUpdateWork,
                              [&failed, &world, &audioBinds, &audioWorld](double, std::uint64_t) {
        if (failed) return;   // ECS tick 失败当帧跳过（旧 return 语义）
        for (const auto& b : audioBinds) {
            const auto* t = world.getComponent<nl::scene::TransformComponent>(b.ent.id);
            if (!t) continue;
            const auto p = t->getWorldPosition();
            audioWorld->setSourcePosition(b.src, {p.x, p.y, p.z});
        }
    });
    nl::core::log::infoCh("viewer", "tick groups: ", nl::core::tickGroupName(nl::core::TickGroup::PrePhysics),
                        "->", nl::core::tickGroupName(nl::core::TickGroup::PostPhysics),
                        "->", nl::core::tickGroupName(nl::core::TickGroup::PostUpdateWork),
                        " (registered=", gameClock.scheduler().registeredCount(), ")");
    for (const auto& line : o.consoleExecLines) {
        const auto r = sceneConsole.exec(line);
        if (r.ok()) {
            nl::core::log::infoCh("viewer", "console exec [0] ", line, " -> ", r.output);
        } else {
            nl::core::log::errorCh("viewer", "console exec [", r.exitCode(), "] ", line, " -> ", r.output);
        }
    }

    const auto st = nl::renderer::status();
    const auto& info = renderer->info();
    nl::core::log::infoCh("viewer", "backend: ", st.backend, " | ", info.adapterName);
    nl::core::log::infoCh("viewer", "mode: scene | objects=", info.instanceCount,
                        " triangles=", info.triangleCount,
                        " model=", info.modelName,
                        " | HUD: ", hudOn ? "on" : "off",
                        " | case: ESC=quit, F12=PNG");

    if (o.screenshot) {
        std::string err;
        if (!prepareScreenshotDirs(o.screenshotPath, err)) {
            nl::core::log::errorCh("viewer", err);
            return 1;
        }
        nl::core::log::infoCh("viewer", "screenshot mode: ", o.frames, " frames -> ",
                            std::filesystem::absolute(o.screenshotPath).string());
    }

    using clock = std::chrono::steady_clock;
    auto last = clock::now();
    std::uint64_t frame = 0;
    int colorIndex = o.color;
    int screenshotsSaved = 0;
    double dtSumMs = 0.0;
    double dtMaxMs = 0.0;

    while (!window.shouldClose()) {
        NL_PROFILE_ZONE("viewer.frame");   // M-TR0：整帧 zone
        window.pollEvents();
        edEmbed.pump();   // M-E2：编辑器 RPC 泵（未连接时空操作）
        // M-EFF1：资产热重载轮询（--hot-reload 默认关 = 空操作）。
        if (o.hotReload) {
            renderer->hotReloadTick(
                std::chrono::duration<double, std::milli>(
                    clock::now().time_since_epoch()).count());
        }
        // M-EFF1.3：场景 json 热重载消费（帧边界；失败保旧，log 显式报错）。
        if (renderer->consumeHotSceneReload()) {
            (void)reloadWorldFromJson();
        }
        if (window.keyPressed(nl::core::Key::F10)) {   // M-I3：指针锁定切换（Esc=退出约定让位，§7.3 留痕）
            const bool nowCap = !window.mouseCaptured();
            window.setMouseCaptured(nowCap);
            nl::core::log::infoCh("viewer", "mouse capture -> ", nowCap ? "on (F10)" : "off (F10)");
        }
        // M-I5：文件拖拽消费（--drop-sim 首帧注入同一队列；真实 OS 拖拽事件不进对拍）。
        // 消费点只出 log 锚（模型加载集成留给游戏壳/编辑器，P8-INPUT-PLAN §7.3 留痕）。
        if (frame == 0 && !o.dropSim.empty()) window.feedDroppedPath(o.dropSim);
        for (const auto& dropped : window.consumeDroppedPaths())
            nl::core::log::infoCh("viewer", "drop -> ", dropped);
        if (window.keyPressed(nl::core::Key::Escape)) {
            nl::core::log::infoCh("viewer", "ESC -> exit");
            break;
        }
        float dx = 0.0f, dy = 0.0f, scroll = 0.0f;
        window.consumeMouse(dx, dy, scroll);
        if (window.leftButtonDown() && (dx != 0.0f || dy != 0.0f)) camera.orbit(dx, dy);
        if (scroll != 0.0f) camera.zoom(scroll);
        // P8 M-CAM b-segment：玩法相机输入（WASD 移动 + 鼠标 look + T 切换 Chase↔Free）
        camera.lookPx[0] = dx; camera.lookPx[1] = dy;
        {
            nl::core::FreeDrive fd{};
            fd.move[2] = (window.rawKeyDown(87) ? 1.0f : 0.0f) - (window.rawKeyDown(83) ? 1.0f : 0.0f); // W/S
            fd.move[0] = (window.rawKeyDown(68) ? 1.0f : 0.0f) - (window.rawKeyDown(65) ? 1.0f : 0.0f); // D/A
            fd.move[1] = (window.rawKeyDown(32) ? 1.0f : 0.0f) - (window.rawKeyDown(341) ? 1.0f : 0.0f); // Space/LCtrl
            fd.boost   = window.rawKeyDown(340) != 0;  // LeftShift
            camera.freeInput = fd;
        }
        camera.camToggleEdge = window.keyPressed(nl::core::Key::T);

        const char* capturePath = nullptr;
        if (window.keyPressed(nl::core::Key::F12)) {
            capturePath = o.screenshot ? o.screenshotPath.c_str() : nullptr;
        }
        if (o.screenshot && frame + 1 == static_cast<std::uint64_t>(o.frames))
            capturePath = o.screenshotPath.c_str();

        nl::core::Extent resized{};
        if (window.consumeResize(resized) && resized.width > 0 && resized.height > 0) {
            renderer->resize({static_cast<std::uint32_t>(resized.width),
                              static_cast<std::uint32_t>(resized.height)});
            camera.setAspect(static_cast<float>(resized.width) / static_cast<float>(resized.height));
        }

        const auto now = clock::now();
        const double dtMs = std::chrono::duration<double, std::milli>(now - last).count();
        last = now;
        // P8 M-GL2：钉渲染帧 delta（对拍确定性）——fixed-dt 下 240 帧恰好 240 tick，
        // 与旧「逐渲染帧固定步长」轨迹逐位一致 → 既有基线零重拍。
        const double clockDtMs = (o.fixedDtMs > 0.0) ? o.fixedDtMs : dtMs;
        ++frame;
        if (o.screenshot) {
            dtSumMs += dtMs;
            if (dtMs > dtMaxMs) dtMaxMs = dtMs;
        }

        // ---- M-E1b.5 渲染用例：逐帧 tick + 刷实例矩阵 ----
        // 固定 dt = 1/60（截图确定性：真实 dt 会让 parallel/serial 截图不可比；
        // HUD deterministic 已有固定样本先例）。tick 在 renderFrame 之前——
        // 本帧 tick 的矩阵本帧就上屏（updateEcsObjects 的 upload 先于
        // renderFrame 的命令列表执行）。
        if (ticking) {
            // 逻辑帧步长由 GameClock::kStep 携带（M-GL5 起组回调经 dt 参数透传）。
            // P8 M-GL3：tick 前 snapshot prev（上一 tick 边界态 = 上帧 tick 后态）。
            // 无条件维护（不依赖 interpOn——game.interp 运行时切换零毛刺）。
            for (std::size_t k = 0; k < modelIds.size(); ++k) {
                const auto* t = world.getComponent<nl::scene::TransformComponent>(modelIds[k]);
                interpPrev[k] = decomposeWorldTRS(t->getWorldMatrix());
            }
            // P8 M-GL2：逐渲染帧固定步长 → GameClock 双帧驱动（暂停=game.pause、
            // 倍速=game.timeScale、250ms 截断全在时钟内）。逻辑帧内：ECS tick +
            // M-S3 音频同步（声源随实体）。tickParallel 失败置 failed，callback 外断出。
            // P8 M-GL5：回调体迁移为 TickGroup 组注册（上方 PrePhysics/PostPhysics/
            // PostUpdateWork 三组），这里只喂时钟——组序 = 枚举序 = 旧 lambda 顺序。
            // P8 M-T3：--traffic-steps N>0 = 每渲染帧强制 N 个逻辑 tick（截图
            // 确定性口径，nav-crowd-steps 同款；0 = 时钟自然节奏，行为不变）。
            // 每次调用钉 kStep 毫秒 = 恰出 1 逻辑步（真实 dt 抖动会让 N 次调用
            // 产出不定步数，双跑 PNG 无法逐字节对拍）。
            if (o.trafficSteps > 0) {
                const double kStepMs = nl::core::GameClock::kStep * 1000.0;
                for (int ts = 0; ts < o.trafficSteps; ++ts)
                    gameClock.tick(kStepMs);
            } else {
                gameClock.tick(clockDtMs);
            }
            // P8 M-T3：交通 sim 日志锚（逐帧 odometer/arrived —— run.bat
            // findstr 证据源；位移可核：odometer 随帧单调增）。
            if (trafficSystem) {
                char tbuf[128];
                std::snprintf(tbuf, sizeof tbuf,
                              "traffic-city: frame=%llu ticks=%llu odometer=%.2f m arrived=%d",
                              static_cast<unsigned long long>(frame),
                              static_cast<unsigned long long>(trafficSystem->stepCount()),
                              trafficSystem->totalOdometer(),
                              trafficSystem->arrivedCount());
                nl::core::log::infoCh("viewer", tbuf);
            }
            if (failed) break;
            // M-SC7/M-E9：集合签名比对移至 ticking 块外帧边界（见帧尾块）——
            // tick on 语义等价（集合稳定点 = 帧尾，脚本 flush 均已落定），
            // tick off（preview/scene 缺省）RPC 增删实体同样每帧比对。
            // listener 随相机（渲染帧节奏——漫游时暂停听筒仍活；截图模式相机不动）。
            if (audioWorld) {
                float eye3[3];
                camera.eyePosition(eye3);
                audioWorld->setListenerPosition({eye3[0], eye3[1], eye3[2]});
            }
            // M-GL3：tick 后 snapshot curr（本帧最终 tick 边界态）。
            for (std::size_t k = 0; k < modelIds.size(); ++k) {
                const auto* t = world.getComponent<nl::scene::TransformComponent>(modelIds[k]);
                interpCurr[k] = decomposeWorldTRS(t->getWorldMatrix());
            }
            // 刷新实例数据：Transform 重取世界矩阵（getWorldMatrix 递归现算，
            // 改 rotation 即生效）。tint/材质不变，updateEcsObjects 全量覆盖。
            // M-GL3：交互态 interpOn 时渲染帧用 prev/curr 插值态（alpha =
            // accumulator/step，bevy overstep/timestep 同口径），渲染专用不回写
            // 组件。截图模式恒走原 getWorldMatrix() 路径（截图=确定性产物：
            // 与不插值同一代码路径 → PNG 逐字节同；分解→重构 roundtrip 非逐位，
            // 钉 alpha 仍会引入 1ulp 级差异，故不采用钉 alpha 方案——首版实测
            // PNG MD5 不等即此因）。插值数值证据走捕获帧 probe 日志。
            for (std::size_t k = 0; k < modelIds.size(); ++k) {
                const auto* t = world.getComponent<nl::scene::TransformComponent>(modelIds[k]);
                const auto* m = world.getComponent<nl::scene::ModelComponent>(modelIds[k]);
                nl::math::Mat4 wm;
                if (interpOn && !o.screenshot) {
                    const float a = static_cast<float>(gameClock.alpha());
                    const auto& s0 = interpPrev[k];
                    const auto& s1 = interpCurr[k];
                    wm = nl::math::mat4TRS(nl::math::lerpVec3(s0.pos, s1.pos, a),
                                           nl::math::slerpQuat(s0.rot, s1.rot, a),
                                           nl::math::lerpVec3(s0.scale, s1.scale, a));
                } else {
                    wm = t->getWorldMatrix();
                }
                std::memcpy(objects[k].world, wm.m, sizeof(objects[k].world));
                objects[k].tint[0] = m->tint.x;
                objects[k].tint[1] = m->tint.y;
                objects[k].tint[2] = m->tint.z;
                objects[k].roughness = m->roughness;
                objects[k].metallic  = m->metallic;
            }
            if (!renderer->updateEcsObjects(objects.data(),
                                            static_cast<std::uint32_t>(objects.size()))) {
                nl::core::log::errorCh("viewer", "ecs updateEcsObjects failed: ", renderer->lastError());
                failed = true;
                break;
            }
        }
        // ---- M-SC7/M-E9：帧边界集合签名比对（自 ticking 块移出）----
        // tick on：集合稳定点 = 帧尾（脚本 attach/detach flush、RPC 编辑均已落定）；
        // tick off（preview/scene 缺省）：RPC 增删实体/meshFile 变更同样每帧比对。
        // 签名 = Model(id, meshFile) + 灯实体 id 序（M-E9 扩；灯参数不进签名——
        // setProp 走 updateEcsLights 单 upload）。
        {
            bool needRebuild = false;
            if (auto sig = computeModelSig(); sig != modelSig) needRebuild = true;
            if (!needRebuild && computeLightIdsSig() != lightIdsSig) needRebuild = true;
            if (needRebuild && !rebuildSceneObjects()) {
                failed = true;
                break;
            }
        }
        // ---- M-E10：tick off 帧实例刷新（ticking 帧在上传点已覆盖）----
        // preview/scene 缺省 tickMode=off——泛化 Transform/材质编辑（World 写回）
        // 必须当帧上屏，画面才有「实时」反馈。与 ticking 帧同构（无插值——
        // tick off 无 prev/curr 样本语义）。值与初载同源，截图字节不受影响。
        if (!ticking && !modelIds.empty()) {
            for (std::size_t k = 0; k < modelIds.size(); ++k) {
                const auto* t = world.getComponent<nl::scene::TransformComponent>(modelIds[k]);
                const auto* m = world.getComponent<nl::scene::ModelComponent>(modelIds[k]);
                if (!t || !m) continue;
                const auto wm = t->getWorldMatrix();
                std::memcpy(objects[k].world, wm.m, sizeof(objects[k].world));
                objects[k].tint[0] = m->tint.x;
                objects[k].tint[1] = m->tint.y;
                objects[k].tint[2] = m->tint.z;
                objects[k].roughness = m->roughness;
                objects[k].metallic = m->metallic;
            }
            if (!renderer->updateEcsObjects(objects.data(),
                                            static_cast<std::uint32_t>(objects.size()))) {
                nl::core::log::errorCh("viewer", "ecs tick-off updateEcsObjects failed: ",
                                     renderer->lastError());
                failed = true;
                break;
            }
        }

        // M-E8：sceneChanged 推送（指纹变化帧 notify 一次；编辑器 dirty 刷新）。
        // 放 ticking 块外：preview/scene 缺省 tickMode=off（ticking=false），
        // 指纹仍须每帧比对（setMaterial 写回 World 的变更不依赖 tick）。
        {
            const std::uint64_t fp = sceneFingerprint();
            if (!sceneFpInit || fp != sceneFpPrev) {
                sceneFpInit = true;
                sceneFpPrev = fp;
                edEmbed.notifySceneChanged();
            }
        }

        // M-GL3 机器证据（捕获帧）：插值探针——PNG 恒走 tick 边界原路径（见上），
        // 日志记录真实 alpha 与 prev/curr/interp 数值（verify.py 孪生复算
        // lerp/slerp + SpinSystem 轨道位置）。暂停帧 prev==curr，插值态恒等于冻结态。
        if (o.screenshot && frame == static_cast<std::uint64_t>(o.frames) && interpOn &&
            !modelIds.empty()) {
            const double probeAlpha = gameClock.alpha();
            for (std::size_t k = 0; k < modelIds.size(); ++k) {
                const auto& s0 = interpPrev[k];
                const auto& s1 = interpCurr[k];
                const auto ip = nl::math::lerpVec3(s0.pos, s1.pos,
                                                   static_cast<float>(probeAlpha));
                const auto iq = nl::math::slerpQuat(s0.rot, s1.rot,
                                                    static_cast<float>(probeAlpha));
                char buf[512];
                std::snprintf(buf, sizeof(buf),
                              "interp probe: k=%zu alpha=%.6f"
                              " prev=(%.6f,%.6f,%.6f) curr=(%.6f,%.6f,%.6f)"
                              " interp=(%.6f,%.6f,%.6f)"
                              " pq=(%.6f,%.6f,%.6f,%.6f) cq=(%.6f,%.6f,%.6f,%.6f)"
                              " iq=(%.6f,%.6f,%.6f,%.6f)",
                              k, probeAlpha,
                              s0.pos.x, s0.pos.y, s0.pos.z,
                              s1.pos.x, s1.pos.y, s1.pos.z,
                              ip.x, ip.y, ip.z,
                              s0.rot.x, s0.rot.y, s0.rot.z, s0.rot.w,
                              s1.rot.x, s1.rot.y, s1.rot.z, s1.rot.w,
                              iq.x, iq.y, iq.z, iq.w);
                nl::core::log::infoCh("viewer", buf);
            }
        }

        // M-S3 机器证据（捕获帧，口径 frame == o.frames 与 PNG 同迭代）：AudioWorld
        // snapshot 是 DebugController 之后的权威状态——声源位置应与实体世界位置一致。
        // 暂停用例里这行即「暂停即停」的数值证词（位置冻结在暂停时刻）。
        if (o.screenshot && frame == static_cast<std::uint64_t>(o.frames) &&
            audioWorld && !audioBinds.empty()) {
            for (const auto& b : audioBinds) {
                for (const auto& s : audioWorld->snapshot()) {
                    if (s.id != b.src) continue;
                    const auto* t = world.getComponent<nl::scene::TransformComponent>(b.ent.id);
                    const auto p = t ? t->getWorldPosition() : nl::math::Vec3{};
                    const bool eq = std::fabs(p.x - s.position.x) < 1e-6f &&
                                    std::fabs(p.y - s.position.y) < 1e-6f &&
                                    std::fabs(p.z - s.position.z) < 1e-6f;
                    char buf[160];
                    std::snprintf(buf, sizeof(buf),
                                  "audio readback: src=%u entity=%s entityPos=(%.6f, %.6f, %.6f)"
                                  " srcPos=(%.6f, %.6f, %.6f) equal=%d",
                                  s.id, b.name.c_str(), p.x, p.y, p.z,
                                  s.position.x, s.position.y, s.position.z, eq ? 1 : 0);
                    nl::core::log::infoCh("viewer", buf);
                }
            }
            nl::core::log::infoCh("viewer", "audio clock state: simTime=", gameClock.simTime(),
                                " ticks=", gameClock.tickCount(),
                                " paused=", gameClock.paused() ? 1 : 0,
                                " scale=", gameClock.timeScale());
        }

        // M-GL4 机器证据（捕获帧，口径 frame == o.frames 与 PNG 同迭代）：脚本实体
        // 世界位置读回 + 宿主 tick 计数——verify.py 三重孪生（时钟 ticks 序列复推、
        // 轨道公式、脚本态 t 与宿主 tickCount 相等性）。暂停用例里 ticks=0 且位置
        // 停在场景初始态 = 「脚本随逻辑帧冻结」的数值证词。
        if (o.screenshot && frame == static_cast<std::uint64_t>(o.frames) && scriptLoaded) {
            const auto orb = world.findEntityByName("script-orb");
            if (orb) {
                const auto* t = world.getComponent<nl::scene::TransformComponent>(orb->id);
                if (t) {
                    const auto p = t->getWorldPosition();
                    char sbuf[200];
                    std::snprintf(sbuf, sizeof(sbuf),
                                  "script probe: ticks=%llu pos=(%.6f,%.6f,%.6f)",
                                  static_cast<unsigned long long>(nl::script::ScriptHost::get().tickCount()),
                                  p.x, p.y, p.z);
                    nl::core::log::infoCh("viewer", sbuf);
                }
            }
            nl::core::log::infoCh("viewer", "script clock state: simTime=", gameClock.simTime(),
                                " ticks=", gameClock.tickCount(),
                                " paused=", gameClock.paused() ? 1 : 0);
        }

        nl::renderer::FrameParams fp;
        // P8 M-CAM b-segment：runScene 无物理车体源（chassis 留空），仅推进玩法相机
        camera.update(static_cast<float>(dtMs) * 0.001f);
        const auto vp = camera.viewProjection();
        std::memcpy(fp.mvp, vp.m, sizeof(fp.mvp));   // model = 单位阵 → mvp = viewProj
        // M-AA0：--taa jitter 注入（viewer_mode_normal 同款）。
        // M-AA1：序列 8 点 Halton(2,3) → R2 无限序列（Carrot
        // CameraBufferObject.cpp r2Sequence 同款：塑料数 g=1.32471795724474602596，
        // fract(0.5+a_i*frame)，逐帧不重复、无需取模）。
        if (o.taaEnable) {
            const float g  = 1.32471795724474602596f;
            const float a1 = 1.0f / g;
            const float a2 = 1.0f / (g * g);
            const float fn = static_cast<float>(frame);
            const float rx = std::fmod(0.5f + a1 * fn, 1.0f);
            const float ry = std::fmod(0.5f + a2 * fn, 1.0f);
            const float jx = (2.0f * (rx - 0.5f)) / float(o.width);
            const float jy = (-2.0f * (ry - 0.5f)) / float(o.height);
            fp.mvp[12] += jx;
            fp.mvp[13] += jy;
        }
        // M-RT0：后向相机 mvp（--mirror 开才算；缺省关闭零开销）。
        if (o.mirrorEnable) {
            const auto mir = computeMirrorViewProjection(camera, camera.yawDegrees(),
                                                          camera.pitchDegrees(),
                                                          camera.distance(),
                                                          float(o.width) / float(o.height));
            std::memcpy(fp.mirrorMvp, mir.m, sizeof(fp.mirrorMvp));
            fp.mirrorEnable = true;
        }

        // M-I4：屏幕拾取（--pick 交互 = 左键按下事件反投影；--pick-at 注入 = 首帧
        // 定点执行）。结果只进 log 锚（"pick -> ..."），零渲染路径改动（A 类口径）。
        if (o.pick || !o.pickAt.empty()) {
            bool doPick = false;
            float px = 0.0f, py = 0.0f;
            // runScene 的 frame 是 1-based（++frame 在循环首段，尾帧锚 frame == o.frames
            // 同口径）——首帧注入点 = frame == 1。dropSim（循环首段 ++frame 之前）才是 0。
            if (!o.pickAt.empty() && frame == 1) {
                if (std::sscanf(o.pickAt.c_str(), "%f,%f", &px, &py) == 2) doPick = true;
                else nl::core::log::errorCh("viewer", "invalid --pick-at (want px,py): ", o.pickAt);
            } else if (o.pick) {
                nl::core::MouseButtonEvent mbEvents[8];
                if (const std::size_t n = window.consumeMouseButtonEvents(mbEvents, 8))
                    for (std::size_t i = 0; i < n; ++i)
                        if (mbEvents[i].button == 0 && mbEvents[i].down) { doPick = true; break; }
                if (doPick) window.mousePosition(px, py);
            }
            if (doPick) {
                const auto fb = window.framebufferSize();
                nl::math::Vec3 ro{}, rd{};
                if (nl::viewer::screenRay(vp.m, fb.width, fb.height, px, py, ro, rd)) {
                    static nl::viewer::PickContext pickCtx;   // meshFile AABB 缓存（进程级）
                    const auto hit = pickCtx.pick(world, modelIds, ro, rd);
                    if (hit.entityId != 0)
                        nl::core::log::infoCh("viewer", "pick -> entity ", hit.entityId,
                                              " name=", hit.name, " mesh=", hit.meshFile,
                                              " t=", hit.t, " px=", px, " py=", py);
                    else
                        nl::core::log::infoCh("viewer", "pick -> none px=", px, " py=", py);
                } else {
                    nl::core::log::errorCh("viewer", "pick ray failed px=", px, " py=", py);
                }
            }
        }
        // M8.2：rt 模式射线生成输入（runScene 同构接线；其它模式不读）。
        std::memcpy(fp.viewProj, vp.m, sizeof(fp.viewProj));
        fp.rtDebugMode = o.rtDebugMode;
        // M-ASG1 §3：TOD 曲线采样——太阳方位/仰角/光色/强度改写第一盏方向灯 +
        // ambient 重传灯缓冲；雾/天穹两色进 fp（skybg pass 消费）。纯 CPU 侧参数
        // 面改写（复用 updateEcsLights + weather 链路，不新建 pass）。激活期间
        // 接管 preview cvar 光照链与天气链（TOD 优先，避免双向互写）。
        if (o.todHour >= 0.0 && !todKeys.empty()) {
            TodKey ts;
            todSample(todKeys, o.todHour, ts);
            constexpr double kD2Rtod = 3.14159265358979323846 / 180.0;
            const double azR = ts.az * kD2Rtod, elR = ts.el * kD2Rtod;
            const float ce = static_cast<float>(std::cos(elR));
            const float se = static_cast<float>(std::sin(elR));
            for (auto& l : lights) {
                if (l.type == 0) {   // 第一盏方向灯 = 键光（阴影槽位分配同样取前序）
                    l.dir[0] = -ce * static_cast<float>(std::sin(azR));
                    l.dir[1] = -se;
                    l.dir[2] = -ce * static_cast<float>(std::cos(azR));
                    l.color[0] = static_cast<float>(ts.color[0]);
                    l.color[1] = static_cast<float>(ts.color[1]);
                    l.color[2] = static_cast<float>(ts.color[2]);
                    l.intensity = static_cast<float>(ts.intensity);
                    break;
                }
            }
            ambient = ts.ambient;
            if (!renderer->updateEcsLights(lights.data(),
                                           static_cast<std::uint32_t>(lights.size()),
                                           static_cast<float>(ambient))) {
                nl::core::log::errorCh("viewer", "tod: updateEcsLights failed: ", renderer->lastError());
            }
            fp.weatherAmbientScale = 1.0f;   // TOD 直接写 ambient，昼因子旁路
            fp.weatherZenith[0] = static_cast<float>(ts.zenith[0]);
            fp.weatherZenith[1] = static_cast<float>(ts.zenith[1]);
            fp.weatherZenith[2] = static_cast<float>(ts.zenith[2]);
            fp.weatherHorizon[0] = static_cast<float>(ts.horizon[0]);
            fp.weatherHorizon[1] = static_cast<float>(ts.horizon[1]);
            fp.weatherHorizon[2] = static_cast<float>(ts.horizon[2]);
            fp.weatherFogDensity = static_cast<float>(ts.fog);
        }
        fp.lightDir[3] = ambient;                    // w = ambient 透传（scene draw 也写灯缓冲）
        // M-E7：light.* cvar 覆写（场景 JSON ambient 之上的显式调光通道；未调光零回归）。
        applyLightCvars(fp);
        // M-E7（Q-E7-1 拍板 A）：preview 光照实时链——psScene 的 ambient/灯向走
        // 灯缓冲（fp.lightDir 只有 probe/trace 链消费），cvar 变化帧经
        // updateEcsLights 重传灯缓冲（方向 = cvar 指向光源单位向量取反）。
        // 变化检测缓存初值 = -999（必不等于合法 ambient），首帧对齐一次。
        // M-ASG1 §3：TOD 激活时接管（避免与 cvar 链双向互写）。
        if (o.preview && !lights.empty() && o.todHour < 0.0) {
            auto& cons = nl::core::console::Console::get();
            const auto* azv = cons.findCVar("light.sunAzimuth");
            const auto* elv = cons.findCVar("light.sunElevation");
            const auto* ambv = cons.findCVar("light.ambient");
            if (azv && elv && ambv) {
                const double azC = azv->value().f, elC = elv->value().f, ambC = ambv->value().f;
                if (azC != prevAz_ || elC != prevEl_ || ambC != prevAmb_) {
                    constexpr double kD2R = 3.14159265358979323846 / 180.0;
                    const double azR = azC * kD2R, elR = elC * kD2R;
                    const float ce = static_cast<float>(std::cos(elR));
                    const float se = static_cast<float>(std::sin(elR));
                    auto& key = lights.front();
                    key.dir[0] = -ce * static_cast<float>(std::sin(azR));
                    key.dir[1] = -se;
                    key.dir[2] = -ce * static_cast<float>(std::cos(azR));
                    if (renderer->updateEcsLights(lights.data(),
                                                  static_cast<std::uint32_t>(lights.size()),
                                                  static_cast<float>(ambC))) {
                        prevAz_ = azC; prevEl_ = elC; prevAmb_ = ambC;
                    }
                }
            }
        }
        // M-NL2 后续（拍板 B）：scene 链 ambient 昼因子——runScene 此前零天气
        // 字段填充（Q14-4 时代口径），此处只接 ambient scale（缺省 1 保形）；
        // 天穹/太阳仍仅 probe 链消费。M-ASG1 §3：TOD 激活时旁路（TOD 接管）。
        if (o.weatherSeed >= 0 && o.todHour < 0.0) {
            nl::core::WeatherKind presetW = nl::core::WeatherKind::kCount;
            if (!o.weatherPreset.empty())
                presetW = nl::core::weatherKindFromName(o.weatherPreset.c_str());
            const nl::core::WeatherState wsW = nl::core::evaluateWeather(
                static_cast<std::uint64_t>(o.weatherSeed),
                o.weatherT + o.weatherTStep * static_cast<double>(frame), presetW);
            fp.weatherAmbientScale =
                static_cast<float>(std::clamp(wsW.sunIntensity, 0.0, 1.0));
            // M-NL2-C：天穹两色 + 高度雾透传（--sky-bg 天穹背景 pass 消费；与
            // ecs 主链 2729~2740 同源表达式。scene 链此前不读，缺省终值 = 白天
            // 蓝）。同口径 CLI >=0 锁定雾参数。
            fp.weatherZenith[0] = static_cast<float>(wsW.skyZenithR);
            fp.weatherZenith[1] = static_cast<float>(wsW.skyZenithG);
            fp.weatherZenith[2] = static_cast<float>(wsW.skyZenithB);
            fp.weatherHorizon[0] = static_cast<float>(wsW.skyHorizonR);
            fp.weatherHorizon[1] = static_cast<float>(wsW.skyHorizonG);
            fp.weatherHorizon[2] = static_cast<float>(wsW.skyHorizonB);
            fp.weatherFogDensity = static_cast<float>(
                o.weatherFogDensity >= 0.0 ? o.weatherFogDensity : wsW.fogDensity);
            fp.weatherFogHeight  = static_cast<float>(
                o.weatherFogHeight >= 0.0 ? o.weatherFogHeight : wsW.fogHeight);
        }
        // M-NL2-C：--sky-bg 进 scene 链（runScene 侧填充点；probeSkyBg 同旗标）。
        fp.sceneSkyBg = o.skyBg;
        fp.cullBack = o.cullBack;
        // M-ASG1 §0：psScene 读 g_options.x（mode 6 = 城市卡通；缺省 0 = 旧写死
        // 0.0f 逐字节一致）。HUD combo 运行时切换同链路生效。
        fp.shading = o.shading;                      // psScene mode 分支（缺省 textured）
        fp.wireframe = o.wireframe;
        // M-NL0：bloom（--bloom 缺省关；与 ecs 主链填充点同步）
        fp.bloomEnable = o.bloomEnable;
        fp.bloomThreshold = static_cast<float>(o.bloomThreshold);
        fp.bloomWeight = static_cast<float>(o.bloomWeight);
        // M-NL1：godrays（--godrays 缺省关；与 ecs 主链填充点同步）
        fp.godraysEnable = o.godraysEnable;
        fp.godraysWeight = static_cast<float>(o.godraysWeight);
        // M-AA0：TAA（--taa 缺省关；与 ecs 主链填充点同步）
        fp.taaEnable = o.taaEnable;
        // M-ASG0：--shadow-hw 走 scene 链 b2 写点（psScene 阴影分支消费；
        // Vulkan 后端 renderer 内部自动回落）。
        fp.shadowHw = o.shadowHw;
        // M-ASG1 §0：城市卡通的 toon/描边参数（shadeToonScene 消费 b1 扩展 +
        // psScene mode 分支；描边壳走 Scene::draw 的 outlineWidth 闸门）。
        // 缺省全 0/空 = 旧行为（bytes 保形）。
        fp.outlineWidth = o.outlineWidth;
        fp.outlineScreen = o.outlineScreen;
        fp.toonSoft = o.toonSoft;
        fp.toonRamp = !o.toonRampFile.empty();
        fp.toonTint[0] = o.toonTint[0];
        fp.toonTint[1] = o.toonTint[1];
        fp.toonTint[2] = o.toonTint[2];
        fp.toonTintStrength = o.toonTintStrength;
        fp.outlineColor[0] = o.outlineColor[0];
        fp.outlineColor[1] = o.outlineColor[1];
        fp.outlineColor[2] = o.outlineColor[2];
        fp.gtao = o.gtao;   // M-ASG2：GTAO（缺省关零扰动）
        fp.gtaoRadius = o.gtaoRadius;   // M-ASG2：AO 世界半径
        // M-GIV0：froxel 体积雾（缺省 density=0 关零扰动；两处 fp 填充点同步）
        fp.froxeDensity = o.froxeDensity;
        fp.froxeHeight = o.froxeHeight;
        fp.froxeFar = o.froxeFar;
        fp.froxePhase = o.froxePhase;
        fp.froxeShadow = o.froxeShadow;   // M-GIV1：键灯阴影注入（缺省 0）
        fp.wcGiv2a = o.wcGiv2a;           // M-GIV2a：世界缓存升级（缺省关）
        fp.meshRaster = o.meshRaster;   // M-MS0：mesh shader 硬件光栅（缺省关保形）
        // GIV2b Phase 2：--gi 城市链 + --city-filter S12 filter 验收尺（缺省全关
        // = bytes 零漂）。时域/空间参数复用 S12 字段口径（clamp 同 runNormal）。
        fp.cityGi = o.cityGi;
        if (o.cityFilter) {
            fp.filterTemporal     = true;
            fp.temporalEnable     = o.temporalEnable;
            fp.temporalAlpha      = std::clamp(o.temporalAlpha, 0.01f, 1.0f);
            fp.temporalHistoryMax = std::clamp(o.temporalHistoryMax, 1, 256);
            fp.filterSpatial      = o.filterSpatial;
            fp.filterReject       = o.filterReject;
            fp.rejectThreshold    = std::clamp(o.rejectThreshold, 0.0001f, 1.0f);
            fp.filterSync         = o.filterSync;
            fp.filterLumSigma     = std::clamp(o.filterLumSigma, 0.0f, 8.0f);
        }
        // GIV2b Phase 3：GI 分量直出对拍（S12 --filter-gi-dump 同款，城市链版）。
        // 不依赖 --city-filter（REF 无抖动确定性直出也要走此旗标）。
        if (o.filterGiDump) fp.filterGiDump = true;
        // M-E1b.3：视向量 V 来源——真实相机世界坐标（psScene 从 b1 cameraPos 读）。
        float eye3[3];
        camera.eyePosition(eye3);
        fp.eye[0] = eye3[0]; fp.eye[1] = eye3[1]; fp.eye[2] = eye3[2];
        // M-FT0：r.* 开关层——必须挂在 fp 填充块末尾（bloom/godrays 等在此块更晚
        // 处填 o.bloomEnable，挂早了会被覆写，2026-11-30 ft-m0 对拍实证）。
        applyRenderCvars(fp);
        applyWaterCvar(renderer.get(), o.water);   // M-FT2：r.water（拍板 A，只关侧）

        nl::renderer::HudFrame hud{};
        nl::renderer::RmlUiFrame rmlFrame{};   // M-UI0：--rmlui-demo 时启用并喂数
        SpriteDemoState spriteDemoState{};     // M-SP1：--sprite-demo 时启用并喂数
        nl::renderer::Sprite2DFrame spriteFrame{};   // M-SP1：renderFrame 尾参
        // M-C2：主面板随 --hud（runScene 缺省可见语义收敛为显式门）——M-SC10
        // additive 不连带主面板（--no-hud + --prop-panel = 只画 script props；
        // profiling-hud 独立窗口的 M-TR0 抑制语义不变，profiling 块内再覆写）。
        hud.panelShow = o.hudEnabled;
        // P8 M-SC10：属性面板同步 + 挂入（additive 独立窗口默认关；hudOn 含 --prop-panel）。
        if (o.propPanelOn && scriptLoaded) {
            propPanelSync(propPanelState, propPanelBuiltGen, scriptLoaded);
            hud.propPanel = &propPanel;
            hud.propPanelState = propPanelState;   // 整份拷入（M-T5 教训）
        }
        if (hudOn) {
            const auto e = renderer->extent();
            hud.displayWidth  = static_cast<float>(e.width);
            hud.displayHeight = static_cast<float>(e.height);
            hud.yawDeg = camera.yawDegrees();
            hud.pitchDeg = camera.pitchDegrees();
            hud.distance = camera.distance();
            hud.backend = st.backend;
            hud.adapter = info.adapterName.c_str();
            // M-TR0 K1/K5 + M-TR1 K2：默认关的独立性能统计窗口（--profiling-hud）。
            // 只开此窗口时藏掉常驻 HUD 面板，避免 --hud 基线与本开关耦合。
            if (o.profilingHud) {
                auto& pd = hud.profilingDebug;
                pd.show = true;
                pd.lineCount = 4;
                std::snprintf(pd.lines[0], nl::renderer::ProfilingDebugUi::kLineChars,
                              "draw calls : %u", info.drawCalls);
                std::snprintf(pd.lines[1], nl::renderer::ProfilingDebugUi::kLineChars,
                              "instances  : %u", info.instanceCount);
                std::snprintf(pd.lines[2], nl::renderer::ProfilingDebugUi::kLineChars,
                              "triangles  : %u", info.triangleCount);
                std::snprintf(pd.lines[3], nl::renderer::ProfilingDebugUi::kLineChars,
                              "proc mem   : %.1f MB",
                              nl::profiler::processWorkingSetBytes() / 1e6);
                if (!o.hudEnabled) hud.panelShow = false;
            }
            hud.debugLayer = info.debugLayer.c_str();
            hud.mode = camera.modeName();       // P8 M-CAM b-segment：显示当前相机模式（orbit/free/chase/track）
            hud.stage = st.stage;
            hud.model = info.modelName.c_str();
            hud.triangleCount = static_cast<int>(info.triangleCount);
            hud.cullBack = o.cullBack;
            hud.colorIndex = colorIndex;
            hud.deterministic = o.screenshot;
            if (o.screenshot) {
                hud.fps = 60.0f;
                hud.frameMs = 16.67f;
                hud.frameMsCount = kFixedSampleCount;
                std::memcpy(hud.frameMsHistory, kFixedSamples, sizeof(kFixedSamples));
                hud.gpuMs = 0.63f;
                hud.gpuMsCount = kFixedSampleCount;
                std::memcpy(hud.gpuMsHistory, kFixedGpuSamples, sizeof(kFixedGpuSamples));
                hud.deltaSeconds = 1.0f / 60.0f;
                hud.mouseX = -100.0f; hud.mouseY = -100.0f;
            } else {
                hud.fps = dtMs > 0.0 ? static_cast<float>(1000.0 / dtMs) : 0.0f;
                hud.frameMs = static_cast<float>(dtMs);
                hud.deltaSeconds = static_cast<float>(std::max(dtMs / 1000.0, 1.0 / 1000.0));
            }
        }

        maybeTriggerRenderDocCapture(frame + 1, o.captureFrame);   // M-TR2
        // M-UI0：scene 模式 RmlUi 最小喂数（该路径无交互输入——demo 文档静态展示 +
        // C# 脚本操作；交互输入在 runNormal 主循环）。
        if (o.rmluiDemo) {
            rmlFrame.enabled = true;
            const auto re = renderer->extent();
            rmlFrame.displayWidth = static_cast<float>(re.width);
            rmlFrame.displayHeight = static_cast<float>(re.height);
            rmlFrame.deltaSeconds = 1.0f / 60.0f;
            rmlFrame.mouseX = -100.0f;
            rmlFrame.mouseY = -100.0f;
        }
        // M-SP1：scene 模式 sprite 最小喂数（同 runNormal 一套确定性数据；
        // 帧号纯函数保 --screenshot 路径可复现）。
        if (o.spriteDemo) {
            spriteDemoState.buildFrame(static_cast<std::uint64_t>(frame));
            spriteFrame.enabled = true;
            spriteFrame.sprites = spriteDemoState.sprites;
            spriteFrame.spriteCount = 24;
            spriteFrame.atlases = spriteDemoState.atlases;
            spriteFrame.atlasCount = 2;
            const auto se = renderer->extent();
            spriteFrame.displayWidth = static_cast<float>(se.width);
            spriteFrame.displayHeight = static_cast<float>(se.height);
            // 同 runNormal：camera 换算把 world 原点重定位到屏幕中心。
            spriteFrame.cameraX = -static_cast<float>(se.width) / (2.0f * 32.0f);
            spriteFrame.cameraY = static_cast<float>(se.height) / (2.0f * 32.0f);
            spriteFrame.pixelsPerUnit = 32.0f;
            if (o.rmluiDemo) {
                for (std::uint32_t id : {1u, 2u}) {
                    if (nvrhi::ITexture* tex = renderer->spriteAtlasTexture(id)) {
                        renderer->rmlRegisterExternalTexture(
                            nl::renderer::kRmlSpriteTexKeyBase + id, tex);
                    }
                }
            }
        }
        if (!renderer->renderFrame(o.clearColorSet ? nl::renderer::ClearColor{o.clearColor[0], o.clearColor[1], o.clearColor[2], o.clearColor[3]} : kColors[colorIndex], fp, capturePath,
                                   hudOn ? &hud : nullptr,
                                   o.rmluiDemo ? &rmlFrame : nullptr,
                                   o.spriteDemo ? &spriteFrame : nullptr)) {
            nl::core::log::errorCh("viewer", "renderFrame failed: ", renderer->lastError());
            failed = true;
            break;
        }
        renderer->drainMessages();
        // M-ABS2/4：IME 统一开关——RmlUi 输入框聚焦 或 console 输入行激活才开，
        // 其余帧一律关（反引号等热键不被中文输入法抢走）。逐帧幂等调用。
        if (o.rmluiDemo || (viewerHudEnabled && hud.wantCaptureKeyboard))
            window.setImeEnabled(rmlFrame.imeActive || (viewerHudEnabled && hud.wantCaptureKeyboard));
        else
            window.setImeEnabled(false);
        if (hud.propPanel) propPanelState = hud.propPanelState;   // M-SC10：编辑拷回
        NL_PROFILE_FRAME();   // M-TR0：present 完成处，对齐 RenderDoc 帧边界
        if (capturePath) {
            ++screenshotsSaved;
            nl::core::log::infoCh("viewer", "screenshot written: ", capturePath);
        }
        if (o.screenshot && frame % 15 == 0) {
            nl::core::log::infoCh("viewer", "ecs stats: objects ", info.instanceCount,
                                " | triangles ", info.triangleCount,
                                " | lights ", lights.size());
        }
        // 退出闸（同 runNormal：M15.2 根修 + M14C1 修正并留，自动化旗标任一即退出）。
        const bool autoRun2 = o.screenshot || o.passTiming || o.framesExplicit;
        if (autoRun2 && frame >= static_cast<std::uint64_t>(o.frames)) break;
        if (!autoRun2) std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }

    // M-E1b.5 机器出口（run.bat findstr 断言）：tick 模式 + 帧数 + 物体数。
    if (ticking) {
        nl::core::log::infoCh("viewer", "ecs tick summary: mode=", o.tickMode, " frames=", frame,
                            " spinObjects=", modelIds.size());
    }
    nl::core::log::infoCh("viewer", "shutdown ok (frames=", frame,
                        " screenshots=", screenshotsSaved,
                        " deviceErrors=", nl::core::log::deviceErrorCount(), ")");
    if (o.screenshot && frame > 1) {
        nl::core::log::infoCh("viewer", "frame timing: avg ",
                            dtSumMs / static_cast<double>(frame), " ms  max ",
                            dtMaxMs, " ms  over ", frame, " frames (unthrottled)");
    }
    if (o.screenshot && screenshotsSaved == 0) {
        nl::core::log::errorCh("viewer", "screenshot was not written");
        failed = true;
    }
    if (nl::core::log::deviceErrorCount() != 0 || nl::core::log::errorCount() != 0) {
        nl::core::log::errorCh("viewer", "acceptance failed: device/error counters must be zero");
        failed = true;
    }
    // M-GL4 收尾（次序铁律）：先解绑 World（热重载窗口兜底口径，s7g 同源）→
    // 卸脚本（内部先清 tickFn_ / 命令 thunk）→ 析构 Vm（hostfxr context 收官）。
    if (scriptLoaded) {
        nl::script::ecsSetWorld(nullptr);
        // M-W2A：Audio/Query 域解绑先于 audioWorld/scriptQueryScene 析构（S15 UAF 纪律）。
        nl::script::audioSetWorld(nullptr);
        nl::script::querySetScene(nullptr);
        const auto ur = nl::script::ScriptHost::get().unloadScript();
        if (!ur.ok)
            nl::core::log::errorCh("viewer", "script: unloadScript failed: ", ur.message);
        scriptVm.reset();
    }
    return failed ? 1 : 0;
}

// S0 定型：所有里程碑共用这一个分发器，新增模式只加 case，不改 main。

} // namespace nl::renderer::detail
