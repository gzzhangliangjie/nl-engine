// ---- M-E2：编辑器嵌入（可选启动）。windows.h 必须在最前——glfw3.h 若先定义
// APIENTRY，windows.h 再定义会 C4005（glfw 官方口径：windows.h 先含）。
#define NOMINMAX           // min/max 宏会撕碎本文件既有 std::max 调用（2469 等处）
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

// ---- M-E2：编辑器嵌入（可选启动）。bridge 头不含 winsock/windows，无包含序风险。
#include "rpc_bridge.hpp"
#include "embed_window.hpp"
#include "viewer_internal.hpp"  // M-RF1：共享声明

namespace nl::renderer::detail {  // M-RF1：与各 TU 同 ns

// M-WEA3（Q-W3-2=B1）：帧间天气差 reject 的上帧快照（主循环单线程写读）。


// NET M-NET2：进程级 ENet 生命周期（netInit/netShutdown 一比一，runNormal 作用域
// RAII——多 return 路径不漏配对；非 net 模式 active=false 零开销）。
struct NetGuard {
    bool active = false;
    ~NetGuard() { if (active) nl::net::netShutdown(); }
};


// ---- M-SP1：--sprite-demo（世界空间 2D 精灵，缺省关 = 零扰动）----
// 消费面：多图集注册（id1 敌人+地形 / id2 道具）+ 逐桶 draw（3 图集 x 多层
// 强制切桶）+ flipbook 式帧选择 + 预乘 alpha 半透明 tint。数据全部帧号纯
// 函数：图集像素 static 生成一次，sprite 阵列每帧由 frame 重建 —— 截图
// 路径下同一帧号双后端逐字节可复现（PNG 基线前提）。




// ---- M-TR2：RenderDoc 进程内抓帧（单头 + 零链接，默认关） ----
// renderdoc.dll 在「用 RenderDoc 启动 viewer」时自行注入；这里只被动拾取它的 in-app
// API，不主动链接任何图形 SDK。未注入时 GetModuleHandle 返回空、LoadLibrary 也失败
// → 全程 no-op，行为零差异（与 Tracy 开关正交）。
RENDERDOC_API_1_6_0* g_rdocApi = nullptr;

void initRenderDocCapture() {
    HMODULE h = GetModuleHandleA("renderdoc.dll");
    if (!h) h = LoadLibraryW(L"renderdoc.dll");   // 用户把 dll 放 exe 旁的次选路径
    if (!h) return;
    auto getApi = reinterpret_cast<pRENDERDOC_GetAPI>(
        GetProcAddress(h, "RENDERDOC_GetAPI"));
    if (!getApi) return;
    getApi(eRENDERDOC_API_Version_1_6_0, reinterpret_cast<void**>(&g_rdocApi));
}

// 在帧循环里每帧调用一次；到达指定帧时 TriggerCapture（抓该帧 present 后的状态）。
void maybeTriggerRenderDocCapture(std::uint64_t frameOneBased, int wantFrame) {
    static bool fired = false;
    if (!g_rdocApi || fired || wantFrame <= 0) return;
    if (frameOneBased == static_cast<std::uint64_t>(wantFrame)) {
        g_rdocApi->TriggerCapture();
        fired = true;
        nl::core::log::infoCh("viewer", "RenderDoc capture triggered at frame ", frameOneBased);
    }
}


// 无窗口、无 GPU 的机械验收用例：CI 里 ctest 直接跑
// M-FT0 前向声明（定义在 applySunOverride 之后的文件中段；runSelfTest 先用）。

bool prepareScreenshotDirs(const std::string& path, std::string& outError) {
    std::error_code ec;
    const auto parent = std::filesystem::absolute(path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    if (ec) { outError = "cannot create screenshot dir: " + ec.message(); return false; }
    return true;
}

// M-C2：真引擎参数注册表——运行中 `cam.fov 60` / `cam.dist 3` 立即生效（onChanged 回调
// 打进相机），`hud.show` 开关 HUD 面板；内建 help / cvar.list / cvar.set 由
// Console::installBuiltins 承担。echo/add 保留（日志与算术演示）。
// 返回「相机实际值 -> cvar 静默回写」的每帧同步函数：滚轮 zoom / reset 后 cam.dist
// 不至于显示陈旧值；g_syncing 挡住回写触发的 onChanged 重入（不再打相机 setter）。
// CVar* 指向 Console 注册表 map 节点，生命周期与单例同寿，lambda 捕获安全。
// ---- M-D3 (Q-D3-2 A / GAME-DEV-ORDER 第 3 步 "console 实调") ----

// Q-D3-4 "folded hook": projection source resolution lives in ONE place.
// M-D3 ships exactly one active source (OrbitCamera). Camera b-segment only
// replaces the Chase return below AFTER M-D3 closes -- no camera glue, no Chase
// baselines, no five-anchor camera acceptance in this milestone.
// M-D3 ships exactly one active source (OrbitCamera). Camera b-segment only
// replaces the Chase return below AFTER M-D3 closes -- no camera glue, no Chase
// baselines, no five-anchor camera acceptance in this milestone.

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

// Mat4 -> TRS 分解（列主序：三列长度 = scale、归一化列 = 旋转、m[12..14] = pos）。
// 四元数用 Shepperd 法（quatToMat4 的逆变换，trace 判主元分支，数值稳定）；
// 退化保护：任一 scale 列近零时不除（旋转按单位阵，组件层不允许奇异但防御）。
int runMode(nl::core::ViewMode mode, const Options& o) {
    switch (mode) {
    case nl::core::ViewMode::Normal:
        return runNormal(o);
    case nl::core::ViewMode::Cluster:   // M1.3
        return runNormal(o, /*cluster=*/true);
    case nl::core::ViewMode::Lod:       // M2.3：同一个 cluster 场景，资产换成分层 .nmesh
        return runNormal(o, /*cluster=*/true, /*lodMode=*/true);
    case nl::core::ViewMode::DagTop:    // M3.2：DAG 顶层 + 任选组下钻一层
        return runNormal(o, /*cluster=*/true, /*lodMode=*/false, /*dagTop=*/true);
    case nl::core::ViewMode::Cull:       // M4.0：vertex pulling 渲染（单 drawIndexedIndirect，全簇全画）
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false, /*cullMode=*/true);
    case nl::core::ViewMode::Dag:        // M5.1：GPU DAG 遍历选层（compute 显式栈）
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/true, /*dagMode=*/true);
    case nl::core::ViewMode::Skin:       // M-A5：CPU 蒙皮展示（rigged GLB 逐帧 LBS）
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/false, /*dagMode=*/false, /*skinMode=*/true);
    case nl::core::ViewMode::Hiz:        // M6.0：Hi-Z 深度预通道 + min 金字塔
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/true, /*dagMode=*/true, /*skinMode=*/false,
                         /*hizMode=*/true);
    case nl::core::ViewMode::Scene:      // M-E1b.0：ECS 场景（--scene 文件 → N 物体 M 灯）
        return runScene(o);
    case nl::core::ViewMode::Visbuf:     // M7.0：u64 vis buffer 打包 + 簇/三角可视化
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/false, /*dagMode=*/false, /*skinMode=*/false,
                         /*hizMode=*/false, /*visbufMode=*/true);
    case nl::core::ViewMode::Pulling:    // M7.1：vis buffer 材质反解（pulling）
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/false, /*dagMode=*/false, /*skinMode=*/false,
                         /*hizMode=*/false, /*visbufMode=*/true, /*pullingMode=*/true);
    case nl::core::ViewMode::InputHud:   // P8 M-I2：输入调试面板（normal 场景打底 + 注入面板）
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/false, /*dagMode=*/false, /*skinMode=*/false,
                         /*hizMode=*/false, /*visbufMode=*/false, /*pullingMode=*/false,
                         /*inputHudMode=*/true);
    case nl::core::ViewMode::Rt:         // M8.2：Ray Query 调试射线闭环（.nmesh 资产链拿 BLAS/TLAS）
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/false, /*dagMode=*/false, /*skinMode=*/false,
                         /*hizMode=*/false, /*visbufMode=*/false, /*pullingMode=*/false,
                         /*inputHudMode=*/false, /*rtMode=*/true);
    case nl::core::ViewMode::Shadow: // M9.0：compute 直光对照（Q4 方案 A，无阴影射线）
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/false, /*dagMode=*/false, /*skinMode=*/false,
                         /*hizMode=*/false, /*visbufMode=*/false, /*pullingMode=*/false,
                         /*inputHudMode=*/false, /*rtMode=*/false, /*shadowMode=*/true);
    case nl::core::ViewMode::Reference: // M9.2：离线参考模式（渐进式多帧累积直光真值图）
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/false, /*dagMode=*/false, /*skinMode=*/false,
                         /*hizMode=*/false, /*visbufMode=*/false, /*pullingMode=*/false,
                         /*inputHudMode=*/false, /*rtMode=*/false, /*shadowMode=*/false,
                         /*referenceMode=*/true);
    case nl::core::ViewMode::ProbePlace: // M10.0：屏幕探针 cascade 布点 + 点可视化
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/false, /*dagMode=*/false, /*skinMode=*/false,
                         /*hizMode=*/false, /*visbufMode=*/true, /*pullingMode=*/true,
                         /*inputHudMode=*/false, /*rtMode=*/false, /*shadowMode=*/false,
                         /*referenceMode=*/false, /*probeMode=*/true);
    case nl::core::ViewMode::ProbeViz:   // M10.1：探针辐照度可视化（追踪 + 点色采样）
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/false, /*dagMode=*/false, /*skinMode=*/false,
                         /*hizMode=*/false, /*visbufMode=*/true, /*pullingMode=*/true,
                         /*inputHudMode=*/false, /*rtMode=*/false, /*shadowMode=*/false,
                         /*referenceMode=*/false, /*probeMode=*/true);
    case nl::core::ViewMode::Probe:      // M10.3：probe 完整链路一等模式（恒 gather 态）
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/false, /*dagMode=*/false, /*skinMode=*/false,
                         /*hizMode=*/false, /*visbufMode=*/true, /*pullingMode=*/true,
                         /*inputHudMode=*/false, /*rtMode=*/false, /*shadowMode=*/false,
                         /*referenceMode=*/false, /*probeMode=*/true);
    case nl::core::ViewMode::ReferenceGI: // M10.3：--mode reference-gi（Q14-1 GI 参考图）
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/false, /*dagMode=*/false, /*skinMode=*/false,
                         /*hizMode=*/false, /*visbufMode=*/false, /*pullingMode=*/false,
                         /*inputHudMode=*/false, /*rtMode=*/false, /*shadowMode=*/false,
                         /*referenceMode=*/true);
    case nl::core::ViewMode::CacheViz:   // S11 M11.0：世界缓存占用伪彩（probe 链基建复用）
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/false, /*dagMode=*/false, /*skinMode=*/false,
                         /*hizMode=*/false, /*visbufMode=*/true, /*pullingMode=*/true,
                         /*inputHudMode=*/false, /*rtMode=*/false, /*shadowMode=*/false,
                         /*referenceMode=*/false, /*probeMode=*/true);
    case nl::core::ViewMode::Filter:    // S12 M12.0：GI 分量独立时域累积（probe 链复用）
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/false, /*dagMode=*/false, /*skinMode=*/false,
                         /*hizMode=*/false, /*visbufMode=*/true, /*pullingMode=*/true,
                         /*inputHudMode=*/false, /*rtMode=*/false, /*shadowMode=*/false,
                         /*referenceMode=*/false, /*probeMode=*/true);
    case nl::core::ViewMode::Restir:    // M14B1（S14-B）：ReSTIR GI 两 pass（probe 链复用）
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/false, /*dagMode=*/false, /*skinMode=*/false,
                         /*hizMode=*/false, /*visbufMode=*/true, /*pullingMode=*/true,
                         /*inputHudMode=*/false, /*rtMode=*/false, /*shadowMode=*/false,
                         /*referenceMode=*/false, /*probeMode=*/true, /*restirMode=*/true);
    case nl::core::ViewMode::ProbeAdaptive:  // M14C1（S14-C）：探针自适应加密（probe 链复用）
        return runNormal(o, /*cluster=*/false, /*lodMode=*/false, /*dagTop=*/false,
                         /*cullMode=*/false, /*dagMode=*/false, /*skinMode=*/false,
                         /*hizMode=*/false, /*visbufMode=*/true, /*pullingMode=*/true,
                         /*inputHudMode=*/false, /*rtMode=*/false, /*shadowMode=*/false,
                         /*referenceMode=*/false, /*probeMode=*/true,
                         /*restirMode=*/false, /*probeAdaptiveMode=*/true);
    default: {
        const char* name = nl::core::modeName(mode);
        nl::core::log::errorCh("viewer", "mode has no implementation yet: ", name ? name : "<unknown>");
        return 1;
    }
    }
}

void printUsage() {
    const auto& st0 = nl::renderer::status();
    const std::string stageStr0(st0.stage);
    const std::string stagePrefix0 = stageStr0.substr(0, stageStr0.find(' '));
    std::cout << "nl-engine viewer (" << stagePrefix0 << ")  backend=" << st0.backend << '\n'
              << "  viewer.exe                         textured Suzanne + ImGui HUD; drag=orbit, wheel=zoom\n"
              << "                                     C=culling, V=wireframe, N=shading, R=reset, SPACE=clear, F12=PNG, ESC=quit\n"
              << "  viewer.exe --selftest              headless checks\n"
              << "  viewer.exe --hot-reload            M-EFF1: asset hot-reload watching (shader bytecode +\n"
              << "                                     scene json; default off = zero watching)\n"
              << "  viewer.exe --editor-bridge         connect external editor at 127.0.0.1:29110;\n"
              << "                                     window gets embedded via SetParent (M-E2);\n"
              << "                                     no editor running -> standalone (graceful)\n"
              << "  viewer.exe --editor-endpoint <ep>  M-E6: tcp://127.0.0.1:29110 (default) or pipe://name\n"
              << "  viewer.exe --view-id <id>          M-E6: viewport key for multi-view editors (default main)\n"
              << "  viewer.exe --screenshot <path>     render N frames, read back GPU pixels to PNG\n"
              << "  viewer.exe --frames N              frames before screenshot (default 8); explicit --frames exits after N frames even without --screenshot\n"
              << "  viewer.exe --capture-frame N       M-TR2: launched under RenderDoc, capture frame N to .rdc\n"
              << "  viewer.exe --color 0..3            initial clear color (default 0)\n"
              << "  viewer.exe --size WxH              window size (default 1280x720; screenshot 640x360)\n"
              << "  viewer.exe --resize WxH            mid-run resize regression; saves <path>.before.png too\n"
              << "  viewer.exe --cull back|none        back-face culling (default back; none shows inner wall)\n"
              << "  viewer.exe --frustum on|off        GPU frustum culling in cull mode (default on;\n"
              << "                                     off = identity visible list, M4.0 behavior)\n"
              << "  viewer.exe --hiz on|off            Hi-Z occlusion culling in hiz mode (default on;\n"
              << "                                     off = frustum/error traversal only, M6.2 toggle)\n"
              << "  viewer.exe --mode filter            S12 M12.0: GI-only temporal accumulation\n"
              << "  viewer.exe --temporal-alpha <f>     current-frame GI weight floor (0.01..1, default 0.10)\n"
              << "  viewer.exe --temporal-history-max <n>  accumulated frame cap (1..256, default 32)\n"
              << "  viewer.exe --temporal-off           disable temporal layer (single-frame GI)\n"
              << "  viewer.exe --spatial                S12 M12.1: enable 5x5 joint bilateral spatial layer\n"
              << "  viewer.exe --filter-reject          S12 M12.2: enable history rejection layer (B1, no prev GBuffer)\n"
              << "  viewer.exe --reject-threshold <f>   reject depth/plane threshold (default 0.01)\n"
              << "  viewer.exe --filter-sync            GIV2b: merge spatial output back into history (default off)\n"
              << "  viewer.exe --filter-lumdelta <f>    GIV2b: luminance-delta adaptive history sigma (0=off)\n"
              << "  viewer.exe --gi                     GIV2b P2: city GI chain in scene mode (default off)\n"
              << "  viewer.exe --city-filter            GIV2b P2: S12 filter chain on city GI (needs --gi)\n"
              << "  viewer.exe --filter-gi-dump         S12 acceptance: dump accumulated GI component\n"
              << "  viewer.exe --pass-timing           PERF M-PERF1: per-pass GPU timing HUD rows\n"
              << "                                     + first-resolve log anchors (default off)\n"
              << "  viewer.exe --vis-viz cluster|triangle\n"
              << "                                     visbuf mode: decode vis buffer by clusterId\n"
              << "                                     or by global triangle id (default cluster)\n"
              << "  viewer.exe --shading <name>        textured | normal | uv | tri-id | pbr | toon (default textured;\n"
              << "                                     N key cycles 0..3; pbr = Cook-Torrance direct light)\n"
              << "  viewer.exe --outline <w>           toon outline shell width in world units ([0,1]; 0 = off;\n"
              << "                                     constant world width — shrinks with distance)\n"
              << "  viewer.exe --outline-clip <w>      toon outline with constant on-screen width (clip-space;\n"
              << "                                     NDC offset = w regardless of distance; overrides --outline)\n"
              << "  viewer.exe --toon-soft <e>         toon ramp soft transition half-width ([0,0.5);\n"
              << "                                     0 = hard 3-step bands, default)\n"
              << "  viewer.exe --toon-ramp <file>      M-ASG0: raw NxRGBA8 ramp LUT (N<=4096), replaces the\n"
              << "                                     hard-coded 3-step bands (LUT wins over --toon-soft)\n"
              << "  viewer.exe --toon-tint r,g,b[,s]   M-ASG0: shadow-band tint (each in [0,1], s=strength,\n"
              << "                                     default white/0 = identity)\n"
              << "  viewer.exe --outline-color r,g,b   M-ASG0: outline shell color (default 0.05,0.05,0.05)\n"
              << "  viewer.exe --shadow-hw             M-ASG0: hardware comparison PCF for psScene shadows\n"
              << "                                     (DX12; Vulkan falls back to the manual 3x3 path)\n"
              << "  viewer.exe --obj-attrs <json>      M-ASG1: per-instance shading/light-group attrs\n"
              << "                                     ({\"instances\":[{\"index\":N,\"mode\":M,\"group\":G}...]})\n"
              << "  viewer.exe --prim-mode <i>:<m>     M-ASG1: per-prim shading mode override (repeatable,\n"
              << "                                     i = prim batch index, m in [0,6]; 0 = follow global)\n"
              << "  viewer.exe --tod <hour>            M-ASG1: time-of-day lighting ([0,24); drives sun dir/\n"
              << "                                     color/intensity/ambient/fog/sky from curve)\n"
              << "  viewer.exe --tod-curve <json>      M-ASG1: TOD curve file (default = built-in day cycle)\n"
              << "  viewer.exe --scene-nanite <spec>   M-ASG2: scene-mode nanite pulling chains\n"
              << "                                     (spec = \"nmesh1,glb1;nmesh2,glb2;...\",\n"
              << "                                      material slots sum <= 8; empty = forward ECS)\n"
              << "  viewer.exe --gtao                  M-ASG2: GTAO on the nanite deferred chain\n"
              << "                                     (half-res horizon AO; requires --scene-nanite)\n"
              << "  viewer.exe --gtao-radius <m>       M-ASG2: AO world radius in meters (default 2.0;\n"
              << "                                      aerial views need 30~100)\n"
              << "  viewer.exe --froxel-density <v>    M-GIV0: froxel volumetric fog extinction (1/m;\n"
              << "                                      >0 enables the chain, default 0 = off)\n"
              << "  viewer.exe --froxel-height <m>     M-GIV0: fog height falloff scale (default 60)\n"
              << "  viewer.exe --froxel-far <m>        M-GIV0: froxel far plane (default 150; > 4)\n"
              << "  viewer.exe --froxel-phase <g>      M-GIV0: Henyey-Greenstein phase g (default 0.3;\n"
              << "                                      0 = isotropic)\n"
              << "  viewer.exe --froxel-shadow <0|1>   M-GIV1: key-light shadowed injection via classic\n"
              << "                                      shadow map (default 0 = uniform field)\n"
              << "  viewer.exe --wc-giv2a <0|1>        M-GIV2a: world-cache upgrade (query jitter,\n"
              << "                                      cell-crossing gate, adaptive blend, active\n"
              << "                                      list; default 0 = legacy path)\n"
              << "  viewer.exe --pbr-naive             pbr debug A/B: skip sRGB->linear (naive UNORM read,\n"
              << "                                     acceptance comparison evidence)\n"
              << "  viewer.exe --wireframe             raster wireframe fill mode (V key toggles)\n"
              << "  viewer.exe --yaw D --pitch D       fixed orbit angles in degrees (screenshot reproducibility)\n"
              << "  viewer.exe --pivot x,z             M-NG1: orbit pivot in model-local XZ (default 0,0;\n"
              << "                                     aim the camera at a built-up area of large models)\n"
              << "  viewer.exe --model <name>          load assets/<name>: .glb for normal/skin mode,\n"
              << "                                     .nmesh for cluster/lod/visbuf/pulling mode (default per mode)\n"
              << "  viewer.exe --scene <file>          M-E1b.0: load an ECS scene JSON (World::serialise\n"
              << "                                     format); forces --mode scene. Objects/lights come\n"
              << "                                     from Model/Transform/Light components.\n"
              << "  viewer.exe --preview               M-E7: preview stage (sugar flag = --mode scene\n"
              << "                                     + assets/scenes/preview.scene.json; model params\n"
              << "                                     via scene.* RPC, lighting via light.* cvars)\n"
              << "  viewer.exe --preview-model <n.glb> M-E7: override the preview-model entity's mesh\n"
              << "                                     (.glb whitelist; must exist in that scene JSON)\n"
              << "  viewer.exe --lod N                 lod mode: start at layer N (default 0); the\n"
              << "                                     HUD slider switches layers at runtime\n"
              << "  viewer.exe --dag-group N           dag-top mode: drill into group N of the\n"
              << "                                     second-coarsest layer (-1 = top only, default);\n"
              << "                                     the HUD slider switches groups at runtime\n"
              << "  viewer.exe --hud / --no-hud        force ImGui HUD on/off (window default on,\n"
              << "                                     --screenshot default off to keep M0.1~M0.4 baselines)\n"
              << "  viewer.exe --editor <file.mg>      material graph editor window (T1); forces HUD on,\n"
              << "                                     scene background = current --mode (default normal)\n"
              << "  viewer.exe --nav-panel             M-N2 NavMesh tuning/five-stage debug panel;\n"
              << "                                     bakes from current --model (.glb), cvars nav.*\n"
              << "  viewer.exe --nav-model <name>      M-N3: separate panel bake input from --model;\n"
              << "                                     nav.tiled 1 -> tiled bake + dynamic obstacles\n"
              << "  viewer.exe --nav-crowd             M-N6: E1 ECS NavAgent + Crowd fixed-step agents\n"
              << "                                     on the NavMesh debug canvas (standalone mode)\n"
              << "  viewer.exe --nav-crowd-agents N    M-N6: agent count 1..8 (default 4)\n"
              << "  viewer.exe --nav-crowd-steps N     M-N6: fixed steps per rendered frame 1..600\n"
              << "  viewer.exe --traffic-city DIR      M-T3: city traffic (DIR has city.scene.engine\n"
              << "                                     + roadnet.json); implies --tick serial\n"
              << "  viewer.exe --traffic-steps N       M-T3: logic ticks per rendered frame 0..600\n"
              << "  viewer.exe --traffic-seed N        M-T3: fnv1a64 route seed (default 12345)\n"
              << "  viewer.exe --console on|off        M-C1 dev console (backtick ` toggles at runtime;\n"
              << "                                     ESC closes; needs --hud)\n"
              << "  viewer.exe --console-exec <line>   execute console command(s) at startup\n"
              << "  viewer.exe --physics-scenario 2 --physics-debug [--drive-demo]\n"
              << "                                     M-D3 drive training ground; --drive-demo =\n"
              << "                                     deterministic frame-indexed input script\n"
              << "  viewer.exe --drive-hud             M-D3 separate drive debug window (default off)\n"
              << "  viewer.exe --net-server <port>     M-NET2 authoritative server mode (scenario 2)\n"
              << "  viewer.exe --net-client <h:p>[,nm] M-NET2 client mode: upload input, render remote\n"
              << "                                     vehicles from interpolated snapshots\n"
              << "  viewer.exe --interp-delay <ticks>  M-NET3 client snapshot look-back depth in ticks\n"
              << "                                     (default 2.0, range 1.0..8.0)\n"
              << "  viewer.exe --free-demo             M-CAM5 deterministic free-camera flight script\n"
              << "                                     (use with --camera free; --fixed-dt recommended)\n"
              << "  viewer.exe --profiling-hud         M-TR0 separate perf stats window (default off)\n"
              << "                                     CVars: vehicle.throttleScale / steerScale / debug\n"
              << "  viewer.exe --fixed-dt <ms>         M-GL1: pin per-frame delta fed to the game clock\n"
              << "  viewer.exe --interp                M-GL3: render-frame interpolation (alpha = accumulator/step)\n"
              << "  viewer.exe --script <projectDir>   M-GL4: load script host (scene mode); host-level\n"
              << "                                     OnTick driven by logic frame (--script-type/-bootstrap)\n"
              << "  viewer.exe --prop-panel            M-SC10: script property panel (default off; needs\n"
              << "                                     --script; edits [Prop] static fields live)\n"
              << "  console: game.pause|game.timeScale|game.status (M-GL1/GL2 dual-frame)\n"
              << "  console: game.script (M-GL4: script host status)\n"
              << "  console: audio.play <wav> <entity> (M-S3: spatial source bound to entity)\n"
              << "                                     (deterministic pause/timescale screenshot runs)\n"
              << "  viewer.exe --console-type <text>   prefill console input line (tab-complete demo)\n"
              << "  viewer.exe --physics-debug         M-P3 overlay: Jolt collision-shape wireframe\n"
              << "                                     (floor + falling box/sphere/capsule);\n"
              << "                                     forces --mode normal for depth reference\n"
              << "  viewer.exe --physics-scenario N    M-P3 scene select (default 0)\n"
              << "  viewer.exe --physics-seed N        M-P3 seed (recorded; no RNG yet)\n"
              << "  viewer.exe --particles             M-PT0 overlay: instanced billboard fountain\n"
              << "  viewer.exe --nfx <file.nfx>        M-PT1: load .nfx v1 (implies --particles)\n"
              << "                                     (fixed-step CPU sim, HUD alive count)\n"
              << "  viewer.exe --mode <name>           run mode; available: ";
    for (int i = 0; i < nl::core::modeCount(); ++i) {
        if (i) std::cout << ", ";
        std::cout << nl::core::modeNameAt(i);
    }
    std::cout << '\n'
              << "  viewer.exe --no-debug              disable current backend debug layer\n"
              << "  viewer.exe --help                  this text\n"
              << "  backend at configure time: -DNL_GRAPHICS_BACKEND=DX12|VULKAN\n";
}


} // namespace nl::renderer::detail
int main(int argc, char** argv) {
    using namespace nl::renderer::detail;   // M-RF1
    nl::crash::install();   // M-CRASH0：进程级崩溃捕获（第一行，幂等）
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--crash-test") == 0) nl::crash::trigger_test_crash();
    }
    Options o = parseArgs(argc, argv);
    // M-PTR0：路径追踪模式播报（sink 已就绪；锚给机器断言用）。
    if (o.pathtraceSpp > 0)
        nl::core::log::infoCh("viewer", "--pathtrace: total spp=", o.pathtraceSpp,
                            " (frames=", o.frames, " x 64 spp/frame, mode=reference)");
    initRenderDocCapture();   // M-TR2：拾取 RenderDoc in-app API（无 RenderDoc 时 no-op）
    if (o.selftest) return runSelfTest();
    if (o.help) { printUsage(); return 0; }
    // M-E7：--preview 生效逻辑（parseViewMode 前）。糖旗标 = mode scene + 内建
    // 预览场景 JSON；用户显式给的 --mode/--scene 优先（只补缺省，不覆盖）。
    if (o.preview) {
        if (o.modeText == "normal") o.modeText = "scene";
        if (o.scenePath.empty())
            o.scenePath = "assets/scenes/preview.scene.json";
        // 起手取景钉模型近景：scene 模式自动取景吃 scene 联合球（含 ParkingLot
        // 大 bbox → dist 数百），预览观感烂。缺省 dist=6（用户显式 --dist 优先）。
        if (!o.distSet) { o.distance = 6.0f; o.distSet = true; }
        nl::core::log::infoCh("viewer", std::string("preview scene: ") + o.scenePath
                            + (o.previewModel.empty()
                                   ? std::string()
                                   : std::string(" (model override: ") + o.previewModel + ")"));
    }
    if (!nl::core::parseViewMode(o.modeText.c_str(), o.mode)) {
        std::cerr << "unknown --mode '" << o.modeText << "'. available: ";
        for (int i = 0; i < nl::core::modeCount(); ++i) {
            if (i) std::cerr << ", ";
            std::cerr << nl::core::modeNameAt(i);
        }
        std::cerr << '\n';
        return 1;
    }
    // M1.3：cluster 模式的缺省资产是 assets/meshlets/Suzanne.nmesh（用户没给 --model 时）
    // M2.3：lod 模式同样缺省 Suzanne（分层文件 Suzanne.lodN.nmesh 随之探测）。
    // M3.2：dag-top 同缺省（顶层渲染 + 下钻都用同一套分层资产）。
// M4.0：cull=true 走 vertex pulling 场景（assets/meshlets/*.nmesh，单 drawIndexedIndirect
// 全簇全画，M4.1 才接 GPU 剔除），缺省着色 4=cluster；簇色由 shader 端 pcg(簇号) 算出，
// 与 cluster 模式 CPU 端 clusterColor() 同式，逐像素一致。
    if ((o.mode == nl::core::ViewMode::Cluster || o.mode == nl::core::ViewMode::Lod ||
         o.mode == nl::core::ViewMode::DagTop || o.mode == nl::core::ViewMode::Cull ||
         o.mode == nl::core::ViewMode::Dag || o.mode == nl::core::ViewMode::Hiz ||
         o.mode == nl::core::ViewMode::Visbuf || o.mode == nl::core::ViewMode::Pulling ||
         o.mode == nl::core::ViewMode::Rt || o.mode == nl::core::ViewMode::Shadow ||
         o.mode == nl::core::ViewMode::Reference || o.mode == nl::core::ViewMode::ProbePlace)
        && !o.modelSet) {
        o.modelFile = "Suzanne.nmesh";
    }
    // M10.1：probe-viz 缺省带 fallback 段的资产——探针追踪打 TLAS（M8 粗代理
    // 需 v3 lod0 'NFLB'），Suzanne.nmesh 无 fallback = TLAS 不就绪 trace 降级。
    if (o.mode == nl::core::ViewMode::ProbeViz && !o.modelSet) {
        o.modelFile = "Suzanne-materials.nmesh";
    }
    // S11 M11.0：cache-viz 同口径（probe 链基建，TLAS 不就绪也只影响 trace 段）。
    if (o.mode == nl::core::ViewMode::CacheViz && !o.modelSet) {
        o.modelFile = "Suzanne-materials.nmesh";
    }
    // S12 M12.0：filter 复用 probe 链（TLAS 需 NFLB fallback），同 probe-viz 口径。
    if (o.mode == nl::core::ViewMode::Filter && !o.modelSet) {
        o.modelFile = "Suzanne-materials.nmesh";
    }
    // M14B1：restir 复用 probe 链（TLAS 需 NFLB fallback），同 filter 口径。
    if (o.mode == nl::core::ViewMode::Restir && !o.modelSet) {
        o.modelFile = "Suzanne-materials.nmesh";
    }
    // M14C1：probe-adaptive 复用 probe 链（同 probe/filter/restir 口径）。
    if (o.mode == nl::core::ViewMode::ProbeAdaptive && !o.modelSet) {
        o.modelFile = "Suzanne-materials.nmesh";
    }
    // M-A5：skin 模式缺省 rigged 资产（Khronos 经典行走用例）。
    if (o.mode == nl::core::ViewMode::Skin && !o.modelSet) {
        o.modelFile = "rigged/CesiumMan.glb";
    }
    // M-A5：skin 模式缺省距离拉近（4.2 是 Suzanne 口径；1.4m 人形在 4.2 外太小）。
    if (o.mode == nl::core::ViewMode::Skin && !o.distSet) {
        o.distance = 2.6f;
    }
    // M-P3：物理调试叠加层（验证脚手架 = 静态盒线框）。强制 normal 背景场景，
    // 由 Suzanne 提供深度参照以验证叠加层的深度遮挡纪律。
    if (o.physicsDebug) o.mode = nl::core::ViewMode::Normal;
    // M-E1b.0：给了 --scene 就强制 mode=Scene（--mode 同给以 Scene 为准）。
    if (!o.scenePath.empty() && !o.physicsDebug) {
        o.mode = nl::core::ViewMode::Scene;
    }
    return runMode(o.mode, o);
}
