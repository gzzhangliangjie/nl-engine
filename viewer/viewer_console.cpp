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



VehicleCVars registerVehicleConsole(bool* driveHudOn) {
    using namespace nl::core::console;
    Console& c = Console::get();
    VehicleCVars v;
    v.throttleScale = &c.registerFloat("vehicle.throttleScale", 1.0,
                                       "M-D3 drive throttle multiplier [0,2]");
    v.steerScale    = &c.registerFloat("vehicle.steerScale", 1.0,
                                       "M-D3 drive steer multiplier [0,2]");
    v.debug         = &c.registerBool("vehicle.debug", false,
                                      "show the M-D3 drive debug window");
    v.debug->setOnChanged([driveHudOn](const CVar& cv) { *driveHudOn = cv.value().b; });
    return v;
}

auto resolveViewProjection(nl::viewer::ViewerCamera& camera,
                                  nl::physics::DebugScene& scene)
    -> decltype(camera.viewProjection()) {
    (void)scene;   // P8 M-CAM b-segment：chassis 钩子已在主循环每帧 feed（camera.chassis）
    return camera.viewProjection();
}

// M-RT0：后视镜 viewProj——以临时 OrbitCamera 复用现役相机绕同一 pivot 的
// yaw+180 反向视角（Q1 拍板：真后向相机，非主相机 UV 翻转）。fov/aspect/dist
// 与主相机同源，保证镜像画面构图一致；不改现役相机任何状态（无副作用）。
nl::core::Matrix4 computeMirrorViewProjection(nl::viewer::ViewerCamera& camera,
                                                      float yawDeg, float pitchDeg,
                                                      float dist, float aspect) {
    nl::core::OrbitCamera mirror;
    mirror.setAspect(aspect);
    mirror.setFovYDegrees(2.0f * std::atan(1.0f / camera.projectionYScale())
                          * 180.0f / 3.14159265358979323846f);
    mirror.setOrbit(yawDeg + 180.0f, pitchDeg, dist);
    return mirror.viewProjection();
}

// M-E7：light.* cvar → FrameParams.lightDir 覆写（反射胶水层消费链）。
// dirty 语义：三个 cvar 全部仍等于注册初值（= FrameParams 缺省光的换算值）时
// 不覆写 → 未调光的模式（含全部历史截图基线）bytes 逐位不变；任一被 set 过
// （编辑器光照面板经 engine.cvar.set / 控制台 `light.ambient 0.5`）才重算：
//   xyz = 单位指向光源向量 (cos(el)*sin(az), sin(el), cos(el)*cos(az))
//   w   = ambient
// 天气链（--weather-seed>=0）在其前写 fp——cvar 覆写放天气块之后 = 显式调光
// 优先（用户意图 > 模型缺省）。
bool applyLightCvars(nl::renderer::FrameParams& fp) {
    using nl::core::console::Console;
    Console& c = Console::get();
    const nl::core::console::CVar* az = c.findCVar("light.sunAzimuth");
    const nl::core::console::CVar* el = c.findCVar("light.sunElevation");
    const nl::core::console::CVar* amb = c.findCVar("light.ambient");
    if (!az || !el || !amb) return false;
    constexpr double kAz0 = 42.0, kEl0 = 49.9, kAmb0 = 0.28;
    if (az->value().f == kAz0 && el->value().f == kEl0 && amb->value().f == kAmb0)
        return false;   // 未调光：保持调用方既有值（零回归）
    constexpr double kDeg2Rad = 3.14159265358979323846 / 180.0;
    const double azR = az->value().f * kDeg2Rad;
    const double elR = el->value().f * kDeg2Rad;
    const float ce = static_cast<float>(std::cos(elR));
    const float se = static_cast<float>(std::sin(elR));
    fp.lightDir[0] = ce * static_cast<float>(std::sin(azR));
    fp.lightDir[1] = se;
    fp.lightDir[2] = ce * static_cast<float>(std::cos(azR));
    fp.lightDir[3] = static_cast<float>(amb->value().f);
    return true;
}

// M-EXT0：--sun <f> 直射光强度倍率覆写（weatherSunIntensity 通道；<0 不动）。
// 独立函数形态 = 零新增嵌套层（主循环已贴 MSVC C1061 深度红线）。
void applySunOverride(nl::renderer::FrameParams& fp, float sun) {
    if (sun >= 0.0f) fp.weatherSunIntensity = sun;
}

// ---- M-FT0（FEATURE-TOGGLES-PLAN §5/§6，2026-11-28 拍板）：r.* 渲染特性开关层 ----
// 注册单元（Bool 起步，14 个；缺省值 = FrameParams 现缺省）。独立函数形态：
// registerViewerConsole 与 runSelfTest（无窗）共用；幂等（已注册跳过）。
// 命名/纪律：console 在 core/，注册动作在 viewer 侧（图形符号零越界）；
// CLI 零新增分支（C1061 红线），全部走 `--console-exec "r.xxx 0|1"` 同一条 exec 路。
void registerRenderCvars() {
    using nl::core::console::Console;
    Console& c = Console::get();
    if (c.findCVar("r.bloom")) return;   // 幂等闸
    c.registerBool("r.bloom", false, "M-FT0 bloom post-chain 总开关（= bloomEnable）");
    c.registerBool("r.godrays", false, "M-FT0 god rays 总开关（= godraysEnable）");
    c.registerBool("r.ssr", false, "M-FT0 SSR 总开关（= ssr）");
    c.registerBool("r.gtao", false, "M-FT0 GTAO 总开关（= gtao）");
    c.registerBool("r.froxel", false, "M-FT0 froxel 体积雾总开关（1=密度下限 0.1 / 0=关）");
    c.registerBool("r.cityGi", false, "M-FT0 城市 GI 链总开关（= cityGi）");
    c.registerBool("r.filterTemporal", false, "M-FT0 S12 时域层（= filterTemporal）");
    c.registerBool("r.filterSpatial", false, "M-FT0 S12 空间层（= filterSpatial）");
    c.registerBool("r.filterReject", false, "M-FT0 S12 拒绝层（= filterReject）");
    c.registerBool("r.vsm", false, "M-FT0 VSM 虚拟阴影（= vsm）");
    c.registerBool("r.hiz", true, "M-FT0 Hi-Z 遮蔽剔除（= hizEnable；缺省开 = S6 口径）");
    c.registerBool("r.mirror", false, "M-FT0 后视镜 RTT（= mirrorEnable）");
    c.registerBool("r.pip", false, "M-FT0 画中画 RTT（= pipEnable）");
    c.registerBool("r.particles", false, "M-FT0 粒子叠加层（= particles）");
    // M-FT2（2026-12-01 拍板 A）：无开关特性补齐。
    c.registerBool("r.ibl", true, "M-FT2 IBL 全局开关（= iblEnable；关 = 环境光退缺省常数；开侧需 --env 启动装载）");
    c.registerBool("r.water", false, "M-FT2 水体链总开关（0 = setWaterEnable(false) 整链退缺省；1 = 需 --water 启动期建链才有效）");
}

// M-FT2：r.water cvar → Scene::setWaterEnable 每帧同步（拍板 A：只支持运行时
// 关；开侧需 --water 启动期建 pulling 管线/PSO——startupWater=true 时置回 1
// 才真正复链）。显式 set 过才动作（userSet 语义，M-FT1 口径）。
void applyWaterCvar(nl::renderer::Renderer* renderer, bool startupWater) {
    using nl::core::console::Console;
    Console& c = Console::get();
    const nl::core::console::CVar* v = c.findCVar("r.water");
    if (!renderer || !v || !v->userSet()) return;
    renderer->setWaterEnable(v->value().b && startupWater);
}

// M-FT0 胶水：r.* cvar → FrameParams 每帧同步（E7 dirty 语义——「从未 set」不
// 覆写 → 缺省态 bytes 逐位零回归；显式 set 过就写对应字段）。M-FT1 勘误：dirty
// 判据从「值!=注册缺省」改为 CVar::userSet()——值==缺省的显式 set（如 r.vsm 0
// 关 --vsm CLI、r.hiz 1 开缺省关链）曾被值相等的 dirty 代理误判「未动」不覆写，
// 开关死（ft-m1 首轮矩阵 vsm/hiz 全后端实锤）。消费面仍是 FrameParams 唯一权威
// （Scene 一行不碰）。
void applyRenderCvars(nl::renderer::FrameParams& fp) {
    using nl::core::console::Console;
    Console& c = Console::get();
    auto b = [&c](const char* name) -> int {
        const nl::core::console::CVar* v = c.findCVar(name);
        if (!v || !v->userSet()) return -1;          // 未注册或从未 set = 不覆写
        return v->value().b ? 1 : 0;
    };
    if (int s = b("r.bloom"); s >= 0) fp.bloomEnable = s;
    if (int s = b("r.godrays"); s >= 0) fp.godraysEnable = s;
    if (int s = b("r.ssr"); s >= 0) fp.ssr = s;
    if (int s = b("r.gtao"); s >= 0) fp.gtao = s;
    if (int s = b("r.froxel"); s >= 0)
        fp.froxeDensity = s ? (fp.froxeDensity > 0.0f ? fp.froxeDensity : 0.1f) : 0.0f;
    if (int s = b("r.cityGi"); s >= 0) fp.cityGi = s;
    if (int s = b("r.filterTemporal"); s >= 0) fp.filterTemporal = s;
    if (int s = b("r.filterSpatial"); s >= 0) fp.filterSpatial = s;
    if (int s = b("r.filterReject"); s >= 0) fp.filterReject = s;
    if (int s = b("r.vsm"); s >= 0) fp.vsm = s;
    if (int s = b("r.hiz"); s >= 0) fp.hizEnable = s;
    if (int s = b("r.mirror"); s >= 0) fp.mirrorEnable = s;
    if (int s = b("r.pip"); s >= 0) fp.pipEnable = s;
    if (int s = b("r.particles"); s >= 0) fp.particles = s;
    if (int s = b("r.ibl"); s >= 0) fp.iblEnable = s;
    // r.water 不经 fp（水体链开关在 Scene 成员 waterEnable_，upload 期定形）——
    // 每帧由 run 循环读此 cvar 调 renderer->setWaterEnable（见 applyWaterCvar）。
}



std::function<void()> registerViewerConsole(nl::viewer::ViewerCamera* camera, bool* hudEnabled,
                                           void* parentWindow) {
    using namespace nl::core::console;
    Console& c = Console::get();
    c.installBuiltins();
    registerRenderCvars();   // M-FT0：r.* 开关层注册（幂等，selftest 亦可独立调用）

    // M-FT2：r.all 群控——r.* 前缀全部 Bool CVar 一次置值（UE 补全 UI 风格；
    // r.all 0 = 全关含 hiz，r.all 1 = 全开。逐显式 set → userSet 置位 → 每帧
    // 胶水照常消费，不另开旁路）。
    c.registerCommand("r.all",
        "M-FT2：r.* 渲染开关群控（r.all <0|1>，含 hiz/ibl；逐 cvar 置值即时生效）",
        [&c](const std::vector<std::string>& args) {
            if (args.empty()) return CommandResult{false, "usage: r.all <0|1>"};
            const std::string& val = args[0];
            int n = 0;
            for (const auto& e : c.allEntries()) {
                if (!e.isCVar) continue;
                if (e.name.rfind("r.", 0) != 0) continue;
                if (nl::core::console::CVar* v = c.findCVar(e.name);
                    v && v->setFromString(val)) ++n;
            }
            return CommandResult{n > 0,
                "r.all " + val + " -> " + std::to_string(n) + " cvars set"};
        });

    // ---- M-ABS0：原生文件/文件夹对话框（真模态窗，只做手动验收，不进截图基线）----
    // 用法：dialog.open [ext,ext] / dialog.save [默认文件名] / dialog.folder
    // 路径全程 UTF-8（NFDe U8 变体），中文路径/中文标题直接可用；取消不算错误。
    auto dialogOutcome = [](const char* name, const std::optional<std::string>& path) {
        if (path) return CommandResult{true, std::string(name) + " -> " + *path};
        const char* err = nl::core::fileDialogLastError();
        return err ? CommandResult{false, std::string(name) + " failed: " + err}
                   : CommandResult{false, std::string(name) + ": cancelled"};
    };
    c.registerCommand("dialog.open",
        "M-ABS0：原生打开对话框；可选扩展名过滤（逗号分隔，如 glb,gltf；缺省=全部）",
        [parentWindow, dialogOutcome](const std::vector<std::string>& args) {
            nl::core::FileDialogFilter filter{"选中文件", args.empty() ? "*" : args[0].c_str()};
            nl::core::FileDialogOptions opts;
            opts.title        = "打开文件";
            opts.filters      = &filter;
            opts.filterCount  = 1;
            opts.parentWindow = parentWindow;
            return dialogOutcome("dialog.open", nl::core::openFileDialog(opts));
        });
    c.registerCommand("dialog.save", "M-ABS0：原生保存对话框；可选默认文件名",
        [parentWindow, dialogOutcome](const std::vector<std::string>& args) {
            nl::core::FileDialogFilter filter{"选中文件", "*"};
            nl::core::FileDialogOptions opts;
            opts.title        = "保存文件";
            opts.filters      = &filter;
            opts.filterCount  = 1;
            opts.defaultName  = args.empty() ? nullptr : args[0].c_str();
            opts.parentWindow = parentWindow;
            return dialogOutcome("dialog.save", nl::core::saveFileDialog(opts));
        });
    c.registerCommand("dialog.folder", "M-ABS0：原生选择文件夹对话框",
        [parentWindow, dialogOutcome](const std::vector<std::string>&) {
            nl::core::FileDialogOptions opts;
            opts.title        = "选择文件夹";
            opts.parentWindow = parentWindow;
            return dialogOutcome("dialog.folder", nl::core::pickFolderDialog(opts));
        });

    // ---- M-ABS1：手柄震动（XInput）。槽位寻址 0..3（GLFW jid ≠ XInput 槽位，见 gamepad.hpp）----
    c.registerCommand("pad.rumble", "M-ABS1：手柄震动 pad.rumble <low 0..1> <high 0..1> [slot 0..3]",
        [](const std::vector<std::string>& args) {
            if (args.size() < 2) return CommandResult{false, "usage: pad.rumble <low 0..1> <high 0..1> [slot]"};
            const float lo = static_cast<float>(std::strtod(args[0].c_str(), nullptr));
            const float hi = static_cast<float>(std::strtod(args[1].c_str(), nullptr));
            const int   slot = args.size() >= 3 ? static_cast<int>(std::strtol(args[2].c_str(), nullptr, 10)) : 0;
            const bool ok = nl::core::gamepad::setRumble(slot, lo, hi);
            return CommandResult{ok,
                std::string("pad.rumble slot=") + std::to_string(slot) + " low=" + std::to_string(lo) +
                " high=" + std::to_string(hi) + (ok ? "" : "  (no pad in slot / call failed)")};
        });
    c.registerCommand("pad.stop", "M-ABS1：停止震动（全槽位，或指定 slot）",
        [](const std::vector<std::string>& args) {
            if (args.empty()) { nl::core::gamepad::stopAllRumble(); return CommandResult{true, "pad.stop -> all slots"}; }
            const int slot = static_cast<int>(std::strtol(args[0].c_str(), nullptr, 10));
            nl::core::gamepad::stopRumble(slot);
            return CommandResult{true, "pad.stop -> slot " + std::to_string(slot)};
        });

    // cvar 初值取当前实际状态（相机可能被 --dist/--fov 类 CLI 预置过，别写死 45/4.2）
    CVar* const fov  = &c.registerFloat("cam.fov", camera->fovYDegrees(), "vertical fov in degrees (20..120)");
    CVar* const dist = &c.registerFloat("cam.dist", camera->distance(), "orbit distance (0.45..20)");
    CVar* const hud  = &c.registerBool("hud.show", *hudEnabled, "toggle the HUD panel");
    // P8 M-CAM b-segment + M-CAM4：相机模式 / 平滑 / 抖动 / 子相机参数（运行时调参）
    c.registerCommand("cam.mode", "set camera mode: orbit|free|chase|track",
        [camera](const std::vector<std::string>& args) {
            if (args.empty())
                return CommandResult{false, "usage: cam.mode <orbit|free|chase|track>"};
            const std::string& m = args[0];
            if (m == "orbit")      camera->setMode(nl::viewer::CameraMode::Orbit);
            else if (m == "free")  camera->setMode(nl::viewer::CameraMode::Free);
            else if (m == "chase") camera->setMode(nl::viewer::CameraMode::Chase);
            else if (m == "track") camera->setMode(nl::viewer::CameraMode::Track);
            else return CommandResult{false, "unknown mode: " + m};
            return CommandResult{true, std::string("camera mode -> ") + camera->modeName()};
        });
    c.registerBool("cam.smooth.on", camera->smoother.enabled,
                   "M-CAM4：位置/朝向二阶弹簧平滑（默认关，开时叠加在 chase/free 阻尼之上）")
        .setOnChanged([camera](const CVar& cv) { camera->smoother.enabled = cv.value().b; });
    c.registerFloat("cam.smooth.time", camera->smoother.smoothTime, "M-CAM4：平滑收敛时间常数（秒）")
        .setOnChanged([camera](const CVar& cv) { camera->smoother.smoothTime = cv.value().f; });
    c.registerCommand("cam.shake.add", "M-CAM4：注入 trauma [0..1]（确定性抖动，trauma² 模型）",
        [camera](const std::vector<std::string>& args) {
            const float v = args.empty() ? 1.0f
                                        : static_cast<float>(std::strtod(args[0].c_str(), nullptr));
            camera->trauma.addTrauma(v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v));
            return CommandResult{true, "trauma -> " + std::to_string(camera->trauma.trauma01())};
        });
    c.registerFloat("cam.shake.decay", camera->trauma.decay, "M-CAM4：trauma 每秒线性衰减")
        .setOnChanged([camera](const CVar& cv) { camera->trauma.decay = cv.value().f; });
    c.registerFloat("cam.shake.amp", camera->trauma.amplitude, "M-CAM4：trauma 最大偏移（弧度）")
        .setOnChanged([camera](const CVar& cv) { camera->trauma.amplitude = cv.value().f; });
    c.registerFloat("cam.shake.freq", camera->trauma.frequency, "M-CAM4：trauma 抖动频率（Hz 风格，确定性非 wall-clock）")
        .setOnChanged([camera](const CVar& cv) { camera->trauma.frequency = cv.value().f; });
    c.registerFloat("cam.chase.dist", camera->director.chase().distance(), "Chase 机位臂长（clamp 1..50）")
        .setOnChanged([camera](const CVar& cv) { camera->director.chase().setDistance(cv.value().f); });
    c.registerFloat("cam.chase.stiff", camera->director.chase().stiffness(), "Chase 位置阻尼系数（clamp 0.1..50）")
        .setOnChanged([camera](const CVar& cv) { camera->director.chase().setStiffness(cv.value().f); });
    c.registerFloat("cam.chase.height", camera->director.chase().heightOffset(), "Chase 机位抬升（clamp 0..10）")
        .setOnChanged([camera](const CVar& cv) { camera->director.chase().setHeightOffset(cv.value().f); });
    c.registerFloat("cam.chase.lead", camera->director.chase().leadTime(), "Chase look-ahead 前视时长（clamp 0..1）")
        .setOnChanged([camera](const CVar& cv) { camera->director.chase().setLeadTime(cv.value().f); });
    c.registerFloat("cam.free.speed", camera->director.free().speed(), "Free 相机移动速度（世界单位/秒，clamp 0..500）")
        .setOnChanged([camera](const CVar& cv) { camera->director.free().setSpeed(cv.value().f); });

    static bool g_syncing = false;   // 回写 cvar 时挡 onChanged 重入
    fov->setOnChanged([camera](const CVar& cv) {
        if (!g_syncing) camera->setFovYDegrees(static_cast<float>(cv.value().f));
    });
    dist->setOnChanged([camera](const CVar& cv) {
        if (!g_syncing) camera->setDistance(static_cast<float>(cv.value().f));
    });
    hud->setOnChanged([hudEnabled](const CVar& cv) { *hudEnabled = cv.value().b; });

    c.registerCommand("echo", "print args joined", [](const std::vector<std::string>& args) {
        std::string out;
        for (std::size_t k = 0; k < args.size(); ++k) { if (k) out += ' '; out += args[k]; }
        return CommandResult{true, out.empty() ? std::string("echo: (no args)") : "echo: " + out};
    });
    c.registerCommand("add", "sum float args", [](const std::vector<std::string>& args) {
        if (args.empty()) return CommandResult{false, "usage: add <float>..."};
        double sum = 0.0;
        for (const auto& a : args) {
            char* end = nullptr;
            const double v = std::strtod(a.c_str(), &end);
            if (end == a.c_str() || *end != '\0')
                return CommandResult{false, "add: not a number: " + a};
            sum += v;
        }
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%g", sum);
        return CommandResult{true, std::string("add: ") + buf};
    });

    // M-LOG2 拍板 ②：log.* 四命令——实现下沉在 nl::core::console::
    // registerLogCommands（core/console.cpp，viewer 与 log-tools 共用单一事实源）。
    nl::core::console::registerLogCommands(c);

    // M-E7：光照参数反射层（拍板「参数设置走 CVar + M-SC10 描述表，不另做一套」）。
    // 初值 = FrameParams 缺省光 ({0.45,0.80,0.50,0.28}) 的 az/el 换算；未被 set 过
    // 时不覆写 fp.lightDir（applyLightCvars 的 dirty 语义）→ 历史基线 bytes 零漂。
    c.registerFloat("light.sunAzimuth", 42.0,
                    "M-E7 sun azimuth (deg, toward-light dir in XZ, 0=+Z)");
    c.registerFloat("light.sunElevation", 49.9,
                    "M-E7 sun elevation (deg, toward-light dir Y)");
    c.registerFloat("light.ambient", 0.28,
                    "M-E7 ambient intensity (FrameParams.lightDir.w)");

    return [fov, dist, camera]() {
        g_syncing = true;
        fov->setFloat(camera->fovYDegrees());
        dist->setFloat(camera->distance());
        g_syncing = false;
    };
}

// M-GL1：game.* 控制台命令——双帧模型运行时控制（PLAN §3「运行时控制面」）。
//   game.pause [on|off]    无参=翻转；暂停=逻辑时钟停摆（bevy 语义，simTime 冻结，
//                          渲染帧照常——HUD 活、相机活，画面静止）。
//   game.timeScale <f>     无参=查询；[0,1024] 钳制（GameClock::setTimeScale 同口径）。
//   game.status            打印 simTime/ticks/paused/scale/alpha（截图日志证据行）。
//   game.tickgroups        打印逻辑帧组序（枚举序=执行序）+ 各组注册状态（M-GL5）。
// 命令（非 CVar）：--console-exec "game.pause" 字面即用，且 pause 无「赋值后回读」
// 的每帧同步需求（与 cam.fov 的 CVar 选型差异）。
void registerGameConsole(nl::core::GameClock* clock) {
    using namespace nl::core::console;
    Console& c = Console::get();
    c.registerCommand("game.pause", "toggle/set logic clock pause (on|off)",
                      [clock](const std::vector<std::string>& args) {
        bool target;
        if (args.empty()) {
            target = !clock->paused();
        } else if (args[0] == "on" || args[0] == "1") {
            target = true;
        } else if (args[0] == "off" || args[0] == "0") {
            target = false;
        } else {
            return CommandResult{false, "usage: game.pause [on|off]"};
        }
        clock->setPaused(target);
        // P8 M-GL2 拍板（2026-11-10 用户选 B，UE 流派）：game.pause 连音频播放
        // 一起冻——复用 M-S2 DebugController.setFrozen（与 audio.freeze 同一机制），
        // 恢复时同步解冻。「游戏暂停」= 世界 + 声音全冻结。
        nl::audio::AudioDebugController::get().setFrozen(target);
        return CommandResult{true, std::string("game.pause -> ") +
                             (target ? "on (logic clock frozen; render frames keep running)"
                                     : "off (logic clock running)")};
    });
    c.registerCommand("game.timeScale", "query/set logic time scale ([0,1024])",
                      [clock](const std::vector<std::string>& args) {
        if (args.empty()) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%g", clock->timeScale());
            return CommandResult{true, std::string("game.timeScale = ") + buf};
        }
        char* end = nullptr;
        const double v = std::strtod(args[0].c_str(), &end);
        if (end == args[0].c_str() || *end != '\0')
            return CommandResult{false, "game.timeScale: not a number: " + args[0]};
        clock->setTimeScale(v);   // 越界/NaN 钳制在 GameClock 内（selftest 锚定）
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%g", clock->timeScale());
        return CommandResult{true, std::string("game.timeScale -> ") + buf};
    });
    c.registerCommand("game.status", "print logic clock state (simTime/ticks/paused/scale/alpha)",
                      [clock](const std::vector<std::string>&) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "game: simTime=%.6fs ticks=%llu paused=%d scale=%g alpha=%.3f",
                      clock->simTime(),
                      static_cast<unsigned long long>(clock->tickCount()),
                      clock->paused() ? 1 : 0, clock->timeScale(), clock->alpha());
        return CommandResult{true, std::string(buf)};
    });
    // M-GL5：组序显式契约的运行时视图——order 列恒为枚举序（执行序），active 列
    // 只列本模式已注册组。--console-exec "game.tickgroups" 即验收锚（expectLog）。
    c.registerCommand("game.tickgroups", "print logic-frame tick group order and registration",
                      [clock](const std::vector<std::string>&) {
        const nl::core::TickScheduler& s = clock->scheduler();
        std::string order, active;
        for (int g = 0; g < static_cast<int>(nl::core::TickGroup::Count); ++g) {
            const auto grp = static_cast<nl::core::TickGroup>(g);
            if (g) order += " -> ";
            order += nl::core::tickGroupName(grp);
            order += s.has(grp) ? "(on)" : "(off)";
            if (s.has(grp)) {
                if (!active.empty()) active += " -> ";
                active += nl::core::tickGroupName(grp);
            }
        }
        return CommandResult{true, "game.tickgroups: order " + order + " | active " +
                             (active.empty() ? "(none)" : active)};
    });
}

// 可见用例：带贴图 Suzanne + 轨道相机 +（默认）ImGui HUD；HUD 控件能改剔除 /
// 清屏色 / 重置相机；F12/--screenshot 真回读 GPU 像素写 PNG；resize 不黑屏。
// M1.3：cluster=true 时走 cluster 场景（assets/meshlets/*.nmesh，每簇随机着色），
// 缺省着色 4=cluster；簇色烘在 CPU，两后端截图逐字节一致。
// M2.3：lod=true 时也走 cluster 场景（同一份顶点布局），但资产是分层文件
// <stem>.lodN.nmesh，--lod N 指定初始层、HUD 滑条切层；缺省着色 normal（几何不连续
// 在逐面法线色上最刺眼，是「相邻层无裂缝」验收最敏感的口径）。
// M3.2：dagTop=true 时同一 cluster 场景，但初始渲染链最粗层（DAG 顶层组产出的
// 父簇集合 = 正确粗模），--dag-group N 任选组下钻一层（挖掉其父簇、换回组内
// 子簇）验证父子衔接无洞——S5 组原子 cut 的离线预演。
// ---- M-E2：编辑器嵌入辅助（--editor-bridge 时启用，否则零开销零触碰）----
// 职责：连接编辑器 RpcHost(29110) + 上报 HWND（engine.announce）+ 每帧泵 update。
// attach 由编辑器主动 SetParent（EDITOR-PLAN §6 拍板），引擎侧无 attach handler。
// 连接失败 = 静默降级单机运行（编辑器是可选外挂，崩溃隔离：引擎照常自渲染）。

void propPanelSync(nl::renderer::PropPanel::State& st, std::uint32_t& builtGen,
                          bool scriptLoaded) {
    using nl::script::kPropKindBool;
    using nl::script::kPropKindFloat;
    using nl::script::kPropKindInt;
    using nl::script::kPropKindString;
    using nl::script::scriptProps;
    using nl::script::scriptPropsGen;

    auto& host = nl::script::ScriptHost::get();
    const auto& tbl = scriptProps();
    const std::uint32_t gen = scriptPropsGen();
    st.totalProps = static_cast<int>(tbl.size());
    st.channelAttached = host.hasProps();

    if (gen != builtGen) {   // 重建（首帧 gen 1.. vs builtGen 0；reload 换表同路径）
        builtGen = gen;
        st = nl::renderer::PropPanel::State{};
        st.gen = gen;
        st.totalProps = static_cast<int>(tbl.size());
        st.channelAttached = host.hasProps();
        for (int r = 0; r < static_cast<int>(tbl.size()) &&
                        r < nl::renderer::PropPanel::kMaxRows; ++r) {
            auto& row = st.rows[st.rowCount];
            row.kind = tbl[r].kind;
            std::memcpy(row.name, tbl[r].name, sizeof row.name - 1);
            row.name[sizeof row.name - 1] = '\0';
            row.min = tbl[r].min;
            row.max = tbl[r].max;
            if (tbl[r].kind == kPropKindString) {
                char buf[260] = {};
                if (host.hasProps() && host.propGet(r, buf, sizeof buf).ok) {
                    std::memcpy(row.s, buf + 4, sizeof row.s - 1);
                    row.s[sizeof row.s - 1] = '\0';
                }
            } else {
                std::uint8_t buf[8] = {};
                if (host.hasProps() && host.propGet(r, buf, sizeof buf).ok) {
                    float f;
                    int raw;
                    std::memcpy(&f, buf + 4, 4);
                    std::memcpy(&raw, buf + 4, 4);
                    if (tbl[r].kind == kPropKindFloat) row.f = f;
                    else if (tbl[r].kind == kPropKindInt) row.i = raw;
                    else row.b = raw != 0;
                }
            }
            ++st.rowCount;
        }
    }

    // dirty 行消费 → propSet → 清边沿（写失败 = 保留 dirty 下帧重试）。
    for (int r = 0; r < st.rowCount; ++r) {
        auto& row = st.rows[r];
        if (!row.dirty) continue;
        if (!host.hasProps()) break;
        bool ok = false;
        if (row.kind == kPropKindString) {
            char buf[260] = {};
            std::memcpy(buf + 4, row.s, sizeof row.s - 1);
            ok = host.propSet(r, buf, sizeof buf).ok;
        } else {
            std::uint8_t buf[8] = {};
            int raw = 0;
            if (row.kind == kPropKindFloat) {
                float f = row.f;
                std::memcpy(buf + 4, &f, 4);
            } else {
                raw = row.kind == kPropKindInt ? row.i : (row.b ? 1 : 0);
                std::memcpy(buf + 4, &raw, 4);
            }
            ok = host.propSet(r, buf, sizeof buf).ok;
        }
        if (ok) row.dirty = false;
    }

    st.active = scriptLoaded && st.totalProps > 0;
    if (st.totalProps == 0)
        std::snprintf(st.status, sizeof st.status,
                      "no [Prop] fields pushed (call PropsPush.PushStatic in Entry)");
    else if (!host.hasProps())
        std::snprintf(st.status, sizeof st.status,
                      "script lacks PropGet/PropSet contract (panel read-only empty)");
    else
        st.status[0] = '\0';
}

} // namespace nl::renderer::detail
