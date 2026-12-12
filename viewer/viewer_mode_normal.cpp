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
#include "nl/net/Net.hpp"      // NetGuard（netShutdown）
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
// M-WEA3（Q-W3-2=B1）：帧间天气差 reject 的上帧快照（主循环单线程写读）。
static bool  wPrevValid_ = false;
static float wPrevZenith_[3]  = {0.f, 0.f, 0.f};
static float wPrevHorizon_[3] = {0.f, 0.f, 0.f};
static float wPrevSunInt_ = 0.f;
static float wPrevFogD_   = 0.f;
static float wPrevWet_    = 0.f;


namespace nl::renderer::detail {  // M-RF1: same ns as hpp declarations



struct NetGuard {
    bool active = false;
    ~NetGuard() { if (active) nl::net::netShutdown(); }
};

int runNormal(const Options& o, bool cluster, bool lodMode,
              bool dagTop, bool cullMode, bool dagMode,
              bool skinMode, bool hizMode,
              bool visbufMode, bool pullingMode,
              bool inputHudMode, bool rtMode,
              bool shadowMode, bool referenceMode,
              bool probeMode, bool restirMode,
              bool probeAdaptiveMode) {
    NL_PROFILE_THREAD("Main");   // M-TR0：主线程命名
    nl::core::log::resetCounters();
    // P8 M-I2：input-hud 调试面板模式（唯一触碰渲染处，只加不改）。
    const bool inputHud = inputHudMode;

    // ---- NET M-NET2：网络模式前置校验（用法错误 = exit 2，不静默降级）----
    const bool netServerMode = o.netServer;
    const bool netClientMode = o.netClient;
    std::string netHost;
    int netPort = 0;
    std::string netName;
    if (netServerMode && netClientMode) {
        nl::core::log::errorCh("viewer", "--net-server and --net-client are mutually exclusive");
        return 2;
    }
    if (netServerMode && (o.netPort <= 0 || o.netPort > 65535)) {
        nl::core::log::errorCh("viewer", "--net-server: port must be 1..65535, got ", o.netPort);
        return 2;
    }
    if (netClientMode) {
        // "<host>:<port>[,<name>]"（name 预留 M-NET3，现仅记录）
        std::string addr = o.netAddress;
        const std::size_t comma = addr.find(',');
        if (comma != std::string::npos) {
            netName = addr.substr(comma + 1);
            addr = addr.substr(0, comma);
        }
        const std::size_t colon = addr.rfind(':');
        if (colon == std::string::npos || colon == 0 || colon + 1 >= addr.size()) {
            nl::core::log::errorCh("viewer", "--net-client: expected <host:port>[,name], got '",
                                   o.netAddress, "'");
            return 2;
        }
        netHost = addr.substr(0, colon);
        netPort = std::atoi(addr.c_str() + colon + 1);
        if (netHost.empty() || netPort <= 0 || netPort > 65535) {
            nl::core::log::errorCh("viewer", "--net-client: bad host/port in '", o.netAddress, "'");
            return 2;
        }
    }
    if ((netServerMode || netClientMode) &&
        (!o.physicsDebug || o.physicsScenario != 2)) {
        nl::core::log::errorCh("viewer",
            "--net-server/--net-client requires --physics-debug --physics-scenario 2 "
            "(M-NET2 minimal loop drives the scenario-2 training ground)");
        return 2;
    }
    if (netClientMode && (o.interpDelay < 1.0f || o.interpDelay > 8.0f)) {
        nl::core::log::errorCh("viewer",
            "--interp-delay: ticks must be 1.0..8.0, got ", o.interpDelay);
        return 2;
    }
    NetGuard netGuard;
    if (netServerMode || netClientMode) {
        netGuard.active = nl::net::netInit();
        if (!netGuard.active) {
            nl::core::log::errorCh("viewer", "netInit failed");
            return 1;
        }
    }

    nl::core::WindowDesc desc;
    desc.width  = o.width;
    desc.height = o.height;
    desc.title  = "nl-engine | starting...";
    // 截图回归模式：隐藏窗口。像素来自 GPU readback，与窗口可见性无关；
    // 可见窗口首显必抢前台焦点，并行跑闸会打断用户输入（2026-11-08 实测修）。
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
    // 截图回归模式不启用（隐藏窗口 + 定帧退出，嵌入无意义）。
    EditorEmbed edEmbed;
    edEmbed.start(window.nativeHandle(), o.editorBridge && !o.screenshot,
                  o.editorEndpoint, o.viewId);   // M-E4a/M-E6：enabled 内部判定，pump 统一重试

    const auto nativeSize = window.framebufferSize();
    const nl::renderer::Extent extent{
        static_cast<std::uint32_t>(nativeSize.width),
        static_cast<std::uint32_t>(nativeSize.height)
    };
    auto renderer = nl::renderer::Renderer::create(window.nativeHandle(), extent, o.debug,

                                                   o.modelFile.c_str(), cluster, cullMode,
                                                   o.frustumOn, dagMode, skinMode, hizMode,
                                                   /*sceneMode=*/false,
                                                   visbufMode, pullingMode, rtMode,
                                                   shadowMode, referenceMode, probeMode,
                                                   o.clusterBlas,
                                                   o.water && pullingMode,   // M-WAT1
                                                   restirMode, probeAdaptiveMode,
                                                   o.rmluiDemo,   // M-UI0
                                                   o.toonRampFile.c_str(),   // M-ASG0
                                                   nullptr, 0,               // nanite 列表缺省
                                                   o.envFile.c_str());       // M-IBL0 --env
    if (!renderer->valid()) {
        nl::core::log::errorCh("viewer", "renderer init failed: ", renderer->lastError());
        return 1;
    }
    // 效果对齐 P0-1：tonemap 模式（未指定=-1→1 ACES 旧行为保形）+ exposure。
    // M-TM0（2026-12-11）：映射阶段归位——色调映射改由出口 psTonemap 对整帧做一次
    //（官方 tonemap_main.frag 结构）。只有 pbr 着色路径（mode 5）历史上做映射，
    // 其余路径（textured / cluster / toon）从不消费它，必须显式传 0 保持逐字节：
    // 否则 ACES 会突然作用到这些卡上。exposure 同理（非 pbr 传 1 = 恒等）。
    {
        const bool pbrShading = (o.shading == 5);
        const int tmMode = pbrShading ? (o.toneMapMode < 0 ? 1 : o.toneMapMode) : 0;
        renderer->setTonemap(tmMode, pbrShading ? o.exposure : 1.0f);
    }
    // 效果对齐：官方样例缺省不显示环境背景（HDR 只供 IBL）。缺省 true 保形。
    renderer->setEnvBackgroundVisible(!o.noEnvBg);
    if (o.envRotSet) renderer->setEnvRotation(o.envRotDeg);
    // M-EFF1：--hot-reload（默认关）。监听 shader 字节码 + scene json（若有值）。
    if (o.hotReload) renderer->enableHotReload(o.scenePath.c_str());
    if (o.hotReload && !o.ktx2Path.empty()) {
        renderer->addHotWatchTexture(o.ktx2Path.c_str());   // M-EFF1.2：参考图热更
    }

    // M-ASG1 §1：--prim-mode idx:mode 逐 prim 着色模式覆盖（模型加载后一次下发；
    // 下标 = prim 批次序，未列出的 prim 跟随全局 --shading）。
    if (!o.primModes.empty()) {
        std::vector<std::uint32_t> modes;
        for (const auto& pm : o.primModes) {
            if (static_cast<std::size_t>(pm.first) >= modes.size())
                modes.resize(static_cast<std::size_t>(pm.first) + 1u, 0u);
            modes[pm.first] = pm.second;
        }
        renderer->setPrimShadingModes(modes);
        nl::core::log::infoCh("viewer", "prim-mode overrides: ", modes.size(), " entries");
    }

    // M10.3（Q14-2）：--compare <png> 右半参考图。失败只告警不断言——画面保持全 live。
    if (!o.comparePath.empty() && !renderer->loadCompareImage(o.comparePath.c_str())) {
        nl::core::log::errorCh("viewer", "compare load failed: ", renderer->lastError());
    }
    // M-RG1：--ktx2 <file>（GPU 原生 BC7 上传）。失败只告警不断言。加载次序
    // 在 --compare 之后 → 两者同传时 KTX2 覆盖 compare 贴片（同一 compareTex_）。
    if (!o.ktx2Path.empty() && !renderer->loadKtx2Image(o.ktx2Path.c_str())) {
        nl::core::log::errorCh("viewer", "ktx2 load failed: ", renderer->lastError());
    }

    // M-PT1：--nfx <path> 加载 .nfx v1（成功后模拟走 nfx 参数面；失败退 legacy 喷泉）。
    // 机械锚点（run.bat 断言）：nfx loaded: <file>
    if (!o.nfxPath.empty()) {
        if (!renderer->loadParticlesNfx(o.nfxPath.c_str())) {
            nl::core::log::errorCh("viewer", "--nfx: ", renderer->lastError(), " (fallback to legacy fountain)");
        } else {
            const std::size_t slash = o.nfxPath.find_last_of("/\\");
            nl::core::log::infoCh("viewer", "nfx loaded: ",
                                slash == std::string::npos ? o.nfxPath : o.nfxPath.substr(slash + 1));
        }
    }

    // T1：--editor <file.mg> 挂材质图编辑器。复用当前场景模式做背景（缺省 normal），
    // 编辑器窗口经 HudFrame.editor 挂入 hud 的 NewFrame..Render 区间——ImGui 符号
    // 全在 renderer/ 内，viewer 只持指针。编辑器需要 ImGui 路径，强制开 HUD。
    std::unique_ptr<nl::renderer::NodeEditor> editor;
    bool editorActive = false;
    if (!o.editorGraph.empty()) {
        std::string err;
        editor = nl::renderer::NodeEditor::create(o.editorGraph.c_str(), &err);
        if (!editor->valid()) {
            nl::core::log::errorCh("viewer", "--editor: ", err);
            return 1;
        }
        editorActive = true;
        nl::core::log::infoCh("viewer", "editor: ", o.editorGraph, " (", editor->graphPath(), ")");
    }
    // P8 M-N2：--nav-panel 挂 NavMesh 调参/五阶段面板。nl/nav 是纯 CPU 集成层
    //（viewer 只持值对象与 POD 状态），ImGui 全在 renderer/。cvar nav.* 是
    // 参数唯一真源（console cvar.set 与面板控件双向同源）；重烘焙 = 面板
    // Bake 按钮（UE 显式 rebuild 口径，不做拖滑条每帧全量重烘）。
    std::unique_ptr<nl::renderer::NavPanel> navPanel;
    bool navPanelActive = false;
    nl::nav::NavMesh navMesh;      // 面板烘焙产物持有者（keepDebug 中间产物在内）
    nl::nav::DebugPrims navPrims;  // 当前阶段图元流（POD；面板画布消费）
    nl::nav::Geometry navGeo;      // --model 几何（首次 bake 装载后缓存）
    bool navGeoLoaded   = false;
    bool navBaked       = false;   // 已有成功 bake 产物（navMesh 持有）
    bool navPrimsValid  = false;   // navPrims 与当前阶段一致（画布可消费）
    int  navStage       = 0;       // 生效阶段（cvar nav.stage 镜像 + 面板边沿写回）
    char navStatus[160] = {};      // 持久状态行（HudFrame POD 每帧重置，回填用）
    bool navBakeCmd     = false;   // console nav.bake 命令置位（与面板按钮同路径）
    // M-N3 补充：动态障碍闭环的持久侧（HudFrame POD 每帧归零，不存这里就会丢）
    bool navObsAddCmd   = false;   // console nav.obsAdd
    bool navObsClearCmd = false;   // console nav.obsClear
    std::vector<std::uint32_t>      navObsRefs;  // dtTileCache ref（移除用）
    std::vector<std::array<float, 3>> navObsDraw;  // x,z,radius（画布叠加）
    std::vector<std::array<float, 2>> navPathPts;  // x,z（画布折线）
    char navPathStatus[64] = {};   // 持久路径状态（回填 State.pathStatus）
    auto navRefreshPath = [&]() {
        navPathPts.clear();
        if (!navBaked) {
            std::snprintf(navPathStatus, sizeof(navPathStatus), "no bake");
            return;
        }
        // M-N3 实测有效端点（HizScene 左前连通区）；固定端点才能把
        // 「加障碍前后路径变化」做成可复现的机器断言。
        const float s[3] = {-1.9f, 0.f, -2.1f};
        const float e[3] = {-1.0f, 0.f, -1.0f};
        nl::nav::NavMesh::QueryParams qp;
        nl::nav::NavMesh::QueryResult qr;
        const auto qs = navMesh.findPath(s, e, qp, qr);
        const int nwp = static_cast<int>(qr.waypoints.size() / 3);
        std::snprintf(navPathStatus, sizeof(navPathStatus), "%s (%d wp)",
                      nl::nav::NavMesh::queryStatusName(qs), nwp);
        for (std::size_t k = 0; k + 2 < qr.waypoints.size() &&
                                navPathPts.size() < 32; k += 3)
            navPathPts.push_back(std::array<float, 2>{
                qr.waypoints[k], qr.waypoints[k + 2]});
        nl::core::log::infoCh("viewer", "nav-panel: path ", navPathStatus,
                            " polys=", navMesh.stats().polyCount,
                            " obstacles=", navMesh.obstacleCount());
    };
    // ---- M-N6：--nav-crowd 独立模式（Q6-2 最小 hook）----
    // 复用 navMesh / navPrims / NavPanel 画布；ECS World 只在本模式创建，
    // 每帧 world.tick(1/60) 驱动 NavAgentSystem（位置写回 Transform），
    // 再由 navPanelSync 把 POD 快照填进 hud.navPanelState 的 crowd 字段。
    // 非本模式时以下变量全为空，主帧循环一行额外开销都没有。
    std::unique_ptr<nl::scene::World> navCrowdWorld;
    nl::nav::NavAgentSystem* navCrowdSystem = nullptr;
    // 累加器精度统一：cfg.dt 是 float，若帧侧传 1.0/60.0(double) 会比
    // fixedDt_ 略小，累积 600 帧会少跑一步（实测 599）。两侧都用同一个
    // float 值的 double 表示，每帧恰一步，步数与 M-N4 600 帧严格对齐。
    double navCrowdFixedDt = 1.0 / 60.0;
    if (o.navCrowdOn) {
        std::string cerr;
        const nl::nav::Geometry arena = nl::nav::makeArenaGeometry();
        if (!navMesh.bake(arena, nl::nav::BuildParams{}, cerr, true)) {
            nl::core::log::errorCh("viewer", "nav-crowd: arena bake failed: ", cerr);
            return 1;
        }
        navBaked = true;
        if (!navMesh.debugDrawStage(nl::nav::DebugStage::NavMesh, navPrims, cerr)) {
            nl::core::log::errorCh("viewer", "nav-crowd: debug stage failed: ", cerr);
            return 1;
        }
        navPrimsValid = true;
        navStage = 6;
        std::snprintf(navStatus, sizeof(navStatus),
                      "nav-crowd: arena baked (%d polys)", navMesh.stats().polyCount);

        navCrowdWorld = std::make_unique<nl::scene::World>();
        auto& clib = navCrowdWorld->getComponentLibrary();
        clib.registerComponent<nl::scene::TransformComponent>();
        clib.registerComponent<nl::scene::NavAgentComponent>();
        // 与 M-N4 crossing preset 同款对角穿越（前 4 个）；后 4 个是 line
        // 编队，供 5~8 agent 规模锚。坐标全在 arena 可走面上。
        static const float kSpawn[8][6] = {
            {-8.f, 0.2f, -8.f,  8.f, 0.2f,  8.f},
            { 8.f, 0.2f,  8.f, -8.f, 0.2f, -8.f},
            {-8.f, 0.2f,  8.f,  8.f, 0.2f, -8.f},
            { 8.f, 0.2f, -8.f, -8.f, 0.2f,  8.f},
            {-8.f, 0.2f, -4.f,  8.f, 0.2f, -4.f},
            {-8.f, 0.2f,  0.f,  8.f, 0.2f,  0.f},
            {-8.f, 0.2f,  4.f,  8.f, 0.2f,  4.f},
            {-8.f, 0.2f,  6.f,  8.f, 0.2f,  6.f},
        };
        for (int k = 0; k < o.navCrowdAgents; ++k) {
            auto e = navCrowdWorld->newEntity("nav-agent-" + std::to_string(k));
            e.addComponent(std::make_unique<nl::scene::TransformComponent>(e));
            auto a = std::make_unique<nl::scene::NavAgentComponent>(e);
            for (int c = 0; c < 3; ++c) {
                a->spawn[c]  = kSpawn[k][c];
                a->target[c] = kSpawn[k][c + 3];
                a->pos[c]    = kSpawn[k][c];
            }
            e.addComponent(std::move(a));
        }
        navCrowdWorld->flushEntityCreationAndRemoval();
        navCrowdWorld->registerSystem(
            std::make_unique<nl::nav::NavAgentSystem>(*navCrowdWorld));
        navCrowdSystem = static_cast<nl::nav::NavAgentSystem*>(
            navCrowdWorld->findSystem(nl::nav::NavAgentSystem::kName));
        nl::nav::CrowdConfig cfg;   // dt=1/60 固定（M-N4 Q3=A 同口径）
        cfg.maxAgents = 16;
        if (!navCrowdSystem || !navCrowdSystem->init(navMesh, cfg, cerr)) {
            nl::core::log::errorCh("viewer", "nav-crowd: system init failed: ", cerr);
            return 1;
        }
        navCrowdFixedDt = static_cast<double>(cfg.dt);
        nl::core::log::infoCh("viewer", "nav-crowd: ECS agents=", navCrowdSystem->agentCount(),
                            " systems=", navCrowdWorld->getSystemCount(),
                            " dt=0.016667 steps/frame=", o.navCrowdSteps,
                            " polys=", navMesh.stats().polyCount);
    }

    if (o.navPanelOn) {
        navPanel = nl::renderer::NavPanel::create();
        navPanelActive = true;
        auto& con = nl::core::console::Console::get();
        // nav.* cvar 注册（缺省 = HizScene 调参口径：cs 0.1 / radius 0.2）
        con.registerFloat("nav.cellSize", 0.10, "NavMesh bake cellSize (m)");
        con.registerFloat("nav.cellHeight", 0.20, "NavMesh bake cellHeight (m)");
        con.registerFloat("nav.slope", 45.0, "NavMesh bake walkableSlopeAngle (deg)");
        con.registerFloat("nav.agentHeight", 2.0, "NavMesh bake agentHeight (m)");
        con.registerFloat("nav.agentRadius", 0.20, "NavMesh bake agentRadius (m)");
        con.registerFloat("nav.agentClimb", 0.40, "NavMesh bake agentMaxClimb (m)");
        con.registerFloat("nav.regionMin", 2.0, "NavMesh bake regionMinSize (m)");
        con.registerFloat("nav.regionMerge", 6.0, "NavMesh bake regionMergeSize (m)");
        con.registerFloat("nav.edgeMaxLen", 12.0, "NavMesh bake edgeMaxLen (m)");
        con.registerFloat("nav.edgeMaxError", 1.3, "NavMesh bake edgeMaxError (voxels)");
        con.registerFloat("nav.detailDist", 6.0, "NavMesh bake detailSampleDist (m)");
        con.registerFloat("nav.detailMaxError", 1.0, "NavMesh bake detailSampleMaxError (m)");
        con.registerInt("nav.vertsPerPoly", 6, "NavMesh bake vertsPerPoly (3..6)");
        con.registerInt("nav.stage", 0, "NavMesh debug stage (0 voxels..6 navmesh)");
        // M-N3 补充：tiled 模式 + 动态障碍。默认 nav.tiled=0，bake 仍走 Solo
        // Mesh（M-N2 五阶段可视化零回归）；置 1 后 bake 改走 bakeTiled()，
        // 只有此时 dtTileCache 存在，障碍 API 才可用。
        con.registerInt("nav.tiled", 0,
                        "NavMesh panel: 1 = tiled bake (v2 + dynamic obstacles)");
        con.registerInt("nav.tileSize", 32,
                        "NavMesh panel: tile side in voxels [8,256]");
        con.registerFloat("nav.obsX", -0.35, "Dynamic obstacle center X (m)");
        con.registerFloat("nav.obsZ", -1.70, "Dynamic obstacle center Z (m)");
        con.registerFloat("nav.obsRadius", 0.50, "Dynamic obstacle radius (m)");
        con.registerFloat("nav.obsHeight", 3.0, "Dynamic obstacle height (m)");
        con.registerInt("nav.obsPanel", 0,
                        "NavMesh panel: expand 'dynamic obstacles' section for evidence shots");
        con.registerCommand("nav.obsAdd",
                            "NavMesh panel: add cylinder obstacle with current nav.obs* values",
                            [&](const std::vector<std::string>&) {
                                navObsAddCmd = true;
                                return nl::core::console::CommandResult{true,
                                    "nav.obsAdd requested"};
                            });
        con.registerCommand("nav.obsClear",
                            "NavMesh panel: remove all dynamic obstacles",
                            [&](const std::vector<std::string>&) {
                                navObsClearCmd = true;
                                return nl::core::console::CommandResult{true,
                                    "nav.obsClear requested"};
                            });
        // nav.bake：console 驱动的重烘焙（与面板 Bake 按钮同一条 bakeRequested
        // 路径；截图/脚本用 --console-exec "nav.bake" 驱动闭环，不靠鼠标）。
        con.registerCommand("nav.bake",
                            "NavMesh panel: rebake with current nav.* params",
                            [&](const std::vector<std::string>&) {
                                navBakeCmd = true;
                                return nl::core::console::CommandResult{true,
                                    "nav.bake requested"};
                            });
        nl::core::log::infoCh("viewer", "nav-panel: bake input = assets/models/",
                            o.navModelFile, " (render model = ", o.modelFile, ")");
    }
    // 每帧同步（主循环 hud{} 创建后调用；cvar <-> 面板状态 <-> 烘焙产物）。
    // HudFrame POD 每帧重建：显示侧（status/baked/prims/bounds）由本函数
    // 每帧从持久变量无条件回填；写回侧（stage/params/bake）全部走边沿标志。
    auto navPanelSync = [&](nl::renderer::HudFrame& hud) {
        if (!navPanel) return;
        auto& con = nl::core::console::Console::get();
        auto& st = hud.navPanelState;

        // M-N6 crowd 模式：只回填画布 POD，跳过全部参数/cvar 双向同步
        //（面板控件在本模式不绘制，cvar 不是数据源；ECS 组件才是）。
        if (o.navCrowdOn && navCrowdSystem) {
            st.crowdMode = true;
            st.crowdAgentCount = navCrowdSystem->agentCount();
            st.crowdStepCount  = navCrowdSystem->stepCount();
            st.crowdArrived    = navCrowdSystem->arrivedCount();
            std::snprintf(st.crowdStatus, sizeof(st.crowdStatus),
                          "nav-crowd: ECS + Crowd dt=1/60 (%s)",
                          navCrowdSystem->ready() ? "running" : "halted");
            constexpr int kCap = 16;
            constexpr int kTrail = nl::nav::NavAgentSystem::kMaxTrail;
            const int n = std::min(st.crowdAgentCount, kCap);
            const auto& snap = navCrowdSystem->snapshot();
            const auto& tgt  = navCrowdSystem->targets();
            const auto& tr   = navCrowdSystem->trail();
            const auto& tc   = navCrowdSystem->trailCounts();
            for (int i = 0; i < n; ++i) {
                st.crowdAgents[i][0] = snap[static_cast<std::size_t>(i) * 3 + 0];
                st.crowdAgents[i][1] = snap[static_cast<std::size_t>(i) * 3 + 2];
                st.crowdAgents[i][2] = 0.30f;   // cfg.agent.radius
                st.crowdAgents[i][3] = 0.f;
                st.crowdTargets[i][0] = tgt[static_cast<std::size_t>(i) * 3 + 0];
                st.crowdTargets[i][1] = tgt[static_cast<std::size_t>(i) * 3 + 2];
                const int cnt = std::min(tc[static_cast<std::size_t>(i)], kTrail);
                st.crowdTrailCount[i] = cnt;
                for (int k = 0; k < cnt; ++k) {
                    st.crowdTrail[i][k][0] =
                        tr[(static_cast<std::size_t>(i) * kTrail + k) * 2 + 0];
                    st.crowdTrail[i][k][1] =
                        tr[(static_cast<std::size_t>(i) * kTrail + k) * 2 + 1];
                }
            }
            if (navPrimsValid) {
                st.baked = true;
                st.prims = &navPrims;
                const auto& s = navMesh.stats();
                for (int k = 0; k < 3; ++k) {
                    st.bmin[k] = s.bmin[k];
                    st.bmax[k] = s.bmax[k];
                }
            }
            return;
        }

        // ① 面板参数编辑写回 cvar（onChanged 链触发；cvar 保持唯一真源）
        if (st.paramsChanged) {
            con.findCVar("nav.cellSize")->setFloat(st.cellSize);
            con.findCVar("nav.cellHeight")->setFloat(st.cellHeight);
            con.findCVar("nav.slope")->setFloat(st.slope);
            con.findCVar("nav.agentHeight")->setFloat(st.agentHeight);
            con.findCVar("nav.agentRadius")->setFloat(st.agentRadius);
            con.findCVar("nav.agentClimb")->setFloat(st.agentClimb);
            con.findCVar("nav.regionMin")->setFloat(st.regionMin);
            con.findCVar("nav.regionMerge")->setFloat(st.regionMerge);
            con.findCVar("nav.edgeMaxLen")->setFloat(st.edgeMaxLen);
            con.findCVar("nav.edgeMaxError")->setFloat(st.edgeMaxError);
            con.findCVar("nav.detailDist")->setFloat(st.detailDist);
            con.findCVar("nav.detailMaxError")->setFloat(st.detailMaxError);
            con.findCVar("nav.vertsPerPoly")->setInt(st.vertsPerPoly);
            st.paramsChanged = false;
        }
        // M-N3 补充：tiled 开关 / 障碍参数同样走「面板边沿 -> cvar」单向写回
        if (st.tiledModeDirty) {
            con.findCVar("nav.tiled")->setInt(st.tiledMode ? 1 : 0);
            st.tiledModeDirty = false;
        }
        if (st.obsParamsChanged) {
            con.findCVar("nav.obsX")->setFloat(st.obsX);
            con.findCVar("nav.obsZ")->setFloat(st.obsZ);
            con.findCVar("nav.obsRadius")->setFloat(st.obsRadius);
            con.findCVar("nav.obsHeight")->setFloat(st.obsHeight);
            st.obsParamsChanged = false;
        }

        // ② cvar -> state（面板显示镜像；含 console cvar.set 驱动的阶段切换）
        auto F = [&](const char* n) {
            return static_cast<float>(con.findCVar(n)->value().f);
        };
        st.cellSize = F("nav.cellSize");
        st.cellHeight = F("nav.cellHeight");
        st.slope = F("nav.slope");
        st.agentHeight = F("nav.agentHeight");
        st.agentRadius = F("nav.agentRadius");
        st.agentClimb = F("nav.agentClimb");
        st.regionMin = F("nav.regionMin");
        st.regionMerge = F("nav.regionMerge");
        st.edgeMaxLen = F("nav.edgeMaxLen");
        st.edgeMaxError = F("nav.edgeMaxError");
        st.detailDist = F("nav.detailDist");
        st.detailMaxError = F("nav.detailMaxError");
        st.vertsPerPoly = static_cast<int>(con.findCVar("nav.vertsPerPoly")->value().i);
        st.tiledMode = con.findCVar("nav.tiled")->value().i != 0;
        st.obsX      = F("nav.obsX");
        st.obsZ      = F("nav.obsZ");
        st.obsRadius = F("nav.obsRadius");
        st.obsHeight = F("nav.obsHeight");
        st.obsPanelOpen = con.findCVar("nav.obsPanel")->value().i != 0;
        bool regen = false;
        const int cvarStage = static_cast<int>(con.findCVar("nav.stage")->value().i);
        if (st.stageDirty) {                // 面板下拉本帧真实改动（边沿）
            navStage = st.stage;
            con.findCVar("nav.stage")->setInt(navStage);
            st.stageDirty = false;
            regen = true;
        } else if (cvarStage != navStage) { // console 侧驱动（cvar.set nav.stage N）
            navStage = cvarStage;
            st.stage = navStage;
            regen = true;
        } else {
            st.stage = navStage;            // POD 归零回填（非面板改动）
        }

        // ③ Bake 请求（面板按钮 / console nav.bake；显式 rebuild，UE 口径）
        if (st.bakeRequested || navBakeCmd) {
            st.bakeRequested = false;
            navBakeCmd = false;
            if (!navGeoLoaded) {
                const std::string p =
                    std::string(nl::core::paths::assetDir() + "/") + o.navModelFile;
                std::string gerr;
                if (nl::nav::loadGeometryFromGltf(p.c_str(), navGeo, gerr)) {
                    navGeoLoaded = true;
                } else {
                    std::snprintf(navStatus, sizeof(navStatus),
                                  "geo load failed: %.110s", gerr.c_str());
                }
            }
            if (navGeoLoaded) {
                nl::nav::BuildParams bp;
                bp.cellSize     = st.cellSize;
                bp.cellHeight   = st.cellHeight;
                bp.walkableSlopeAngle = st.slope;
                bp.agentHeight  = st.agentHeight;
                bp.agentRadius  = st.agentRadius;
                bp.agentMaxClimb = st.agentClimb;
                bp.regionMinSize = st.regionMin;
                bp.regionMergeSize = st.regionMerge;
                bp.edgeMaxLen   = st.edgeMaxLen;
                bp.edgeMaxError = st.edgeMaxError;
                bp.detailSampleDist = st.detailDist;
                bp.detailSampleMaxError = st.detailMaxError;
                bp.vertsPerPoly = st.vertsPerPoly;
                std::string berr;
                // M-N3 补充：双模式分流。solo 路径与 M-N2 一字不差（含
                // keepDebug=true 的五阶段中间产物）；tiled 走 bakeTiled()。
                const bool wantTiled = con.findCVar("nav.tiled")->value().i != 0;
                bool ok = false;
                if (wantTiled) {
                    nl::nav::TileBuildParams tp;
                    tp.base = bp;
                    tp.tileSize = static_cast<int>(
                        con.findCVar("nav.tileSize")->value().i);
                    ok = navMesh.bakeTiled(navGeo, tp, berr);
                } else {
                    ok = navMesh.bake(navGeo, bp, berr, /*keepDebug=*/true);
                }
                if (ok) {
                    navBaked = true;
                    regen = true;
                    // 重烘会让旧 dtTileCache obstacle ref 全部失效
                    navObsRefs.clear();
                    navObsDraw.clear();
                    if (wantTiled) {
                        // tiled 不保留 rc 中间产物，五阶段只 NavMesh 可用：
                        // 把 stage 钉到 6（cvar 与持久变量一起改，避免下一帧
                        // cvar 差异把它拉回去）。
                        navStage = 6;
                        con.findCVar("nav.stage")->setInt(6);
                        st.stage = 6;
                    }
                    const auto& s = navMesh.stats();
                    if (wantTiled) {
                        std::snprintf(navStatus, sizeof(navStatus),
                                      "tiled polys=%d tiles=%d (stage pinned)",
                                      s.polyCount, navMesh.compressedTileCount());
                    } else {
                        std::snprintf(navStatus, sizeof(navStatus),
                                      "polys=%d area=%.2fm2 v=%d dt=%d",
                                      s.polyCount, s.walkableArea, s.vertCount,
                                      s.detailTriCount);
                    }
                    nl::core::log::infoCh("viewer", "nav-panel: bake ok mode=",
                                        wantTiled ? "tiled" : "solo",
                                        " polys=", s.polyCount,
                                        " tiles=", navMesh.compressedTileCount());
                    navRefreshPath();
                } else {
                    navBaked = false;
                    std::snprintf(navStatus, sizeof(navStatus),
                                  "bake failed: %.120s", berr.c_str());
                }
            }
        }

        // ③b M-N3 补充：动态障碍（面板按钮 / console 命令边沿驱动）。
        // 只在 tiled 上可用；y 下界固定 -1，跨过 HizScene tile 高度域下界
        //（M-N3 铁律：y 区间没跨过下界时 tile 会重建但路径完全不受影响）。
        if (st.addObstacleRequested || navObsAddCmd) {
            st.addObstacleRequested = false;
            navObsAddCmd = false;
            if (!navMesh.isTiled()) {
                std::snprintf(navStatus, sizeof(navStatus),
                              "not tiled: enable 'tiled bake' then bake");
                nl::core::log::infoCh("viewer", 
                    "nav-panel: obstacle rejected (not tiled)");
            } else {
                const float p[3] = {st.obsX, -1.f, st.obsZ};
                std::uint32_t ref = 0;
                std::string oerr;
                if (navMesh.addObstacle(p, st.obsRadius, st.obsHeight,
                                        ref, oerr)) {
                    navObsRefs.push_back(ref);
                    navObsDraw.push_back(std::array<float, 3>{
                        st.obsX, st.obsZ, st.obsRadius});
                    regen = true;
                    const auto& s = navMesh.stats();
                    std::snprintf(navStatus, sizeof(navStatus),
                                  "tiled polys=%d obstacles=%d",
                                  s.polyCount, navMesh.obstacleCount());
                    navRefreshPath();
                    nl::core::log::infoCh("viewer", "nav-panel: obstacle added ref=", ref,
                                        " polys=", s.polyCount);
                } else {
                    std::snprintf(navStatus, sizeof(navStatus),
                                  "obstacle failed: %.110s", oerr.c_str());
                }
            }
        }
        if (st.clearObstaclesRequested || navObsClearCmd) {
            st.clearObstaclesRequested = false;
            navObsClearCmd = false;
            if (navMesh.isTiled()) {
                std::string oerr;
                for (std::uint32_t ref : navObsRefs)
                    navMesh.removeObstacle(ref, oerr);
                navObsRefs.clear();
                navObsDraw.clear();
                regen = true;
                navRefreshPath();
                nl::core::log::infoCh("viewer", "nav-panel: obstacles cleared polys=",
                                    navMesh.stats().polyCount,
                                    " left=", navMesh.obstacleCount());
            }
        }

        // ④ 阶段变更重收集图元（bake 产物在手时）
        if (regen && navBaked) {
            std::string derr;
            if (navMesh.debugDrawStage(
                    static_cast<nl::nav::DebugStage>(st.stage), navPrims, derr)) {
                navPrimsValid = true;
            } else {
                navPrimsValid = false;
                std::snprintf(navStatus, sizeof(navStatus),
                              "debug stage failed: %.120s", derr.c_str());
            }
        }

        // ⑤ 显示侧持久回填（POD 每帧归零；状态行 / 画布数据无条件重写）
        std::snprintf(st.status, sizeof(st.status), "%s", navStatus);
        if (navPrimsValid) {
            st.baked = true;
            st.prims = &navPrims;
            const auto& s = navMesh.stats();
            if (navMesh.isTiled() && !navPrims.verts.empty()) {
                // tiled 的 stats bbox 是整份几何盒（含大量无可走面的箱子），
                // 直接投影会让 poly 缩成几个小点。改用实际图元 + 障碍圆的
                // AABB 收紧画布；solo 路径保持 M-N2 原样（逐字节零回归）。
                float lx = navPrims.verts[0].pos[0], hx = lx;
                float lz = navPrims.verts[0].pos[2], hz = lz;
                for (const auto& v : navPrims.verts) {
                    lx = std::min(lx, v.pos[0]); hx = std::max(hx, v.pos[0]);
                    lz = std::min(lz, v.pos[2]); hz = std::max(hz, v.pos[2]);
                }
                for (const auto& o : navObsDraw) {
                    lx = std::min(lx, o[0] - o[2]); hx = std::max(hx, o[0] + o[2]);
                    lz = std::min(lz, o[1] - o[2]); hz = std::max(hz, o[1] + o[2]);
                }
                const float pad = 0.15f * std::max(hx - lx, hz - lz) + 0.05f;
                st.bmin[0] = lx - pad; st.bmax[0] = hx + pad;
                st.bmin[2] = lz - pad; st.bmax[2] = hz + pad;
                st.bmin[1] = s.bmin[1]; st.bmax[1] = s.bmax[1];
            } else {
                for (int k = 0; k < 3; ++k) {
                    st.bmin[k] = s.bmin[k];
                    st.bmax[k] = s.bmax[k];
                }
            }
        }
        // M-N3 补充：障碍/路径显示侧无条件回填（POD 每帧归零）
        st.tiled = navMesh.isTiled();
        st.obstacleCount = navMesh.obstacleCount();
        std::snprintf(st.pathStatus, sizeof(st.pathStatus), "%s", navPathStatus);
        const int nObs = navObsDraw.size() > 8 ? 8
                         : static_cast<int>(navObsDraw.size());
        st.obsDrawCount = nObs;
        for (int k = 0; k < nObs; ++k)
            for (int j = 0; j < 3; ++j)
                st.obsDraw[k][j] = navObsDraw[k][j];
        const int nPts = navPathPts.size() > 32 ? 32
                         : static_cast<int>(navPathPts.size());
        st.pathPointCount = nPts;
        for (int k = 0; k < nPts; ++k)
            for (int j = 0; j < 2; ++j)
                st.pathPoints[k][j] = navPathPts[k][j];
    };
    // M-P3：物理调试场景（碰撞形状线框）。PIMPL 把 Jolt 头挡在 World.cpp 内，viewer
    // 只持值对象。仅 --physics-debug 时 build；build 失败直接退出 1（绝不静默回退到
    // 无叠加层——否则「以为在看物理」是假证据）。
    nl::physics::DebugScene physicsScene;
    nl::physics::QueryScene scriptQueryLive;   // M-PQ1：live 查询宿主（声明序
    //   = 析构序：本对象先于 physicsScene 析构，S15 UAF 纪律；注入/解绑见
    //   script 装载块与收尾块）。
    if (o.physicsDebug) {
        std::string perr;
        if (!physicsScene.build(o.physicsScenario, o.physicsSeed, &perr)) {
            nl::core::log::errorCh("viewer", "physics debug scene build failed: ", perr);
            return 1;
        }
        if (o.physicsScenario == 1)
            nl::core::log::infoCh("viewer", "physics debug scene: ", physicsScene.bodyCount(),
                               " static course bodies (floor + ramp/steps/platforms/steep slope/wall"
                               ", CharacterVirtual walks without a rigid body)");
        else if (o.physicsScenario == 2)
            nl::core::log::infoCh("viewer", "M-D3 drive scene: ", physicsScene.bodyCount(),
                               " bodies (ground + lane markers + wall + VehicleConstraint chassis)");
        else
            nl::core::log::infoCh("viewer", "physics debug scene: ", physicsScene.bodyCount(),
                               " bodies (floor + dynamic box/sphere/capsule)");
    }

    // ---- NET M-NET2：会话对象（capture 进 Physics 组回调；本层零游戏语义，
    // 实体增删 / 输入采样 / 快照广播都由下方 netServerLogicTick 串起来）----
    nl::net::ServerSession netServerSess;
    nl::net::ClientSession netClientSess;
    std::vector<std::pair<uint16_t, int>> netEntSlots;   // entityId -> DebugScene slot
    uint16_t netLocalEntity = 0;   // server = 本地权威车实体号；client = 自己的实体号
    bool netClientWasWelcomed = false;  // M-NET3：server 断链边沿检测（welcomed true->false）
    std::unordered_map<uint16_t, uint32_t> netLastLoggedTick; // client interp 日志去重
    // 帧间相位跟踪：最新快照到达时刻（实钟）-> 经过时间折算 tick 分数
    std::unordered_map<uint16_t, double> netArrivalMs;
    std::unordered_map<uint16_t, uint32_t> netLatestSeen;
    constexpr double kNetTickMs = 1000.0 / 60.0;
    const float interpDelayTicks = o.interpDelay;  // NET M-NET3：CLI 外置（默认 2.0，1.0..8.0）
    if (netServerMode) {
        if (!netServerSess.start(static_cast<uint16_t>(o.netPort), 8)) {
            nl::core::log::errorCh("viewer", "net server start failed port=", o.netPort);
            return 1;
        }
        netLocalEntity = netServerSess.claimLocalEntity();   // 恒 1（首个占号）
        netEntSlots.push_back({netLocalEntity, 0});          // slot 0 = 既有单车
        nl::core::log::infoCh("viewer", "net server: listening port=", o.netPort,
                            " localEntity=", netLocalEntity);
    }
    if (netClientMode) {
        if (!netClientSess.beginConnect(netHost.c_str(), static_cast<uint16_t>(netPort))) {
            nl::core::log::errorCh("viewer", "net client beginConnect failed ", netHost,
                                   ":", netPort);
            return 1;
        }
        nl::core::log::infoCh("viewer", "net client: connecting ", netHost, ":", netPort,
                            netName.empty() ? "" : " name=", netName);
    }
    // 服务器逻辑帧：泵会话（加入/退出 -> 载具槽位增删）+ 采样广播 + auth 证据行。
    auto netServerLogicTick = [&](std::uint64_t tick) {
        std::vector<uint16_t> joined, left;
        netServerSess.pump(static_cast<uint32_t>(tick), joined, left);
        for (const uint16_t ent : joined) {
            const float sx = 4.0f + 4.0f * static_cast<float>(netEntSlots.size());
            const int slot = physicsScene.addVehicle(sx, 0.0f);
            if (slot < 0) {
                nl::core::log::errorCh("net", "server: addVehicle failed for entity ", ent);
                continue;
            }
            netEntSlots.push_back({ent, slot});
            nl::core::log::infoCh("net", "server: entity ", ent, " joined slot=", slot);
        }
        for (const uint16_t ent : left) {
            for (std::size_t k = 0; k < netEntSlots.size(); ++k) {
                if (netEntSlots[k].first == ent) {
                    physicsScene.removeVehicle(netEntSlots[k].second);
                    netEntSlots.erase(netEntSlots.begin() + static_cast<long>(k));
                    netServerSess.notifyEntityGone(ent);   // 其余 client 删幽灵位
                    nl::core::log::infoCh("net", "server: entity ", ent, " left");
                    break;
                }
            }
        }
        for (const auto& kv : netEntSlots) {
            const uint16_t ent = kv.first;
            const int slot = kv.second;
            if (ent != netLocalEntity) {
                const nl::net::InputState in = netServerSess.inputOf(ent);
                nl::physics::DriveInputState di;
                di.forward = in.forward;
                di.right = in.right;
                di.brake = in.brake;
                di.handBrake = in.handBrake;
                physicsScene.setVehicleInput(slot, di);
            }
            float pos[3], q[4], vel[3];
            if (!physicsScene.vehicleFullPose(slot, pos, q, vel)) continue;
            nl::net::VehicleSnapshot s;
            s.serverTick = static_cast<uint32_t>(tick);
            s.entityId = ent;
            s.px = pos[0]; s.py = pos[1]; s.pz = pos[2];
            s.qx = q[0]; s.qy = q[1]; s.qz = q[2]; s.qw = q[3];
            s.vx = vel[0]; s.vy = vel[1]; s.vz = vel[2];
            netServerSess.broadcastSnapshot(s);
            char line[192];
            std::snprintf(line, sizeof(line),
                          "auth tick=%u ent=%u px=%.4f py=%.4f pz=%.4f"
                          " qx=%.5f qy=%.5f qz=%.5f qw=%.5f",
                          s.serverTick, ent, pos[0], pos[1], pos[2],
                          q[0], q[1], q[2], q[3]);
            nl::core::log::infoCh("net", line);
        }
    };

    // Options 是 const（parseArgs 定稿）；HUD 最终值 = 用户显式选择 || 编辑器强制。
    // M-I2：input-hud 模式的面板就是本体，强制开（截图回归 --hud 同口径）。
    const bool hudOn = o.hudEnabled || editorActive || inputHud || navPanelActive || o.propPanelOn;   // M-SC10 additive

    // M2.3：lod 模式先把 --lod N 落到具体层。层数由 renderer 扫描
    // assets/meshlets/<stem>.lodN.nmesh 得出（N 从 0 连续）；没有分层资产或
    // N 越界都直接退出 1，不静默回退到最细层——否则「以为在看 L3」是假证据。
    int lodLevel = 0;
    int lodCount = 0;
    if (lodMode || dagTop) {
        lodCount = renderer->lodLevelCount();
        if (lodCount <= 0) {
            nl::core::log::errorCh("viewer", "--mode ", nl::core::modeName(o.mode),
                                 ": no layered assets for ", o.modelFile,
                                 " (expected assets/meshlets/<stem>.lodN.nmesh; run "
                                 "nanite-tools lod <base>.nmesh -o assets/meshlets/<stem>)");
            return 1;
        }
    }
    // M3.2：dag-top 模式先把初始状态落到具体组。-1 = 纯顶层；>=0 需要至少两层，
    // 且组号必须落在可下钻范围内（renderer 探测第二粗层 dagGroups），越界退出 1。
    int dagGroup = -1;
    int dagGroupCount = 0;
    int hizViewLevel = 0;    // M6.0：金字塔可视化 mip 层（HUD 滑条双向）
    // M5.0：cut 阈值 px 运行时状态（HUD 滑条双向写回，M5.1 GPU 遍历消费）。
    float cutThresholdPx = o.cutThresholdPx;
    if (dagTop) {
        dagGroupCount = renderer->dagGroupCount();
        if (o.dagGroup >= 0) {
            if (lodCount < 2) {
                nl::core::log::errorCh("viewer", "--dag-group ", o.dagGroup, " needs >= 2 layers, ",
                                     o.modelFile, " has ", lodCount);
                return 1;
            }
            if (o.dagGroup >= dagGroupCount) {
                nl::core::log::errorCh("viewer", "--dag-group ", o.dagGroup, " out of range 0..",
                                     dagGroupCount - 1);
                return 1;
            }
            if (!renderer->setDagCut(o.dagGroup)) {
                nl::core::log::errorCh("viewer", "dag cut failed: ", renderer->lastError());
                return 1;
            }
            dagGroup = o.dagGroup;
        } else if (!renderer->setLodLevel(lodCount - 1)) {
            // 纯顶层：直接渲染最粗层（与 lod 模式同一条 uploadClusterMesh 路径）。
            nl::core::log::errorCh("viewer", "top level load failed: ", renderer->lastError());
            return 1;
        }
        lodLevel = lodCount - 1;
    } else if (lodMode) {
        if (o.lod >= lodCount) {
            nl::core::log::errorCh("viewer", "--lod ", o.lod, " out of range: ", o.modelFile,
                                 " has ", lodCount, " layers (0..", lodCount - 1, ")");
            return 1;
        }
        if (!renderer->setLodLevel(o.lod)) {
            nl::core::log::errorCh("viewer", "lod level ", o.lod, " load failed: ", renderer->lastError());
            return 1;
        }
        lodLevel = o.lod;
    }

    nl::viewer::ViewerCamera camera;
    camera.setAspect(static_cast<float>(extent.width) / static_cast<float>(extent.height));
    // M-A5.4：skin 模式资产尺度自适应——Fox.glb 等资产单位远大于 1m，固定缺省
    // 距离会把相机放进模型肚子里。未显式 --dist 时按 t=0 蒙皮输出半径取景，
    // max() 兜底保证 CesiumMan 级小资产维持既有 2.6 取景（基线不破）。
    float camDist = o.distance;
    if (o.mode == nl::core::ViewMode::Skin && !o.distSet) {
        camDist = std::max(camDist, renderer->info().skinRadius * 2.4f);
    } else if (o.mode == nl::core::ViewMode::Normal && !o.distSet) {
        // M-REF0 挂账回收：glb assetSphere 自适应取景（Scene::init 填球心/半径，
        // 后端 create 时拷进 info）。与 runScene/skin 同 2.4 系数；max() 兜底：
        // 小球资产（Suzanne r≈1.3 → 3.1 < 4.2）维持既有缺省取景。仅 Normal 模式
        // 生效——cluster/dag/rt 等 .nmesh 模式的 assetSphere 口径未拍板，显式
        // --dist 用例（现网全部 glb 基线卡）逐位零漂。
        const float* sph = renderer->info().assetSphere;
        if (sph[3] > 0.0f) camDist = std::max(camDist, sph[3] * 2.4f);
    }
    camera.setOrbit(o.yawDeg, o.pitchDeg, camDist);
    if (o.fovSet) {
        camera.setFovYDegrees(o.fovYDegrees);
        nl::core::log::infoCh("viewer", "fov set: ", o.fovYDegrees);
    }
    // M-REF0 挂账回收：轨道 pivot 落 asset 球心 XZ（模型不在原点时盯原点永远
    // 取不到景，ToyCar 类资产即此坑）。仅 Normal 无 --dist 无 --pivot 时生效，
    // 球心在原点附近（|x|,|z| ≤ 1e-4）不触发——缺省行为逐位兼容。
    if (o.mode == nl::core::ViewMode::Normal && !o.distSet && !o.pivotSet) {
        const float* sph = renderer->info().assetSphere;
        if (sph[3] > 0.0f &&
            (std::fabs(sph[0]) > 1e-4f || std::fabs(sph[2]) > 1e-4f)) {
            camera.setPivot(sph[0], sph[2]);
            nl::core::log::infoCh("viewer", "orbit pivot(auto): ", sph[0], ", ", sph[2]);
        }
    }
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
    // M-P4：走查场固定机位——场地 x∈[-13,17]、y∈[0,6.8]，OrbitCamera pivot 固定
    // 在原点，缺省 4.2 距离取不到景；scenario=1 且未显式给 --dist 时摆侧视机位
    // （yaw 0 = 从 +z 看向原点的正面视角，pitch 28° 俯视全场）。
    if (o.physicsDebug && o.physicsScenario == 1 && !o.distSet) {
        camera.setOrbit(0.0f, 35.0f, 19.0f);
    }
    // 效果对齐：1:1 复刻官方 UserCamera.fitViewToScene()（GltfSVApp.js:2512-2550）。
    // 必须放在所有 setOrbit/setPivot 之后——否则会被轨道位姿覆盖。
    // 官方用 AABB 最长边 + yfov=45° + xfov=yfov*aspect（线性相乘，官方原样），
    // eye = bboxCenter + (0,0,distance)、look 向 -Z；orbit 相机 0.45 下限无法表达。
    // ViewerCamera 没有 setDirect，直接给它的 orbit 源相机下 direct 位姿。
    if (o.camOfficial) {
        const float* mn = renderer->info().assetBoundsMin;
        const float* mx = renderer->info().assetBoundsMax;
        const float sx = mx[0] - mn[0], sy = mx[1] - mn[1], sz = mx[2] - mn[2];
        const float maxAxis = std::max(sx, std::max(sy, sz));
        if (maxAxis > 0.0f) {
            constexpr float kPiF = 3.14159265358979323846f;
            const float yfov = 45.0f * kPiF / 180.0f;
            const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
            const float xfov = yfov * aspect;   // 官方 xfov 口径：乘而非 atan 反算
            const float dist = std::max(maxAxis * 0.5f / std::tan(yfov * 0.5f),
                                        maxAxis * 0.5f / std::tan(xfov * 0.5f));
            const float center[3] = {(mn[0] + mx[0]) * 0.5f,
                                     (mn[1] + mx[1]) * 0.5f,
                                     (mn[2] + mx[2]) * 0.5f};
            // 官方 UserCamera 原文口径（GltfSVApp.js:2437-2451 setRotation+setDistanceFromTarget）：
            // setRotation(0,0) → transform=单位阵 → lookDirection = -transform[8..10] = (0,0,-1)；
            // setDistanceFromTarget: pos = target - lookDirection*distance = target + (0,0,dist)。
            // 即官方缺省相机在 +Z 侧看向 -Z（ToyCar 车头朝 +Z，官方基准正是车头正对）。
            // 2026-11-28 勘误：此前改成 eye=center-(0,0,dist) 是把 yaw180 实验解读反了
            // ——官方渲染能看到车头白大灯（gt-toycar-wide），+Z 侧才是官方方位。
            const float eye[3] = {center[0], center[1], center[2] + dist};
            const float diag = std::sqrt(sx * sx + sy * sy + sz * sz);
            const float longest = 10.0f * diag;
            const float zFar = dist + longest * 0.6f;
            const float zNear = std::max(dist - longest * 0.6f, zFar / 10000.0f);
            const float up[3] = {0.0f, 1.0f, 0.0f};
            camera.setFovYDegrees(45.0f);   // ViewerCamera::projectionYScale 口径同步
            camera.orbitCam.setDirect(eye, center, up, yfov, zNear, zFar);
            nl::core::log::infoCh("viewer", "official camera: dist=", dist,
                                  " center=", center[0], ",", center[1], ",", center[2],
                                  " near=", zNear, " far=", zFar);
        }
    }
    // 效果对齐：--cam-direct 直给机位（glb 内嵌相机复原；放在 orbit/camOfficial
    // 之后保证最终位姿生效）。near/far 沿视线外推（官方 ToyCar glb 口径
    // znear=0.001/zfar=2 属资产局部，此处按 eye→target 距离比例给）。
    if (o.camDirectSet) {
        constexpr float kPiF = 3.14159265358979323846f;
        const float yfov = o.camDirect[6] * kPiF / 180.0f;
        const float eye[3] = {o.camDirect[0], o.camDirect[1], o.camDirect[2]};
        const float ctr[3] = {o.camDirect[3], o.camDirect[4], o.camDirect[5]};
        const float dx = ctr[0] - eye[0], dy = ctr[1] - eye[1], dz = ctr[2] - eye[2];
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float zNear = std::max(d * 1e-4f, 1e-6f);
        const float zFar = d * 100.0f;
        const float up[3] = {0.0f, 1.0f, 0.0f};   // glTF 相机无额外 roll 时 worldUp 正交化即可
        camera.setFovYDegrees(o.camDirect[6]);
        camera.orbitCam.setDirect(eye, ctr, up, yfov, zNear, zFar);
        nl::core::log::infoCh("viewer", "direct camera: eye=", eye[0], ",", eye[1], ",", eye[2],
                              " target=", ctr[0], ",", ctr[1], ",", ctr[2],
                              " fov=", o.camDirect[6]);
    }
    // P8 M-CAM b-segment：加载可选轨迹并按 CLI 选择相机模式（orbit 缺省 = 零回归）
    if (!o.cameraTrack.empty()) {
        if (!camera.loadTrack(o.cameraTrack.c_str()))
            nl::core::log::warnCh("viewer", "camera track load failed: ", o.cameraTrack);
        else
            // M-CAM5：加载成功日志锚（cam-3b 卡 expectLog 事实源）。
            nl::core::log::infoCh("viewer", "camera track loaded: ",
                                camera.cine.keyframeCount(), " keyframes, duration=",
                                camera.cine.duration(), "s");
    }
    {
        nl::viewer::CameraMode m = nl::viewer::CameraMode::Orbit;
        if (o.cameraMode == "free")       m = nl::viewer::CameraMode::Free;
        else if (o.cameraMode == "chase") m = nl::viewer::CameraMode::Chase;
        else if (o.cameraMode == "track" || !o.cameraTrack.empty()) m = nl::viewer::CameraMode::Track;
        if (m != nl::viewer::CameraMode::Orbit) camera.setMode(m);
    }
    bool cullBack = o.cullBack;
    // M6.2：Hi-Z 遮蔽剔除总开关（HUD checkbox 双向；缺省开 = M6.1 行为不变）。
    bool hizEnabled = o.hizOn;
    bool hudEnabled = o.hudEnabled;   // M-C2：hud.show cvar 运行时改写（o 是 const）
    // M1.3：cluster 模式缺省看簇色。M2.3：lod 模式缺省 normal（几何不连续最刺眼），
    // 显式 --shading 则听用户的——注意 lod 也是 cluster 场景，必须在 cluster 缺省
    // 之后再判，否则显式 --shading normal 会被 4=cluster 静默吞掉。
    // M-NG0：显式 --shading 优先（与 lod/dagTop 同口径）。城市几何搬进虚拟几何后
    // 必须能开 pbr 材质解析（psMatResolve + materialTable -> tier 立面贴图）；
    // 此前 cull/cluster 恒吞成 4=簇色，连 --shading pbr 也被静默丢弃。
    // 缺省仍 4：既有 cluster/cull 用例要么不给 --shading、要么显式给 cluster/4
    // （实测 example/cases.json 全量核对过），基线逐字节不动。
    int shading = (cluster || cullMode) ? (o.shadingSet ? o.shading : 4) : o.shading;
    if (lodMode) shading = o.shadingSet ? o.shading : 1;
    // M3.2：dag-top 同 lod 模式缺省 normal（父子衔接的几何不连续最刺眼），
    // 显式 --shading 则听用户的。
    if (dagTop) shading = o.shadingSet ? o.shading : 1;
    bool wireframe = o.wireframe;
    // M-AA1.5：效果开关热切换局部镜像（`o` 为 const——热键翻局部、fp 读局部；
    // 初始化自 --flag，进场值与 CLI 口径一致。TAA 例外：renderer 侧 off→on
    // 边沿自动置 taaReset_，其余纯翻转无 history 耦合）。
    bool taaOn       = o.taaEnable;
    bool bloomOn     = o.bloomEnable;
    bool gtaoOn      = o.gtao;
    bool ssrOn       = o.ssr;
    bool godraysOn   = o.godraysEnable;
    bool iblOn       = o.iblEnable;
    bool mirrorOn    = o.mirrorEnable;
    // M10.0：probe-place 探针参数（HUD 滑条双向；FrameParams 缺省值已在 renderer.hpp）。
    // M14C1：初值从 --probe-base-res 来（缺省 16）。
    int probeBaseRes = o.probeBaseRes;
    float probeNormalOffset = 0.10f;
    float probeDotSize = 3.0f;
    // M10.2：viz 三态（Q13-3）——默认关（M10.1 probe-viz 点色保形），--probe-gather
    // 或 HUD checkbox 开；probe-place 模式恒 false。
    // M10.3：--mode probe = 完整链路一等模式，恒 gather 态（无点叠加）。
    bool probeGatherMode = (o.mode == nl::core::ViewMode::ProbeViz) && o.probeGather;
    // M14C1：probe-adaptive 与 probe 全同语义（恒 gather + probe 滑条族 +
    // --sky-bg），差异在 drawProbeFrame 的 Mark/Spawn 分支与网格减半。
    const bool isProbeFull = (o.mode == nl::core::ViewMode::Probe) ||
                             (o.mode == nl::core::ViewMode::ProbeAdaptive);
    // S12 M12.0：filter 复用 probe 完整链路（velocity prepass + place + trace +
    // gather），恒 gather 态；差异只在 drawProbeGather 内插入一次时域累积 pass。
    const bool isFilter = (o.mode == nl::core::ViewMode::Filter);
    // M10.3（Q14-3 全调参面）：cascade 阈值 local（HUD 滑条写回后回填）。
    float probeLevels[3] = {3.0f, 5.0f, 7.0f};
    bool  probeSkyBgLocal = o.skyBg;
    // S12 M12.0：时域参数 local（HUD 双向，同 probeSkyBgLocal 口径）。
    float temporalAlphaLocal = o.temporalAlpha;
    int   temporalHistoryMaxLocal = o.temporalHistoryMax;
    bool  temporalEnableLocal = o.temporalEnable;
    // S12 M12.2：三层开关 + 拒绝阈值全部走 HUD 双向 local（面板默认关时值不变）。
    bool  filterSpatialLocal = o.filterSpatial;
    bool  filterRejectLocal = o.filterReject;
    float rejectThresholdLocal = o.rejectThreshold;
    // GIV2b（判定 1=A）：并轨 + lumDelta 旗标直传（无 HUD 面板，验收卡用）。
    bool  filterSyncLocal = o.filterSync;
    float filterLumSigmaLocal = o.filterLumSigma;

    const auto st = nl::renderer::status();
    const auto& info = renderer->info();
    nl::core::log::infoCh("viewer", "backend: ", st.backend, " | ", info.adapterName);
    nl::core::log::infoCh("viewer", "debug layer: ", info.debugLayer,
                        " | active=", info.debugLayerActive ? "yes" : "no");
    const std::string lodLine = lodMode
        ? " | lod layers: " + std::to_string(lodCount) + " (level " + std::to_string(lodLevel) + ")"
        : std::string();
    // M3.2：dag-top 日志自证顶层/下钻状态（不写进 HUD 的话至少日志有据可查）。
    std::string dagLine;
    if (dagTop) {
        dagLine = " | dag layers: " + std::to_string(lodCount) + " (top "
                + std::to_string(lodCount - 1) + ")";
        dagLine += dagGroup >= 0
            ? " | drill g" + std::to_string(dagGroup) + " (" + std::to_string(dagGroupCount) + " groups)"
            : " | no drill (" + std::to_string(dagGroupCount) + " groups available)";
    }
    nl::core::log::infoCh("viewer", "mode: ", nl::core::modeName(o.mode),
                        " | HUD: ", hudOn ? "on" : "off",
                        " | shading: ", shadingName(shading), wireframe ? " | wireframe" : "",
                        lodLine, dagLine,
                        " | case: drag=orbit, wheel=zoom, C=culling, V=wire, N=shading, R=reset, T=taa, B=bloom, G=gtao, S=ssr, H=godrays, I=ibl, M=mirror, SPACE=clear, F12=PNG");

    if (o.screenshot) {
        std::string err;
        if (!prepareScreenshotDirs(o.screenshotPath, err)) {
            nl::core::log::errorCh("viewer", err);
            return 1;
        }
        nl::core::log::infoCh("viewer", "screenshot mode: ", o.frames, " frames -> ",
                            std::filesystem::absolute(o.screenshotPath).string(),
                            " | cull=", cullBack ? "back" : "none",
                            " | hud=", hudOn ? "on" : "off");
    }

    // ---- M-C1 控制台注册表 + M-C2 真参数（cam.*/hud.* onChanged 打进相机/HUD）----
    // 预执行命令行（结果留在控制台日志 = 截图证据）。
    // M-GL1：GameClock 与 game.* 命令必须在 console-exec 之前注册（预执行行才找得到）。
    nl::core::GameClock gameClock;   // 双帧模型：渲染帧喂 realDt，逻辑帧 60Hz 消费
    // M-UI0：UiSink 装配提前到脚本装载之前——Entry（装载期）就会调
    // Ui.SetEventCallback/LoadDocument，循环内现绑 = Entry 时 rc 1 未绑（首轮验收实测）。
    ViewerRmlUiSink rmlUiSink;
    rmlUiSink.renderer = renderer.get();
    nl::script::uiSetSink(o.rmluiDemo ? &rmlUiSink : nullptr);   // M-UI0：未开 = 解绑
    // ---- M-SC8：脚本宿主装载（--script，normal 模式 physics 训练场）----
    // 复制精简自 runScene 的 M-GL4 块（scene 模式脚本链是已验收冻结面，不改一行）。
    // 绑定链差异（拍板 Q-SC8-1 A' + Q-SC8-2 A）：
    //   - driveSetScene(&physicsScene)：载具域目标 = 本模式训练场（仅 scenario 2
    //     绑；其它 scenario 脚本调 Physics.* 得 kPhyNoScene 即正确语义）；
    //   - timeSetClock(&gameClock)：Time 导出同 scene 模式；
    //   - ecsSetWorld / cameraSetSource **不绑**（runNormal 无 ECS World 与
    //     ViewerCamera；脚本调 Ecs.*/Camera.* 得 NoWorld/NoSource = 不隐式建表
    //     拍板同构的正确语义）。
    // OnTick 驱动 = 下方 Physics tick 组 lambda 内 step 之前（与 runScene 组序
    // PrePhysics scriptTick → Physics step 同语义：OnTick 写输入，当帧 step 消费）。
    std::unique_ptr<nl::script::Vm> scriptVmNormal;
    bool scriptLoaded = false;
    if (!o.scriptProject.empty()) {
        namespace fs = std::filesystem;
        const fs::path proj = o.scriptProject;
        const fs::path buildDir = proj / "bin" / "Debug" / "net8.0";
        // 产物定位（nl-script 工具同款 glob 口径，runScene 同源）：runtimeconfig
        // 唯一，dll 名按 AssemblyName（= runtimeconfig 名）。
        fs::path rtc, dll;
        if (fs::is_directory(buildDir)) {
            for (const auto& e : fs::directory_iterator(buildDir)) {
                const std::string n = e.path().filename().string();
                if (n.size() >= 19 && n.rfind(".runtimeconfig.json") == n.size() - 19)
                    rtc = e.path();
            }
            if (!rtc.empty()) {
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
        scriptVmNormal = nl::script::Vm::create(fs::absolute(rtc).string(), &vr);
        if (!scriptVmNormal) {
            nl::core::log::errorCh("viewer", "script: Vm::create failed: ", vr.message);
            return 1;
        }
        const auto ir = nl::script::ScriptHost::get().init(
            scriptVmNormal.get(), fs::absolute(o.scriptBootstrap).string());
        if (!ir.ok) {
            nl::core::log::errorCh("viewer", "script: ScriptHost init failed: ", ir.message);
            return 1;
        }
        // typeName 缺省推导（runScene 同款双锚约定）：类名 = 工程目录名首字母
        // 大写 + "Script"；程序集名 = rtc 文件名去 ".runtimeconfig.json"（19 字符）。
        std::string dirStem = proj.filename().string();
        if (!dirStem.empty())
            dirStem[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(dirStem[0])));
        const std::string asmName = rtc.filename().string().substr(0, rtc.filename().string().size() - 19);
        const std::string typeName = o.scriptType.empty()
            ? ("NlScript.Examples." + dirStem + "Script, " + asmName) : o.scriptType;
        nl::script::timeSetClock(&gameClock);
        if (o.physicsDebug && o.physicsScenario == 2)
            nl::script::driveSetScene(&physicsScene);
        // M-PQ1：live 查询注入（scenario 2 训练场 + 脚本同时启用时，脚本 query*
        // 走现役 DebugScene 而非静态夹具）。scriptQueryLive 声明在 physicsScene
        // 之后（析构先于它，S15 纪律）；收尾解绑在 driveSetScene(nullptr) 旁。
        if (o.physicsDebug && o.physicsScenario == 2) {
            std::string pqErr;
            if (scriptQueryLive.attach(physicsScene.queryHost(), &pqErr)) {
                nl::script::querySetScene(&scriptQueryLive);
                nl::core::log::infoCh("viewer", "script: querySetScene -> live DebugScene (M-PQ1)");
            } else {
                nl::core::log::warnCh("viewer", "script: live query attach failed: ", pqErr);
            }
        }
        const auto lr2 = nl::script::ScriptHost::get().loadScript(
            fs::absolute(dll).string(), typeName);
        if (!lr2.ok) {
            nl::core::log::errorCh("viewer", "script: loadScript failed: ", lr2.message);
            return 1;
        }
        scriptLoaded = true;
        nl::core::log::infoCh("viewer", "script: loaded ", dll.string(), " type=", typeName,
                            " (normal-mode OnTick in Physics tick group)");
    }
    // P8 M-SC10：属性面板帧外持久 State（runScene 同款拷入/拷回纪律）。
    nl::renderer::PropPanel propPanel;
    nl::renderer::PropPanel::State propPanelState{};
    std::uint32_t propPanelBuiltGen = 0;
    // P8 M-GL5：物理调试 step 挂 Physics 组（TickGroup 注册制，组序契约见
    // tick_groups.hpp）。M-GL2 之前是 tick lambda 内联判断，现迁移为按组注册——
    // 行为逐位一致（本模式只注册 Physics 组，空组 runTick 时跳过）。
    if (o.physicsDebug) {
        gameClock.scheduler().set(nl::core::TickGroup::Physics,
                                  [&](double dt, std::uint64_t tick) {
            // M-SC8：scriptTick 先行（OnTick 写四输入）→ 注册方 step 当帧消费
            //（Q-SC8-2 A；runScene 组序 PrePhysics scriptTick → Physics step 同语义）。
            if (scriptLoaded) {
                const auto sr = nl::script::ScriptHost::get().scriptTick(dt);
                if (!sr.ok)
                    nl::core::log::errorCh("viewer", "script: ", sr.message);
            }
            // NET M-NET2：client 不 step 物理（幽灵位走快照插值，场景全静态）；
            // 非 net 路径与 server 路径行为与既有逐位一致。
            if (!netClientMode) {
                physicsScene.step(1.0 / 60.0);   // M-P3：Jolt 固定步长
            }
            if (netServerMode) {
                netServerLogicTick(tick);   // 快照广播 + auth 日志（step 之后同 tick）
            }
        });
    }
    const auto syncCameraToCVar = registerViewerConsole(&camera, &hudEnabled, window.nativeHandle());
    edEmbed.bindCamera(&camera);   // M-E3：相机 RPC handler（normal 模式）
    edEmbed.bindScene(nullptr);           // M-E4d：model 模式（无实例表，getState 返回 mode=model）
    edEmbed.bindMaterials(o.modelFile.c_str());   // M-E5：材质查询（model 模式 .nmesh NSUB 表）
    // M-TOOL1：粒子调参 RPC（编辑器 Particle Tuner 面板；renderer 已建，late-bind editRenderer）
    edEmbed.bindParticles(renderer.get());
    // M-D3: drive CVars + gates. Registered BEFORE --console-exec so
    // "vehicle.throttleScale 0.5" / "vehicle.debug true" work at startup.
    bool driveHudOn = o.driveHud;
    const VehicleCVars vehicleCVars = registerVehicleConsole(&driveHudOn);
    const bool driveEnabled = o.physicsDebug && o.physicsScenario == 2;
    // P8 M-S2：audio.* 调试 CVar（audio.volume/debug/solo/freeze + audio.dump）。
    nl::audio::registerAudioConsole(nl::core::console::Console::get());
    registerGameConsole(&gameClock);   // P8 M-GL1：game.pause / game.timeScale / game.status
    for (const auto& line : o.consoleExecLines) {
        const auto r = nl::core::console::Console::get().exec(line);
        // M-GL5：对齐 runScene——命令输出也进日志（否则 runNormal 模式下
        // game.tickgroups 等查询命令的验收锚落不了盘）。
        if (r.ok()) {
            nl::core::log::infoCh("viewer", "console exec [0] ", line, " -> ", r.output);
        } else {
            nl::core::log::errorCh("viewer", "console exec [", r.exitCode(), "] ", line, " -> ", r.output);
        }
    }
    bool consoleOpen = o.consoleOpen;
    if (consoleOpen && !hudEnabled)
        nl::core::log::warnCh("viewer", "console requested but HUD is off; add --hud to see it");
    bool hudWantsKeyboard = false;  // 上一帧控制台输入行是否在打字（屏蔽游戏热键）

    using clock = std::chrono::steady_clock;
    auto last = clock::now();
    double skinTime = 0.0;   // M-A5：skin 模式动画时间（--anim-time 固定 / 实时累加）
    std::uint64_t frame = 0;
    int colorIndex = o.color;
    int screenshotsSaved = 0;
    bool failed = false;
    bool hudWantsMouse = false;   // 上一帧 HUD 是否占着鼠标（避免拖面板时转相机）
    float frameHistory[120] = {};
    int frameHistoryCount = 0;
    float gpuHistory[120] = {};    // M0.6：GPU ms 曲线（renderFrame 后由 renderer 写回值追加）
    int gpuHistoryCount = 0;
    float cullHistory[120] = {};   // M4.2：cull pass GPU ms 曲线（同上，renderer 写回值追加）
    int cullHistoryCount = 0;
    const std::uint64_t resizeFrame =
        (o.resize && o.frames > 2) ? std::max<std::uint64_t>(2, o.frames / 2) : 0;
    // M4.2：截图模式的 CPU 帧耗时机械证据（60fps 验收判据 = avg/max 均 ≤16.6ms）。
    // 只进日志不进画面，任何 PNG 基线不受影响。截图模式无 16ms 节流 sleep，
    // 测的是纯渲染吞吐上限（无节流都能 ≤16.6ms，节流后必然稳 60fps）。
    double dtSumMs = 0.0;
    double dtMaxMs = 0.0;
    // M6.2：整帧 GPU 时间累计（DeviceInfo.lastGpuMs 每帧由 backend poll 更新）。
    double gpuMsSum = 0.0;
    std::uint64_t gpuMsFrames = 0;

    // ---- P8 M-I2：input-hud 注入管线（唯一新增的输入通路；单消费者铁律——
    // 绝不调 updateFromWindow，现有热键/ImGui 键盘通道零触碰）。注入来源两个：
    // ① 面板 checkbox（HudFrame 每帧新建，请求态持久在本局部数组，renderFrame
    // 后读回写回值）；② --input-demo 帧序号脚本（确定性截图）。
    // 帧节奏 = feed 边沿 -> map.update -> 快照 -> endFrame。
    nl::core::InputState inputState;
    nl::core::ActionMap drivingMap;
    const nl::core::DrivingActions dActs = nl::core::buildDrivingActionMap(drivingMap);
    drivingMap.setActive(dActs.uiSet, true);   // 面板要演示 pause 动作，出厂关的 ui 组显式开
    // 注入请求持久态（W/A/S/D/Space/Esc/LMB + ui 组开关期望值；与 hud.inputDebug.req* 双向同步）
    bool reqState[7] = {};
    bool reqUiSetActive = true;
    bool prevReq[7] = {};      // 上一帧实际按下的态（边沿转换用）
    // demo 脚本已按下的键（脚本只 press 不 release；W/D/Space/Esc 持续到退出）
    bool demoHeld[4] = {};
    // NET M-NET2：本帧合成驾驶输入（drive 注入块写入；client 每帧上送服务器）。
    nl::physics::DriveInputState netDriveInput;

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
        syncCameraToCVar();   // M-C2：相机实际值回写 cam.fov/cam.dist（滚轮 zoom / reset 后不陈旧）
        // M-C1：` 边沿切换控制台；ESC 开着控制台时先收控制台，再退出
        if (window.keyPressed(nl::core::Key::Grave)) {
            consoleOpen = !consoleOpen;
            nl::core::log::infoCh("viewer", "console -> ", consoleOpen ? "open" : "closed");
        }
        if (window.keyPressed(nl::core::Key::F10)) {   // M-I3：指针锁定切换（Esc=退出约定让位，§7.3 留痕）
            const bool nowCap = !window.mouseCaptured();
            window.setMouseCaptured(nowCap);
            nl::core::log::infoCh("viewer", "mouse capture -> ", nowCap ? "on (F10)" : "off (F10)");
        }
        if (window.keyPressed(nl::core::Key::Escape)) {
            if (consoleOpen) {
                consoleOpen = false;
                nl::core::log::infoCh("viewer", "console -> closed (ESC)");
            } else {
                nl::core::log::infoCh("viewer", "ESC -> exit");
                break;
            }
        }
        // 控制台输入行持焦时屏蔽游戏热键（防把 cvar 值当热键吞掉）
        if (hudWantsKeyboard) {
            window.keyPressed(nl::core::Key::Space);   // 排干边沿
            window.keyPressed(nl::core::Key::C);
            window.keyPressed(nl::core::Key::V);
            window.keyPressed(nl::core::Key::N);
            window.keyPressed(nl::core::Key::R);
            window.keyPressed(nl::core::Key::T);   // M-AA1.5：效果开关热切换同排干（防控制台打字吞边沿）
            window.keyPressed(nl::core::Key::B);
            window.keyPressed(nl::core::Key::G);
            window.keyPressed(nl::core::Key::S);
            window.keyPressed(nl::core::Key::H);
            window.keyPressed(nl::core::Key::I);
            window.keyPressed(nl::core::Key::M);
        } else {
            if (window.keyPressed(nl::core::Key::Space)) {
                colorIndex = (colorIndex + 1) % kColorCount;
                nl::core::log::infoCh("viewer", "clear color -> ", colorIndex);
            }
            if (window.keyPressed(nl::core::Key::C)) {
                cullBack = !cullBack;
                nl::core::log::infoCh("viewer", "back-face culling -> ", cullBack ? "on" : "off (inner wall visible)");
            }
            if (window.keyPressed(nl::core::Key::V)) {   // M0.8：线框开关
                wireframe = !wireframe;
                nl::core::log::infoCh("viewer", "wireframe -> ", wireframe ? "on" : "off");
            }
            if (window.keyPressed(nl::core::Key::N)) {   // M0.8：循环切调试着色模式
                // cluster/cull 场景循环 0..5（pbr/toon 只在 psMain 的 SPIR-V 里有意义，
                // toon 不进循环；pbr 可达与 HUD combo 同级别的宽松）；
                // normal 场景循环 0..3（4=cluster 需要 CLUSTERCOLOR 属性）。
                const int cycleCount = (cluster || cullMode) ? (kShadingCount - 1) : 4;
                shading = (shading + 1) % cycleCount;
                nl::core::log::infoCh("viewer", "shading -> ", shadingName(shading));
            }
            if (window.keyPressed(nl::core::Key::R)) {
                camera.reset();
                nl::core::log::infoCh("viewer", "camera reset");
            }
            if (window.keyPressed(nl::core::Key::T)) {   // M-AA1.5：TAA 热切换（A/B 目检）
                taaOn = !taaOn;
                nl::core::log::infoCh("viewer", "taa -> ", taaOn ? "on (reset frame next)" : "off");
            }
            // M-AA1.5：效果开关热切换全家桶——全部走 FrameParams 逐帧通道
            //（fp.x 同款翻转），无懒建资源耦合，off→on 即时生效；
            // TAA 例外（renderer 侧 off→on 边沿自动置 taaReset_）。
            if (window.keyPressed(nl::core::Key::B)) {
                bloomOn = !bloomOn;
                nl::core::log::infoCh("viewer", "bloom -> ", bloomOn ? "on" : "off");
            }
            if (window.keyPressed(nl::core::Key::G)) {
                gtaoOn = !gtaoOn;
                nl::core::log::infoCh("viewer", "gtao -> ", gtaoOn ? "on" : "off");
            }
            if (window.keyPressed(nl::core::Key::S)) {
                ssrOn = !ssrOn;
                nl::core::log::infoCh("viewer", "ssr -> ", ssrOn ? "on" : "off",
                                      o.water ? " (note: --water 仍拉起 SSR 复合)" : "");
            }
            if (window.keyPressed(nl::core::Key::H)) {
                godraysOn = !godraysOn;
                nl::core::log::infoCh("viewer", "godrays -> ", godraysOn ? "on" : "off");
            }
            if (window.keyPressed(nl::core::Key::I)) {
                iblOn = !iblOn;
                nl::core::log::infoCh("viewer", "ibl -> ", iblOn ? "on" : "off");
            }
            if (window.keyPressed(nl::core::Key::M)) {
                mirrorOn = !mirrorOn;
                nl::core::log::infoCh("viewer", "mirror -> ", mirrorOn ? "on" : "off");
            }
        }
        float dx = 0.0f, dy = 0.0f, scroll = 0.0f, mouseX = 0.0f, mouseY = 0.0f;
        window.consumeMouse(dx, dy, scroll);
        window.mousePosition(mouseX, mouseY);
        if (!hudWantsMouse) {
            if (window.leftButtonDown() && (dx != 0.0f || dy != 0.0f)) camera.orbit(dx, dy);
            if (scroll != 0.0f) camera.zoom(scroll);
        }
        // M11.3：快速移动压力测试——每帧自动 yaw 旋转（--orbit-speed 度/帧），
        // 与 --screenshot-seq 组合产出移动中的 atlas 时域序列（无窗口输入依赖）。
        if (o.orbitSpeed != 0.0f) camera.orbit(o.orbitSpeed, 0.0f);
        // M13.2（S13）：LOD 切换压力测试——每帧 dist 线性增量（正拉远/负拉近），
        // camera clamp（0.45..500）钳住后恒定；与 --screenshot-seq 组合产出
        // 拉远/拉近全程的 cut 切换序列（S5 屏幕误差随距离穿越 → DAG 层切换）。
        if (o.orbitDistSpeed != 0.0f) camera.setDistance(camera.distance() + o.orbitDistSpeed);
        // P8 M-CAM b-segment：喂玩法相机输入（orbit 模式 orbit() 已吃 dx/dy，lookPx 在其下被忽略；
        // 控制台/面板占输入时清空，避免打字或拖 HUD 时相机乱动）。
        {
            const bool camBlocked = hudWantsMouse || hudWantsKeyboard || consoleOpen;
            if (o.freeDemo) {
                // M-CAM5：帧序号确定性自由飞行脚本（同 --drive-demo / --input-demo
                // 注入管线先例：同一输入消费面，帧序号驱动无窗口依赖）。
                // Free look 增量走 FreeDrive.lookPx（弧度换算单点
                // CameraDirector::kLookRadiansPerPixel = 0.005 rad/px）。
                // 前飞 f2..11（约 1.5 单位贴近主体）→ 右扫视 f15..35（8px/帧 ≈ 46°）
                // → 左扫回 f40..60 → 抬头 f65..80（-4px/帧 ≈ 17°）→ 低头回 f85..100。
                // 对称往返：末帧朝向 ≈ 初始朝向（主体在景内），扫视过程留在逐帧确定性里。
                nl::core::FreeDrive fd{};
                fd.move[2]    = (frame >= 2 && frame < 11) ? 1.0f : 0.0f;   // W 前飞
                fd.lookPx[0]  = (frame >= 15 && frame < 35) ? 8.0f : 0.0f;  // 右扫
                fd.lookPx[0] += (frame >= 40 && frame < 60) ? -8.0f : 0.0f; // 左扫回
                fd.lookPx[1]  = (frame >= 65 && frame < 80) ? -4.0f : 0.0f; // 抬头
                fd.lookPx[1] += (frame >= 85 && frame < 100) ? 4.0f : 0.0f; // 低头回
                camera.freeInput = fd;
                camera.lookPx[0] = 0.0f; camera.lookPx[1] = 0.0f;
                camera.camToggleEdge = false;
            } else if (camBlocked) {
                camera.lookPx[0] = 0.0f; camera.lookPx[1] = 0.0f;
                camera.freeInput = nl::core::FreeDrive{};
            } else {
                camera.lookPx[0] = dx; camera.lookPx[1] = dy;
                nl::core::FreeDrive fd{};
                fd.move[2] = (window.rawKeyDown(87) ? 1.0f : 0.0f) - (window.rawKeyDown(83) ? 1.0f : 0.0f); // W/S
                fd.move[0] = (window.rawKeyDown(68) ? 1.0f : 0.0f) - (window.rawKeyDown(65) ? 1.0f : 0.0f); // D/A
                fd.move[1] = (window.rawKeyDown(32) ? 1.0f : 0.0f) - (window.rawKeyDown(341) ? 1.0f : 0.0f); // Space/LCtrl
                fd.boost   = window.rawKeyDown(340) != 0;  // LeftShift
                camera.freeInput = fd;
            }
            camera.camToggleEdge = !camBlocked && window.keyPressed(nl::core::Key::T);
        }

        const char* capturePath = nullptr;
        std::string manualPath;
        std::string beforePath;
        std::string seqPath;
        if (window.keyPressed(nl::core::Key::F12)) {
            manualPath = "docs/screenshots/m0.5-" + std::string(st.backend) + "-manual.png";
            std::string err;
            if (prepareScreenshotDirs(manualPath, err)) capturePath = manualPath.c_str();
        }
        // resize 回归：缩放前先存一张，最后一帧再存一张，前后对比不黑屏
        if (o.screenshot && resizeFrame != 0 && frame + 1 == resizeFrame) {
            beforePath = o.screenshotPath + ".before.png";
            capturePath = beforePath.c_str();
        }
        if (o.screenshot && frame + 1 == static_cast<std::uint64_t>(o.frames)) {
            capturePath = o.screenshotPath.c_str();
        }
        // M11.3：逐帧序列截图（--screenshot-seq <dir>，与 --screenshot 同用截图
        // 模式主循环；优先级高于末帧单图，目录沿用 prepareScreenshotDirs 创建）。
        if (!o.screenshotSeqDir.empty()) {
            char name[512];
            std::snprintf(name, sizeof(name), "%s/f%05llu.png",
                          o.screenshotSeqDir.c_str(),
                          static_cast<unsigned long long>(frame + 1));
            seqPath = name;
            std::string seqErr;
            if (prepareScreenshotDirs(seqPath, seqErr)) capturePath = seqPath.c_str();
            else nl::core::log::errorCh("viewer", "screenshot-seq: ", seqErr);
        }
        nl::core::Extent resized{};
        if (window.consumeResize(resized) && resized.width > 0 && resized.height > 0) {
            renderer->resize({static_cast<std::uint32_t>(resized.width),
                              static_cast<std::uint32_t>(resized.height)});
            camera.setAspect(static_cast<float>(resized.width) / static_cast<float>(resized.height));
        }
        if (resizeFrame != 0 && frame + 1 == resizeFrame) {
            window.setSize(o.resizeWidth, o.resizeHeight);
            nl::core::log::infoCh("viewer", "resize case: request ", o.resizeWidth, "x", o.resizeHeight);
        }

        const auto now = clock::now();
        double dtMs = std::chrono::duration<double, std::milli>(now - last).count();
        last = now;
        // M-GL1：--fixed-dt 钉渲染帧 delta（GameClock 输入 + 帧统计同源）。
        // 不钉绝对时间——只保证「每帧喂多少」确定，暂停/倍速对拍才可逐字节复现。
        if (o.fixedDtMs > 0.0) dtMs = o.fixedDtMs;
        ++frame;
        nl::core::log::setLogFrame(frame); // M-LOG2 拍板 ①：日志行尾 #<帧号> 上下文
        if (o.screenshot) {
            dtSumMs += dtMs;
            if (dtMs > dtMaxMs) dtMaxMs = dtMs;
        }

        // ---- M-D3 (Q-D3-2 A): drive input injection --------------------------
        // Extends the M-I2 injection pipeline. viewer STILL never calls
        // updateFromWindow(): realtime keys use Window::rawKeyDown(), a pure
        // read-only glfwGetKey query that consumes NO event queue; --drive-demo
        // uses the very same feedKey path with a frame-indexed script so both
        // backends reproduce byte-identical screenshots. Render frame feeds
        // edges -> ActionMap::update -> Physics logic frame consumes.
        if (driveEnabled) {
            static bool driveHeld[5] = {};
            auto feedEdge = [&](int code, bool want, bool& held) {
                if (want != held) { inputState.feedKey(code, want); held = want; }
            };
            bool kw = false, ks = false, ka = false, kd = false, ksp = false;
            if (o.driveDemo) {
                // Deterministic script: accelerate -> steer -> brake into wall.
                kw  = frame >= 2 && frame < 210;
                kd  = frame >= 90 && frame < 150;
                ksp = frame >= 210;
            } else {
                kw  = window.rawKeyDown(GLFW_KEY_W);
                ks  = window.rawKeyDown(GLFW_KEY_S);
                ka  = window.rawKeyDown(GLFW_KEY_A);
                kd  = window.rawKeyDown(GLFW_KEY_D);
                ksp = window.rawKeyDown(GLFW_KEY_SPACE);
            }
            feedEdge(GLFW_KEY_W, kw, driveHeld[0]);
            feedEdge(GLFW_KEY_S, ks, driveHeld[1]);
            feedEdge(GLFW_KEY_A, ka, driveHeld[2]);
            feedEdge(GLFW_KEY_D, kd, driveHeld[3]);
            feedEdge(GLFW_KEY_SPACE, ksp, driveHeld[4]);
            drivingMap.update(inputState);
            const float thr = drivingMap.floatValue(dActs.throttle) *
                              static_cast<float>(vehicleCVars.throttleScale->value().f);
            const float str = drivingMap.floatValue(dActs.steer) *
                              static_cast<float>(vehicleCVars.steerScale->value().f);
            nl::physics::DriveInputState di;
            di.forward   = thr > 0.0f ? thr : 0.0f;
            di.brake     = thr < 0.0f ? -thr : 0.0f;
            di.right     = str;
            di.handBrake = drivingMap.boolValue(dActs.handbrake) ? 1.0f : 0.0f;
            physicsScene.setDriveInput(di);
            netDriveInput = di;   // NET M-NET2：client 侧同源输入上送快照用
            inputState.endFrame();
            // Q-D3-4 hook evidence: the Jolt-free POD really reaches the
            // camera-side ChassisState shape (no camera glue is installed).
            if (o.screenshot && frame == static_cast<std::uint64_t>(o.frames)) {
                const auto dsLog = physicsScene.driveState();
                nl::core::log::infoCh("viewer", "drive scene: speed=", dsLog.speed,
                                    " grounded=", dsLog.grounded,
                                    " wallHits=", dsLog.wallHits,
                                    " contacts=", dsLog.contactAdded, "/",
                                    dsLog.contactPersisted, "/", dsLog.contactRemoved,
                                    " fwd=", di.forward, " hb=", di.handBrake);
                const nl::physics::DriveChassisState dcs = physicsScene.chassisState();
                nl::core::ChassisState cs{};
                cs.pos[0] = dcs.pos[0]; cs.pos[1] = dcs.pos[1]; cs.pos[2] = dcs.pos[2];
                cs.yawDegrees = dcs.yawDegrees;
                cs.vel[0] = dcs.vel[0]; cs.vel[1] = dcs.vel[1]; cs.vel[2] = dcs.vel[2];
                cs.valid = dcs.valid;
                nl::core::log::infoCh("viewer", "drive hook: chassis valid=", cs.valid ? 1 : 0,
                                    " posZ=", cs.pos[2], " yawDeg=", cs.yawDegrees);
            }
        }

        // ---- NET M-NET2 client：输入上送 + 快照消费 + 幽灵位插值 -------------
        // 客户端零本地模拟：幽灵 slot 只被 teleportVehicle 摆位（场景不 step），
        // 相机仍走 orbit（两实例同视口），插值锚 = 最新 tick - interpDelayTicks（--interp-delay）。
        if (netClientMode) {
            netClientSess.pump();
            // M-NET3 异常路径：welcomed true->false 边沿 = server 断链（优雅关服或
            // 超时）-> 回收全部远端幽灵 + 日志锚；client 零本地模拟，继续跑不崩。
            if (netClientWasWelcomed && !netClientSess.welcomed()) {
                for (const auto& kv : netEntSlots) {
                    physicsScene.removeVehicle(kv.second);
                }
                netEntSlots.clear();
                nl::core::log::infoCh("net",
                    "client: server disconnected, ghosts removed, continuing locally");
            }
            netClientWasWelcomed = netClientSess.welcomed();
            nl::net::InputState nin;
            nin.forward   = netDriveInput.forward;
            nin.right     = netDriveInput.right;
            nin.brake     = netDriveInput.brake;
            nin.handBrake = netDriveInput.handBrake;
            netClientSess.sendInput(nin);
            // 新实体 -> 幽灵位（快照首包即建位；断链实体由 pump 内 forgetEntity 清桶，
            // 槽位 tombstone 不复用——最小闭环实体数 ≤ 会话上限，无泄漏面）。
            for (std::size_t k = 0; k < netClientSess.entityCount(); ++k) {
                const uint16_t ent = netClientSess.entityAt(k);
                bool known = false;
                for (const auto& p : netEntSlots) known = known || (p.first == ent);
                if (known) continue;
                const float sx = 4.0f + 4.0f * static_cast<float>(netEntSlots.size());
                const int slot = physicsScene.addVehicle(sx, 0.0f);
                if (slot < 0) {
                    nl::core::log::errorCh("net", "client: addVehicle failed for entity ", ent);
                    continue;
                }
                netEntSlots.push_back({ent, slot});
                nl::core::log::infoCh("net", "client: entity ", ent,
                                    " ghost slot=", slot,
                                    ent == netClientSess.localEntityId() ? " (self)" : "");
            }
            // EntityGone -> 幽灵槽位回收（tombstone，不压缩既有槽位编号）。
            for (std::size_t k = 0; k < netEntSlots.size();) {
                if (netClientSess.welcomed() && !netClientSess.hasEntity(netEntSlots[k].first)) {
                    physicsScene.removeVehicle(netEntSlots[k].second);
                    nl::core::log::infoCh("net", "client: entity ", netEntSlots[k].first, " gone");
                    netEntSlots.erase(netEntSlots.begin() + static_cast<long>(k));
                } else {
                    ++k;
                }
            }
            // 插值回看 + 幽灵摆位 + interp 证据行（floor tick 变更才记一行）。
            // 帧间相位 = 最新快照到达后经过的实时间 / tick 时长（上限 0.95 tick，
            // 不外推越过最新快照）——真正走 alpha 帧间插值，而非整点阶梯跳变。
            const double nowMs = std::chrono::duration<double, std::milli>(
                clock::now().time_since_epoch()).count();
            for (std::size_t k = 0; k < netClientSess.entityCount(); ++k) {
                const uint16_t ent = netClientSess.entityAt(k);
                const nl::net::InterpBuffer* lb = netClientSess.bufferOf(ent);
                if (!lb) continue;
                const uint32_t lt = lb->latestTick();
                uint32_t& seen = netLatestSeen[ent];
                if (seen != lt) {
                    seen = lt;
                    netArrivalMs[ent] = nowMs;
                }
            }
            for (const auto& kv : netEntSlots) {
                const nl::net::InterpBuffer* buf = netClientSess.bufferOf(kv.first);
                if (!buf) continue;
                const auto ar = netArrivalMs.find(kv.first);
                const float extra = ar != netArrivalMs.end()
                    ? static_cast<float>(std::min((nowMs - ar->second) / kNetTickMs, 0.95))
                    : 0.0f;
                nl::net::VehicleSnapshot out;
                float evalTick = 0.f;
                if (!buf->eval(interpDelayTicks, out, evalTick, extra)) continue;
                const float gp[3] = { out.px, out.py, out.pz };
                const float gq[4] = { out.qx, out.qy, out.qz, out.qw };
                physicsScene.teleportVehicle(kv.second, gp, gq);
                const uint32_t ft = static_cast<uint32_t>(std::floor(evalTick));
                const auto it = netLastLoggedTick.find(kv.first);
                if (it == netLastLoggedTick.end() || it->second != ft) {
                    netLastLoggedTick[kv.first] = ft;
                    char line[160];
                    std::snprintf(line, sizeof(line),
                                  "interp tick=%u ent=%u px=%.4f py=%.4f pz=%.4f",
                                  ft, kv.first, out.px, out.py, out.pz);
                    nl::core::log::infoCh("net", line);
                }
            }
        }

        // M-C1：键盘 / 文本事件泵——HUD 关着也必须排干（防 window 侧队列无限增长）。
        // 事件随帧丢弃（不跨帧缓存）：ImGui 的按键状态以「本帧按下与否」为准。
        nl::core::KeyEvent keyBuf[16];
        unsigned int textBuf[32];
        const std::size_t nKeys = window.consumeKeyEvents(keyBuf, 16);
        const std::size_t nChars = window.consumeTextChars(textBuf, 32);

        nl::renderer::FrameParams fp;
        // P8 M-CAM b-segment：每帧把车体回读（仅 drive scenario 有效）喂 Chase 相机，并推进玩法相机
        // （orbit 模式 update 内部直出，逐位零回归）。chassisState 在 scenario==2 才有有效车体。
        {
            nl::core::ChassisState chassisState{};
            if (driveEnabled) {
                const nl::physics::DriveChassisState dcs = physicsScene.chassisState();
                chassisState.pos[0] = dcs.pos[0]; chassisState.pos[1] = dcs.pos[1]; chassisState.pos[2] = dcs.pos[2];
                chassisState.yawDegrees = dcs.yawDegrees;
                chassisState.vel[0] = dcs.vel[0]; chassisState.vel[1] = dcs.vel[1]; chassisState.vel[2] = dcs.vel[2];
                chassisState.valid = dcs.valid;
            }
            camera.chassis = chassisState.valid ? &chassisState : nullptr;
            const float camDt = static_cast<float>(dtMs) * 0.001f;
            camera.update(camDt);
            // M-CAM5：末帧相机终态日志锚（free/chase/track 卡 expectLog 事实源，
            // 与 drive scene/drive hook 日志同族：真实终态反推，禁手写）。
            if (o.screenshot && frame == static_cast<std::uint64_t>(o.frames)) {
                float ce[3]; camera.eyePosition(ce);
                nl::core::log::infoCh("viewer", "cam final: mode=", camera.modeName(),
                                    " eye=", ce[0], "/", ce[1], "/", ce[2],
                                    " yaw=", camera.yawDegrees(),
                                    " pitch=", camera.pitchDegrees(),
                                    " lookAt=", camera.outRig.lookAt[0], "/",
                                    camera.outRig.lookAt[1], "/", camera.outRig.lookAt[2],
                                    " chaseYawDeg=", camera.chassis ? camera.chassis->yawDegrees : -1.0f,
                                    " chasePosZ=", camera.chassis ? camera.chassis->pos[2] : -1.0f);
            }
        }
        const auto vp = resolveViewProjection(camera, physicsScene);
        const auto model = camera.model();
        std::memcpy(fp.mvp, vp.m, sizeof(fp.mvp));
        // M-AA0：--taa 时注入相机 jitter（Carrot 口径 clip 空间平移 = 左乘
        // T(jx,jy,0) → 列主序 col3 直接加平移，NDC 偏移 = (2*ox/w, -2*oy/h) =
        // 屏幕偏移 ox/oy texel）。velocity 侧用 jittered 双帧矩阵在 shader 内
        // 差分，jitter 分量自然进入重投影（bevy 口径）。
        // M-AA1：序列 8 点 Halton(2,3) → R2 无限序列（Carrot
        // CameraBufferObject.cpp r2Sequence 同款：塑料数 g=1.32471795724474602596，
        // fract(0.5+a_i*frame)，逐帧不重复、无需取模）。
        if (taaOn) {   // M-AA1.5：热切换局部镜像（jitter 同帧生效）
            const float g  = 1.32471795724474602596f;
            const float a1 = 1.0f / g;
            const float a2 = 1.0f / (g * g);
            const float fn = static_cast<float>(frame);
            const float rx = std::fmod(0.5f + a1 * fn, 1.0f);
            const float ry = std::fmod(0.5f + a2 * fn, 1.0f);
            const float jx = (2.0f * (rx - 0.5f)) / float(o.width);
            const float jy = (-2.0f * (ry - 0.5f)) / float(o.height);
            fp.mvp[12] += jx;   // 列主序 col3.x（m[col*4+row]）
            fp.mvp[13] += jy;   // col3.y
        }
        std::memcpy(fp.model, model.m, sizeof(fp.model));
        // M-E1b.3 补链（2026-11-29 ToyCar 对齐）：runScene 7786 同源——普通
        // --model 渲染此前只在 vsm/rt/probe/dag 分支填 fp.eye，缺省 {0,0,4.2}
        // 直进 b1 → shader v=normalize(origin−worldPos) 全链歪（NdotV/掠射
        // fresnel/eho/sheen LUT）。无条件填真实相机位（runNormal 全模式生效）。
        {
            float eyeN[3];
            camera.eyePosition(eyeN);
            fp.eye[0] = eyeN[0]; fp.eye[1] = eyeN[1]; fp.eye[2] = eyeN[2];
        }
        // M-RT0：后向相机 mvp（--mirror 开才算；缺省关闭零开销）。
        if (mirrorOn) {   // M-AA1.5：M 键热切
            const auto mir = computeMirrorViewProjection(camera, camera.yawDegrees(),
                                                          camera.pitchDegrees(),
                                                          camera.distance(),
                                                          float(o.width) / float(o.height));
            std::memcpy(fp.mirrorMvp, mir.m, sizeof(fp.mirrorMvp));
            fp.mirrorEnable = true;
        }
        fp.cullBack = cullBack;
        fp.shading = shading;
        fp.wireframe = wireframe;
        // toon 穿插项：描边壳宽度（--outline 缺省 0 = 关；FrameParams 尾部字段，
        // Scene::draw 直画路径消费，其他模式不读）。
        fp.outlineWidth = o.outlineWidth;
        fp.outlineScreen = o.outlineScreen;
        fp.toonSoft = o.toonSoft;
        // M-ASG0：toon 三小项 + 阴影硬件 PCF（缺省值 = 旧行为，bytes 保形）
        fp.toonRamp = !o.toonRampFile.empty();
        fp.toonTint[0] = o.toonTint[0];
        fp.toonTint[1] = o.toonTint[1];
        fp.toonTint[2] = o.toonTint[2];
        fp.toonTintStrength = o.toonTintStrength;
        fp.outlineColor[0] = o.outlineColor[0];
        fp.outlineColor[1] = o.outlineColor[1];
        fp.outlineColor[2] = o.outlineColor[2];
        fp.shadowHw = o.shadowHw;
        fp.gtao = gtaoOn;   // M-ASG2：GTAO（缺省关零扰动；G 键热切）
        fp.gtaoRadius = o.gtaoRadius;   // M-ASG2：AO 世界半径
        // M-GIV0：froxel 体积雾（缺省 density=0 关零扰动；两处 fp 填充点同步）
        fp.froxeDensity = o.froxeDensity;
        fp.froxeHeight = o.froxeHeight;
        fp.froxeFar = o.froxeFar;
        fp.froxePhase = o.froxePhase;
        fp.froxeShadow = o.froxeShadow;   // M-GIV1：键灯阴影注入（缺省 0）
        fp.wcGiv2a = o.wcGiv2a;           // M-GIV2a：世界缓存升级（缺省关）
        fp.meshRaster = o.meshRaster;   // M-MS0：mesh shader 硬件光栅（缺省关保形）
        // M-NL0：bloom（--bloom 缺省关；两处 fp 填充点同步——ecs 主链同享 post-chain）
        fp.bloomEnable = bloomOn;
        fp.iblEnable = iblOn;   // M-AA1.5：I 键热切换（此前 viewer 无此字段恒 true）
        fp.bloomThreshold = static_cast<float>(o.bloomThreshold);
        fp.bloomWeight = static_cast<float>(o.bloomWeight);
        // M-NL1：godrays（--godrays 缺省关；与 ecs 主链填充点同步）
        fp.godraysEnable = godraysOn;
        fp.godraysWeight = static_cast<float>(o.godraysWeight);
        // M-AA0：TAA（--taa 缺省关；两处 fp 填充点同步）
        fp.taaEnable = taaOn;
        fp.visVizMode = o.visVizMode;       // M7.0：visbuf 解码档（其它模式不读）
        fp.particles = o.particles;         // M-PT0：粒子叠加层开关（其它模式不读）
        // M-PT0：billboard 相机基向量取 view 矩阵（dag/hiz 分支已填；其它模式只有
        // particles 读它，缺省零阵 = 粒子退化不画——所以这里补填）。
        if (o.particles && !(dagMode || hizMode)) {
            const auto vm = camera.view();
            std::memcpy(fp.view, vm.m, sizeof(fp.view));
        }
        if (o.pbrNaive) fp.options[0] = 1.0f;   // pbr-direct：g_mrF.z 对照开关
        fp.tlasSpin  = o.tlasSpin;              // M8.1：TLAS 实例 spin / 探针（BLAS 未就位时
        fp.tlasProbe = o.tlasProbe;             // renderer 内部直接返回，其它模式零扰动）
        fp.vsm       = o.vsm;                   // M15.0：VSM 深度 pass + csDirect 查表分支（仅 shadow 模式消费）
        // M15.1：--vsm-rayref → fp.options[3]（csDirectVsm 入口走射线兜底分支 =
        // 同 blob 射线基准渲染；vsm-vs-ray 门的对位口径，run.bat）。
        if (o.vsmRayRef) fp.options[3] = 1.0f;
        // M15.1：VSM clipmap 焦点 = 相机注视点（eye + 前向 × 距离；OrbitCamera
        // pivot 恒为场景中心原点）。焦点必须是被观察区域中心：填眼点时眼点距
        // 场景整个轨道距离（本场景 dist=9），细级窗口（L0 ~4 世界单位）完全套
        // 不住场景，L0-L2 页请求恒空、只有粗级兜底（实拍踩坑）；outRig.lookAt
        // 是 eye + 1 单位前向，同样不在场景中心，不能用。
        if (shadowMode && o.vsm) {
            float vsmEye[3];
            camera.eyePosition(vsmEye);
            // 前向 = 列主序 view 矩阵第三行取反（camera_mode.hpp::forwardFromView
            // 同款数学，private 复用不了故内联三行）。
            const nl::core::Matrix4 vsmVm = camera.view();
            const float vsmFwd[3] = { -vsmVm.m[2], -vsmVm.m[6], -vsmVm.m[10] };
            const float vsmDist = camera.distance();
            fp.eye[0] = vsmEye[0] + vsmFwd[0] * vsmDist;
            fp.eye[1] = vsmEye[1] + vsmFwd[1] * vsmDist;
            fp.eye[2] = vsmEye[2] + vsmFwd[2] * vsmDist;
        }
        fp.refFrames = static_cast<std::uint32_t>(o.frames);  // M9.2：reference 进度分母
        // M-WAT1：水体时间 = 帧号 × 固定步长（GameClock::kStep 锚，禁 wall-clock
        // ——确定性重放逐字节；--water 关时 fp.waterTime 缺省 0 无副作用）。
        if (o.water) fp.waterTime = static_cast<float>(frame) * nl::core::GameClock::kStep;
        // M8.2：rt 模式射线生成输入——viewProj（camera.viewProjection 纯 view×proj，
        // 列主序）+ 调试档 + eye（灰度参考距离 = 相机轨道距离 ×2）。其它模式不读，
        // 缺省零副作用。
        std::memcpy(fp.viewProj, vp.m, sizeof(fp.viewProj));
        fp.rtDebugMode = o.rtDebugMode;
        // M-WAT0（water 轨）：SSR 开关透传（仅 pulling 分支消费，缺省关零扰动）。
        // M-WAT2（拍板 Q-WA7=A）：--water 强制开 SSR 链（水像素黑占位 ⇒
        // csWaterComposite 必跑 ⇒ SSR 链是水体前置基建，§0 依赖顺序铁律同构）。
        fp.ssr = ssrOn || o.water;   // M-AA1.5：S 键热切（--water 仍拉起 SSR 复合）
        fp.waterNoReflect = o.waterNoReflect;
        fp.waterNoRefract = o.waterNoRefract;
        fp.waterNoShore = o.waterNoShore;
        if (rtMode) {
            float rtEye[3];
            camera.eyePosition(rtEye);
            fp.eye[0] = rtEye[0]; fp.eye[1] = rtEye[1]; fp.eye[2] = rtEye[2];
        }
        // M10.0：probe-place——eye/projYScale（探针法线偏移公式输入）独立填，
        // 不借 dag/hiz 分支（viz 模式不开 velocity prepass 也一样要布点）。
        if (probeMode) {
            float prEye[3];
            camera.eyePosition(prEye);
            fp.eye[0] = prEye[0]; fp.eye[1] = prEye[1]; fp.eye[2] = prEye[2];
            fp.projYScale = camera.projectionYScale();
        }
        fp.probeBaseRes = probeBaseRes;
        fp.probeNormalOffset = probeNormalOffset;
        fp.probeDotSize = probeDotSize;
        // M10.1：probe-viz 模式 = 点色改八面体辐照度采样（管线与 probe-place 全同，
        // 仅 viz 分支差异——trace pass 两模式都跑，布点+追踪一体）。
        // M10.2（Q13-3）：gather 态 = 全屏 final gather + ambient 微底替换（与点色
        // 互斥，gather 优先）；probe-place 模式恒 false 保形。
        // M10.3：--mode probe 一等模式恒 gather 态。
        const bool isProbeViz = (o.mode == nl::core::ViewMode::ProbeViz);
        const bool gatherActive = probeGatherMode || isProbeFull || isFilter;
        fp.probeVizIrradiance = (isProbeViz && !gatherActive);
        // M14C1：--probe-adaptive-dots 关 gather 换点叠加（级别色 + 预留区品红）。
        const bool isAdaptiveDots =
            (o.mode == nl::core::ViewMode::ProbeAdaptive) && o.probeAdaptiveDots;
        fp.probeGather = ((isProbeViz && gatherActive) || isProbeFull || isFilter)
                         && !isAdaptiveDots;
        fp.probeSkyBg = (probeMode && probeSkyBgLocal);   // Q14-4：仅 probe 链消费
        // M-NL2-C：--sky-bg 进 scene 链（sceneMode_ 天穹背景 pass；probe 模式下
        // sceneMode_=false 不消费，缺省关 = 既有基线保形）。
        fp.sceneSkyBg = probeSkyBgLocal;
        std::memcpy(fp.probeLevels, probeLevels, sizeof(probeLevels));
        fp.referenceGI = (o.mode == nl::core::ViewMode::ReferenceGI);  // Q14-1
        // M-PTR0：--pathtrace <spp> → 路径追踪参考实现（mode 已在参数处理期强制
        // Reference；spp 总量在预扫期换算成 frames = ceil(spp/64)，64 =
        // samplesPerFrame_ 设计常量，scene.hpp 同源注释）。
        fp.pathTrace = (o.pathtraceSpp > 0);
        // S11 M11.0：cache-viz（probe 链基建复用；gather/dots 关，伪彩即最终画面）。
        fp.cacheViz = (o.mode == nl::core::ViewMode::CacheViz);
        fp.cacheVizRadiance = o.cacheVizRadiance;   // M11.1：viz 亮度模式
        // M11.2（Q11-2a=A）：默认关 → 老 s10-* 卡零漂；S=1 → 老路径基线。
        fp.probeCacheBounce = o.probeCacheBounce;
        fp.probeLightScale = o.probeLightScale;
        // M-WEA1：天气链（Q-WE5 已拍板）。seed>=0 → WeatherState 调制值覆写
        // 太阳（方向/环境光/色温 RGB，走 FrameParams.lightDir 现有字段，全链
        // 统一）与天穹两色；关 = 缺省常量，s10/s11/s12 bytes 保形。
        // 色温→RGB 简化式（6500K≈白；低仰角偏暖由 WeatherState.sunColorTempK
        // 驱动；observer=1 归一到 [0,1]，负值钳 0——viewer 侧唯一实现点）。
        if (o.weatherSeed >= 0) {
            nl::core::WeatherKind preset = nl::core::WeatherKind::kCount;
            if (!o.weatherPreset.empty()) {
                preset = nl::core::weatherKindFromName(o.weatherPreset.c_str());
                if ((int)preset == (int)nl::core::WeatherKind::kCount) {
                    nl::core::log::errorCh("viewer", "unknown --weather-preset '",
                                           o.weatherPreset.c_str(), "'");
                    return false;
                }
            }
            // M-WEA3：t = base + step*frame（帧号驱动确定性重放；step=0 = 固定时刻）
            nl::core::WeatherState ws = nl::core::evaluateWeather(
                static_cast<std::uint64_t>(o.weatherSeed),
                o.weatherT + o.weatherTStep * static_cast<double>(frame), preset);
            const double ce = std::cos(ws.sunElevation);
            const double se = std::sin(ws.sunElevation);
            fp.lightDir[0] = static_cast<float>(ce * std::sin(ws.sunAzimuth));
            fp.lightDir[1] = static_cast<float>(se);
            fp.lightDir[2] = static_cast<float>(ce * std::cos(ws.sunAzimuth));
            fp.lightDir[3] = 0.28f * static_cast<float>(ws.sunIntensity); // ambient 随昼因子
            // M-NL2 后续（拍板 B）：scene 光栅链 ambient 昼因子（psScene 的
            // g_lights[0].y = sceneAmbient_ × scale）。缺省 1 = 非天气 bytes 保形。
            fp.weatherAmbientScale = static_cast<float>(std::clamp(ws.sunIntensity, 0.0, 1.0));
            fp.weatherSunIntensity = static_cast<float>(ws.sunIntensity); // 直光能量（×2.5 基准）
            // 色温 K → RGB（Krystof 简化拟合，1000K~40000K 有效；钳 [0,1]）。
            const double tk = ws.sunColorTempK / 100.0;
            double r = tk <= 66.0 ? 1.0
                       : 1.292936186062745 * std::pow(tk - 60.0, -0.1332047592);
            double g = tk <= 66.0 ? 0.3900815787690196 * std::log(std::max(tk, 1e-9)) - 0.631841443788627
                                  : 1.129890860895294 * std::pow(tk - 60.0, -0.0755148492);
            double b = tk >= 66.0 ? 1.0
                       : (tk <= 19.0 ? 0.0
                                     : 0.5432067891102761 * std::log(tk - 10.0) - 1.19625408914);
            fp.weatherSunCol[0] = static_cast<float>(std::clamp(r, 0.0, 1.0));
            fp.weatherSunCol[1] = static_cast<float>(std::clamp(g, 0.0, 1.0));
            fp.weatherSunCol[2] = static_cast<float>(std::clamp(b, 0.0, 1.0));
            fp.weatherZenith[0] = static_cast<float>(ws.skyZenithR);
            fp.weatherZenith[1] = static_cast<float>(ws.skyZenithG);
            fp.weatherZenith[2] = static_cast<float>(ws.skyZenithB);
            fp.weatherHorizon[0] = static_cast<float>(ws.skyHorizonR);
            fp.weatherHorizon[1] = static_cast<float>(ws.skyHorizonG);
            fp.weatherHorizon[2] = static_cast<float>(ws.skyHorizonB);
            // M-WEA2（Q-W2-2=C1）：高度雾参数（雾色消费端取 weatherHorizon 同源；
            // CLI 手调 >=0 锁定，<0 跟随天气模型 profile）
            fp.weatherFogDensity = static_cast<float>(
                o.weatherFogDensity >= 0.0 ? o.weatherFogDensity : ws.fogDensity);
            fp.weatherFogHeight  = static_cast<float>(
                o.weatherFogHeight >= 0.0 ? o.weatherFogHeight : ws.fogHeight);
            // M-WEA3（Q-W3-1=A2）：地面湿度（CLI >=0 锁定，<0 跟随 ODE 记忆态）
            fp.weatherWetness = static_cast<float>(
                o.weatherWetness >= 0.0 ? o.weatherWetness : ws.groundWetness);
            // M-WEA3（Q-W3-2=B1）：帧间天气差 reject——关键参数（zenith/horizon/
            // sunIntensity/fogDensity/wetness）max abs diff > kWeatherRejectDiff
            // → 本帧 filter 历史无效（全局变化全局拒绝；渐变 20s 每帧变化
            // ~1e-3 远低于阈值不触发，--weather-t 大步进重放时触发）。
            constexpr float kWeatherRejectDiff = 0.01f;
            const float wz[3] = {static_cast<float>(ws.skyZenithR),
                                 static_cast<float>(ws.skyZenithG),
                                 static_cast<float>(ws.skyZenithB)};
            const float wh[3] = {static_cast<float>(ws.skyHorizonR),
                                 static_cast<float>(ws.skyHorizonG),
                                 static_cast<float>(ws.skyHorizonB)};
            float wDiff = 0.0f;
            if (wPrevValid_) {
                for (int k = 0; k < 3; ++k) {
                    wDiff = std::max(wDiff, std::fabs(wz[k] - wPrevZenith_[k]));
                    wDiff = std::max(wDiff, std::fabs(wh[k] - wPrevHorizon_[k]));
                }
                wDiff = std::max(wDiff, std::fabs(fp.weatherSunIntensity - wPrevSunInt_));
                wDiff = std::max(wDiff, std::fabs(fp.weatherFogDensity - wPrevFogD_));
                wDiff = std::max(wDiff, std::fabs(fp.weatherWetness - wPrevWet_));
            }
            fp.weatherHistoryReject = wPrevValid_ && wDiff > kWeatherRejectDiff;
            static bool wRejectLogged = false;
            if (fp.weatherHistoryReject && !wRejectLogged) {
                nl::core::log::infoCh("weather", "history reject (diff=", wDiff,
                                      " > ", kWeatherRejectDiff, ")");
                wRejectLogged = true;
            }
            std::memcpy(wPrevZenith_, wz, sizeof(wz));
            std::memcpy(wPrevHorizon_, wh, sizeof(wh));
            wPrevSunInt_ = fp.weatherSunIntensity;
            wPrevFogD_   = fp.weatherFogDensity;
            wPrevWet_    = fp.weatherWetness;
            wPrevValid_  = true;
        }
        // M-EXT0：--sun <f> 直射光强度倍率（官方 ClearCoatCarPaint 参照 = 纯 IBL，
        // Sample-Viewer 默认无 punctual 光；对照拍 --sun 0）。函数形态零嵌套层。
        applySunOverride(fp, o.sunIntensity);
        // M-E7：light.* cvar 覆写（天气块之后 = 显式调光优先；未调光零回归）。
        applyLightCvars(fp);
        fp.probeAtlasDump = o.probeAtlasDump;
        fp.probePlaceReadback = o.probePlaceReadback;   // M14C1 诊断
        fp.probeAdaptiveNoSpawn = o.probeAdaptiveNoSpawn;   // M14C2 spawn 池总开关
        fp.probeSkyFixupOff = o.probeSkyFixupOff;           // M14C3 天空质量门反向关
        fp.probeCacheDiag = o.probeCacheDiag;   // M11.2 调试伪彩
        // S12 M12.0/M12.1（Q12-A + Q12-C A）：GI 分量独立时域累积 + 5x5
        // 空间联合双边。仅 filter 模式开；拒绝层留 M12.2 的可关 flag。
        fp.filterTemporal      = isFilter;
        fp.temporalEnable      = temporalEnableLocal;
        fp.temporalAlpha       = std::clamp(temporalAlphaLocal, 0.01f, 1.0f);
        fp.temporalHistoryMax  = std::clamp(temporalHistoryMaxLocal, 1, 256);
        fp.filterSpatial       = filterSpatialLocal;
        fp.filterReject        = filterRejectLocal;
        fp.rejectThreshold     = std::clamp(rejectThresholdLocal, 0.0001f, 1.0f);
        // GIV2b（判定 1=A）：history 并轨 + lumDelta 自适应（缺省关 = S12 零漂）。
        fp.filterSync          = filterSyncLocal;
        fp.filterLumSigma      = std::clamp(filterLumSigmaLocal, 0.0f, 8.0f);
        fp.filterGiDump        = o.filterGiDump;
        // M-PERF1（Q-P5）：per-pass GPU 计时开关透传（Scene 侧单向锁存）。
        fp.passTiming          = o.passTiming;
        if (dagMode || hizMode) {
            // M5.1/M6.0：遍历参数（bevy/zeux 投影公式的全部输入 + cut 阈值）。
            float eye[3];
            camera.eyePosition(eye);
            fp.eye[0] = eye[0]; fp.eye[1] = eye[1]; fp.eye[2] = eye[2];
            // M6.1：world→view 矩阵（Mara&Morgan 球投影，与 viewProjection 同源）。
            const auto vm = camera.view();
            std::memcpy(fp.view, vm.m, sizeof(fp.view));
            fp.projYScale = camera.projectionYScale();
            fp.nearPlane = camera.nearPlane();
            const auto e = renderer->extent();
            fp.viewportHeight = static_cast<float>(e.height);
            fp.cutThresholdPx = cutThresholdPx;
            if (hizMode) {
                fp.hizViewMip = hizViewLevel;   // M6.0：金字塔可视化层
                fp.hizEnable = hizEnabled;      // M6.2：遮挡剔除总开关
            }
        }
        // M-A5：skin 模式动画时间——--anim-time 固定（截图确定性），否则实时累加。
        // M-GL1：非 pin 路径改走 GameClock 双帧模型——渲染帧喂 dtMs，逻辑帧 60Hz
        // 消费（暂停=时钟停摆、timeScale 缩放、单帧大 delta 截断 250ms）；
        // simTime 量化到 tick（起步不插值，PLAN §2 拍板），渲染帧取最新逻辑帧状态。
        // P8 M-GL2：双帧模型全量接线——每渲染帧喂一次时钟，逻辑帧 60Hz callback
        // 消费（本循环的消费方 = 物理调试 step；场景模式的 ECS tick + 音频同步
        // 在 runScene 同构）。暂停/倍速/250ms 截断都在时钟内（M-GL0 语义）。
        // P8 M-GL5：lambda 内联判断迁移为 Physics 组注册（帧循环前一次性 set），
        // tick(dtMs) 走按组调度路径——执行序 = 枚举序，逐位同旧路径。
        gameClock.tick(dtMs);
        if (skinMode) {
            // M-A5：--anim-time 直接钉值（取值绕过时钟，既有基线零风险）；时钟本身
            // 照常推进——pin 模式下物理等其它消费方仍然活着（M-GL2 口径）。
            skinTime = o.animTimeSet ? o.animTime : gameClock.simTime();
            fp.animTime = skinTime;
            // 截图终帧机械证据：双帧模型状态一行（对拍日志锚）。注意口径：捕获判定
            // （上方 capturePath）在 ++frame 之前求值、持上一迭代 frame 值，PNG 实际
            // 落在本循环最后一个迭代（frame == o.frames）；此处已在 ++frame 之后，
            // 同一迭代即 frame == o.frames——日志与 PNG 同帧。
            if (o.screenshot && frame == static_cast<std::uint64_t>(o.frames)) {
                nl::core::log::infoCh("viewer", "game clock: simTime=", gameClock.simTime(),
                                    "s ticks=", gameClock.tickCount(),
                                    " paused=", gameClock.paused() ? 1 : 0,
                                    " scale=", gameClock.timeScale(),
                                    " fixedDtMs=", o.fixedDtMs);
            }
        }

        // M-P3：物理调试叠加层（Jolt 碰撞形状线框）。build 一次（renderer 创建后），
        // 逻辑帧 step（M-GL2 起 step 在 gameClock callback 内，暂停即停）+ 每渲染帧
        // extractLines 喂给渲染器 LINE_LIST 叠加层。截图模式 240 帧足够落体落到
        // 地板稳态；交互模式逐逻辑帧步进即实时动画。extractLines 返回的 data
        // 指向 DebugScene 内部缓冲，本帧 renderFrame 后即失效（单帧消费模型）。
        if (o.physicsDebug) {
            const nl::physics::DebugLines dl = physicsScene.extractLines();
            fp.debugLines = true;
            fp.debugLineData = dl.data;
            fp.debugLineVertexCount = dl.vertexCount;
            // 截图最终帧打一行稳态机械证据：线顶点数 + 线框 Y 跨度（落体应已落到 ~0.5）。
            // 口径同 M-GL1：此处已在 ++frame 之后，frame == o.frames 才与 PNG 同帧。
            if (o.screenshot && frame == static_cast<std::uint64_t>(o.frames)) {
                float minY = 1e9f, maxY = -1e9f;
                for (std::uint32_t k = 0; k + 1 < dl.vertexCount; ++k) {
                    const float y = dl.data[k * 6 + 1];
                    if (y < minY) minY = y;
                    if (y > maxY) maxY = y;
                }
                nl::core::log::infoCh("viewer", "phys-debug settled: vertices=", dl.vertexCount,
                                    " lineY[", minY, ", ", maxY, "]");
            }
        }

        // ---- M0.5：每帧把显示数据交给 HUD，控件结果由 HUD 写回同一个 POD ----
        // M-C2：hudEnabled=false 但控制台开着时也要跑 ImGui（面板藏、控制台在）。
        // M-N6：E1 ECS 帧驱动。固定 dt=1/60（与 M-N4 Q3=A 同口径），
        // navCrowdSteps 只决定「这一渲染帧补几步」，截图 8 帧 ×75 = 600 步
        // 与工具版 600 帧轨迹对齐；非 crowd 模式整块不执行。
        if (o.navCrowdOn && navCrowdWorld && navCrowdSystem) {
            for (int s = 0; s < o.navCrowdSteps; ++s)
                navCrowdWorld->tick(navCrowdFixedDt);
        }

        // M-FT1：r.* 开关层挂点移到 runNormal fp 填充块真末尾（M-FT0 踩坑①在
        // 本路径复发：旧挂点在中段，之后 filter 族 = isFilter / hizMode =
        // hizEnabled 等再填会覆写 cvar 值——ft-m1 首轮矩阵 filterTemporal /
        // filterSpatial / filterReject 开关死实锤）。挂点纪律见
        // FEATURE-TOGGLES-PLAN 头部：每条 run 路径都必须挂在该路径填充块末尾。
        applyRenderCvars(fp);
        applyWaterCvar(renderer.get(), o.water);   // M-FT2：r.water（拍板 A，只关侧）
        // M-FT1：particles billboard 相机基向量补填原挂 o.particles（CLI）——
        // cvar-only 开时不填 → fp.view 全零 → 粒子退化不画（首轮矩阵 ON==base
        // 实锤）。改按最终 fp.particles 判（glue 后已是 cvar 覆写结果）；
        // dag/hiz 分支上文已填 view，跳过不重复。
        if (fp.particles && !(dagMode || hizMode)) {
            const auto vm = camera.view();
            std::memcpy(fp.view, vm.m, sizeof(fp.view));
        }

        nl::renderer::HudFrame hud{};
        nl::renderer::RmlUiFrame rmlFrame{};   // M-UI0：--rmlui-demo 时启用并喂数
        SpriteDemoState spriteDemoState{};     // M-SP1：--sprite-demo 时启用并喂数
        nl::renderer::Sprite2DFrame spriteFrame{};   // M-SP1：renderFrame 尾参
        // P8 M-SC10：属性面板同步 + 挂入（runScene 同款；训练场脚本调参即本体）。
        if (o.propPanelOn && scriptLoaded) {
            propPanelSync(propPanelState, propPanelBuiltGen, scriptLoaded);
            hud.propPanel = &propPanel;
            hud.propPanelState = propPanelState;   // 整份拷入（M-T5 教训）
        }
        if (!o.editorGraph.empty()) hud.editor = editor.get();   // T1：编辑器窗口挂入
        // P8 M-N2：NavMesh 面板挂入 + 每帧同步（cvar <-> 面板 <-> 烘焙产物）。
        // 同步在 hud 构建前完成，画布消费本帧图元（阶段切换 / bake 都落在
        // 同帧 hud 数据里，截图确定性不受影响）。
        if (navPanel) {
            navPanelSync(hud);
            hud.navPanel = navPanel.get();
        }
        hud.panelShow = hudEnabled;   // M-C2：面板可见性独立于 ImGui 帧存续
        if (inputHud) hud.panelShow = true;   // M-I2：input-hud 模式常驻面板即本体
        // M15.1：VSM 页池占用面板，default OFF——仅 shadow + --vsm + --vsm-panel
        // 三闸齐才 show（Scene::pollVsmHud 在 show 时填充 ASCII 行），既有基线零触碰。
        if (shadowMode && o.vsm && o.vsmPanel) hud.vsmDebug.show = true;
        // M-D3 (Q-D3-3 A): separate sibling window, default OFF. Only this
        // milestone's own cards turn it on, so 70 existing baseline PNGs stay put.
        if (driveEnabled && driveHudOn) {
            const nl::physics::DriveViewState ds = physicsScene.driveState();
            hud.driveDebug.show = true;
            int n = 0;
            // Short lines only: AutoResize fits the longest line, and a long
            // first line used to get clipped at the window's right edge.
            std::snprintf(hud.driveDebug.lines[n++], nl::renderer::DriveDebugUi::kLineChars,
                          "DRIVE  valid=%d  v=%.3fm/s  yaw=%.3f",
                          ds.valid ? 1 : 0, ds.speed, ds.yaw);
            std::snprintf(hud.driveDebug.lines[n++], nl::renderer::DriveDebugUi::kLineChars,
                          "POS    x=%.2f  y=%.2f  z=%.2f", ds.pos[0], ds.pos[1], ds.pos[2]);
            std::snprintf(hud.driveDebug.lines[n++], nl::renderer::DriveDebugUi::kLineChars,
                          "WHEELS grounded=%d / 4", ds.grounded);
            std::snprintf(hud.driveDebug.lines[n++], nl::renderer::DriveDebugUi::kLineChars,
                          "CONTACT add=%u per=%u rem=%u",
                          ds.contactAdded, ds.contactPersisted, ds.contactRemoved);
            std::snprintf(hud.driveDebug.lines[n++], nl::renderer::DriveDebugUi::kLineChars,
                          "WALL   hits=%u", ds.wallHits);
            std::snprintf(hud.driveDebug.lines[n++], nl::renderer::DriveDebugUi::kLineChars,
                          "CVAR   thr=%.2f str=%.2f",
                          vehicleCVars.throttleScale->value().f,
                          vehicleCVars.steerScale->value().f);
            hud.driveDebug.lineCount = n;
        }
        // NET M-NET2：网络状态独立窗口（plan 任务 3：连接态 / RTT / 快照 tick 差）。
        // 仅 net 模式置 show=true（default-off 兄弟窗口纪律，既有基线零触碰）。
        if (netServerMode || netClientMode) {
            hud.netStatus.show = true;
            int n = 0;
            if (netServerMode) {
                std::snprintf(hud.netStatus.lines[n++], nl::renderer::NetStatusUi::kLineChars,
                              "NET    role=SERVER port=%d peers=%u ents=%d",
                              o.netPort, netServerSess.peerCount(),
                              physicsScene.activeVehicleCount());
                std::snprintf(hud.netStatus.lines[n++], nl::renderer::NetStatusUi::kLineChars,
                              "TICK   tick=%llu mode=authoritative",
                              static_cast<unsigned long long>(gameClock.tickCount()));
            } else {
                // M-NET3：welcomed 过但链路已断 = disconnected（区别于从未连上的 connecting）。
                const bool netDisc = netClientWasWelcomed && !netClientSess.connected();
                std::snprintf(hud.netStatus.lines[n++], nl::renderer::NetStatusUi::kLineChars,
                              "NET    role=CLIENT %s rtt=%ums",
                              netClientSess.welcomed() ? "welcomed"
                                  : (netDisc ? "disconnected"
                                      : (netClientSess.connected() ? "connected" : "connecting")),
                              netClientSess.rttMs());
                std::snprintf(hud.netStatus.lines[n++], nl::renderer::NetStatusUi::kLineChars,
                              "SNAP   ents=%zu latest=%u delay=%.1f",
                              netClientSess.entityCount(),
                              netClientSess.entityCount()
                                  ? netClientSess.bufferOf(netClientSess.entityAt(0))->latestTick()
                                  : 0u,
                              interpDelayTicks);
            }
            hud.netStatus.lineCount = n;
        }
        if (hudEnabled || consoleOpen || editorActive || inputHud || driveHudOn || navPanelActive || o.profilingHud || o.propPanelOn) {
            // ---- P8 M-I2：input-hud 注入管线（见主循环前的局部变量注释）----
            if (inputHud) {
                // ① 请求持久态 -> feed 边沿（W/A/S/D/Space/Esc 走键盘，LMB 走鼠标键）
                static constexpr int kReqCodes[7] = {87, 65, 83, 68, 32, 256, 0};  // GLFW W/A/S/D/Space/Escape + LMB
                for (int i = 0; i < 7; ++i) {
                    if (reqState[i] != prevReq[i]) {
                        if (i < 6) inputState.feedKey(kReqCodes[i], reqState[i]);
                        else       inputState.feedMouseButton(kReqCodes[i], reqState[i]);
                        prevReq[i] = reqState[i];
                    }
                }
                drivingMap.setActive(dActs.uiSet, reqUiSetActive);
                // ② --input-demo 脚本：W@start / D@+1 / Space@+2 / Esc@+3（只 press；
                // 缺省 start=5 + frames=8 → Esc 的 justPressed 边沿正好落在截图帧上）
                if (o.inputDemo) {
                    const std::uint64_t it = frame;
                    struct DemoStep { std::uint64_t at; int key; };
                    static constexpr DemoStep kScript[4] = {
                        {0, GLFW_KEY_W}, {1, GLFW_KEY_D}, {2, GLFW_KEY_SPACE},
                        {3, GLFW_KEY_ESCAPE}};  // +start 偏移
                    for (int i = 0; i < 4; ++i) {
                        const std::uint64_t at = o.inputDemoStart + kScript[i].at;
                        if (it == at && !demoHeld[i]) {
                            inputState.feedKey(kScript[i].key, true);
                            demoHeld[i] = true;
                            nl::core::log::infoCh("viewer", "input-demo: inject key ", kScript[i].key,
                                                " at iter ", it);
                        }
                    }
                }
                // ③ 解析映射层（M-I1 冻结语义；必须在 endFrame 之前）
                drivingMap.update(inputState);
                // ④ 面板快照（边沿在 endFrame 清零前采样）+ 注入请求回填
                hud.inputDebug.show = true;
                int rowN = 0;
                const auto fillRow = [&](const char* label, int code, bool mouse) {
                    if (rowN >= hud.inputDebug.kMaxRows) return;
                    auto& r = hud.inputDebug.rows[rowN++];
                    r.label = label;
                    r.down = mouse ? inputState.mouseIsDown(code) : inputState.isDown(code);
                    r.pressed = mouse ? inputState.mouseJustPressed(code) : inputState.justPressed(code);
                    r.released = mouse ? inputState.mouseJustReleased(code) : inputState.justReleased(code);
                };
                fillRow("W", GLFW_KEY_W, false);
                fillRow("A", GLFW_KEY_A, false);
                fillRow("S", GLFW_KEY_S, false);
                fillRow("D", GLFW_KEY_D, false);
                fillRow("Space", GLFW_KEY_SPACE, false);
                fillRow("Esc", GLFW_KEY_ESCAPE, false);
                fillRow("LMB", GLFW_MOUSE_BUTTON_LEFT, true);
                hud.inputDebug.rowCount = rowN;
                hud.inputDebug.throttle = drivingMap.floatValue(dActs.throttle);
                hud.inputDebug.steer = drivingMap.floatValue(dActs.steer);
                const auto lookV = drivingMap.vec2Value(dActs.look);
                hud.inputDebug.lookX = lookV.x;
                hud.inputDebug.lookY = lookV.y;
                hud.inputDebug.handbrake = drivingMap.boolValue(dActs.handbrake) ? 1.0f : 0.0f;
                hud.inputDebug.handbrakePressed = drivingMap.boolJustPressed(dActs.handbrake);
                hud.inputDebug.handbrakeReleased = drivingMap.boolJustReleased(dActs.handbrake);
                hud.inputDebug.pause = drivingMap.boolValue(dActs.pause) ? 1.0f : 0.0f;
                hud.inputDebug.pausePressed = drivingMap.boolJustPressed(dActs.pause);
                hud.inputDebug.pauseReleased = drivingMap.boolJustReleased(dActs.pause);
                hud.inputDebug.drivingSetActive = drivingMap.isActive(dActs.drivingSet);
                hud.inputDebug.uiSetActive = drivingMap.isActive(dActs.uiSet);
                hud.inputDebug.reqW = reqState[0];
                hud.inputDebug.reqA = reqState[1];
                hud.inputDebug.reqS = reqState[2];
                hud.inputDebug.reqD = reqState[3];
                hud.inputDebug.reqSpace = reqState[4];
                hud.inputDebug.reqEsc = reqState[5];
                hud.inputDebug.reqLmb = reqState[6];
                hud.inputDebug.reqUiSetActive = reqUiSetActive;
                // ⑤ 帧末清边沿（快照已拷贝；下一帧边沿从零开始）
                inputState.endFrame();
            }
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
            hud.mode = nl::core::modeName(o.mode);
            hud.stage = st.stage;
            hud.model = info.modelName.c_str();
            hud.triangleCount = static_cast<int>(info.triangleCount);
            hud.cullBack = cullBack;
            hud.colorIndex = colorIndex;
            hud.shading = shading;
            hud.wireframe = wireframe;
            // M2.3：lod 模式把当前层喂给滑条；其他模式 lodCount=0，HUD 不画滑条。
            // M3.2：dag-top 模式同理反着用——不喂 lod 滑条（viewer 不消费它），
            // 喂 dag 下钻滑条；两套滑条不同时出现，HUD 布局互不干扰。
            if (dagTop) {
                hud.lodCount = 0;
                hud.lodTriangles = static_cast<int>(info.triangleCount);
                hud.dagGroup = dagGroup;
                hud.dagGroupCount = dagGroupCount;
                hud.dagGroupError = info.dagGroupError;
                // M5.0：屏幕误差投影——下钻时用组记录球 + 组误差（组原子 cut 语义），
                // 纯顶层用资产联合球 + 顶层 maxErr。转相机时该值随距离单调变化。
                const bool drilled = (dagGroup >= 0 && info.dagGroup >= 0);
                const float* sph = drilled ? info.dagGroupSphere : info.assetSphere;
                const float worldErr = drilled ? info.dagGroupError : info.lodMaxError;
                hud.cutThresholdPx = cutThresholdPx;
                if (sph[3] > 0.0f) {
                    float eye[3];
                    camera.eyePosition(eye);
                    hud.screenErrorPx = nl::core::screenErrorPixels(
                        worldErr, sph, sph[3], eye, camera.projectionYScale(),
                        hud.displayHeight, camera.nearPlane());
                    hud.screenErrorValid = true;
                }
            } else {
                hud.lodLevel = lodLevel;
                hud.lodCount = lodCount;
                hud.lodTriangles = static_cast<int>(info.triangleCount);
                hud.lodMaxError = info.lodMaxError;
            }
            hud.deterministic = o.screenshot;
            // M-C1：控制台通道（事件在上方已泵出，这里只搬运进 POD）
            for (std::size_t k = 0; k < nKeys && k < 16; ++k) {
                hud.keyEvents[k].key = keyBuf[k].key;
                hud.keyEvents[k].down = keyBuf[k].down;
                hud.keyEvents[k].ctrl = keyBuf[k].ctrl;
                hud.keyEvents[k].shift = keyBuf[k].shift;
                hud.keyEvents[k].alt = keyBuf[k].alt;
            }
            hud.keyEventCount = static_cast<int>(std::min<std::size_t>(nKeys, 16));
            for (std::size_t k = 0; k < nChars && k < 32; ++k) hud.textChars[k] = textBuf[k];
            hud.textCharCount = static_cast<int>(std::min<std::size_t>(nChars, 32));
            hud.consoleOpen = consoleOpen;
            // Tab 边沿：真实按键，或截图演示模式下合成（applyTabCompletion 幂等：
            // 补全完成后前缀为空/无进展直接返回，每帧合成不产生副作用）。
            hud.consoleTab = consoleOpen && (window.keyPressed(nl::core::Key::Tab) ||
                            (o.screenshot && !o.consolePrefill.empty()));
            hud.consolePrefill = o.consolePrefill.c_str();
            // M4.1：GPU 剔除统计（DeviceInfo 由 backend 每帧 poll 后更新，只读显示）。
            hud.visibleClusters = info.visibleClusters;
            hud.totalClusters = static_cast<int>(info.totalClusters);
            hud.visibleTriangles = info.visibleTriangles;   // M5.2：-1 = 暂无数据
            // M6.0：Hi-Z 金字塔（hiz 模式才有 mipCount>0，HUD 才画滑条）。
            hud.hizMipCount = info.hizMipCount;
            // M-PT0：粒子证据行数据（仅 particles 模式显示，其它模式一像素不动）。
            hud.particlesEnabled = o.particles;
            hud.particleAlive = info.particleAlive;
            hud.hizTopFar = info.hizTopFar;   // M6.1：最远表面口径
            hud.hizViewLevel = hizViewLevel;
            // M6.2：开关双向 + 剔除前/后对照（-1 = 暂无数据，HUD 画 -- 占位）。
            if (hizMode) {
                hud.hizEnable = hizEnabled;
                hud.hizOccluded = info.hizOccluded;
            }
            // M-PERF1（Q-P5）：per-pass 计时面板（--pass-timing 才 show）。
            // 模式无关填充（hiz/filter/probe 各模式都可能开）。
            hud.passTimingShow = o.passTiming;
            // M10.0：探针参数面板（probe-place 系模式专属；双向通道同 hizEnable）。
            // S11 M11.0：cache-viz 复用 probe 链但探针调参无意义——面板不画。
            if (probeMode && o.mode != nl::core::ViewMode::CacheViz) {
                hud.probePanelShow = true;
                hud.probeBaseRes = probeBaseRes;
                hud.probeNormalOffset = probeNormalOffset;
                hud.probeDotSize = probeDotSize;
                // M10.2/M10.3 双向：probe-viz 三态 checkbox + 全调参面（Q14-3）。
                hud.probeGatherMode = (isProbeViz && probeGatherMode) || isProbeFull || isFilter;
                std::memcpy(hud.probeLevels, probeLevels, sizeof(probeLevels));
                hud.probeSkyBg = probeSkyBgLocal;
                // S12 M12.0：filter 专属时域面板（默认 false → 既有 --hud 基线零布局变化）。
                hud.filterPanelShow = isFilter;
                if (isFilter) {
                    hud.temporalEnable = temporalEnableLocal;
                    hud.temporalAlpha = temporalAlphaLocal;
                    hud.temporalHistoryMax = temporalHistoryMaxLocal;
                    hud.filterSpatial = filterSpatialLocal;
                    hud.filterReject = filterRejectLocal;
                    hud.rejectThreshold = rejectThresholdLocal;
                }
            }
            if (o.screenshot) {
                // 确定性回放：固定样本 + 固定 dt，PNG 的 MD5 才能与基线逐字节对上。
                hud.fps = 60.0f;
                hud.frameMs = 16.67f;
                hud.frameMsCount = kFixedSampleCount;
                std::memcpy(hud.frameMsHistory, kFixedSamples, sizeof(kFixedSamples));
                // M0.6：GPU ms 也用固定样本；renderer 侧看到 deterministic 就不写回真实计时。
                hud.gpuMs = 0.63f;
                hud.gpuMsCount = kFixedSampleCount;
                std::memcpy(hud.gpuMsHistory, kFixedGpuSamples, sizeof(kFixedGpuSamples));
                // M4.2：cull pass 耗时同样固定（renderer 侧 deterministic 不写回真实值）。
                hud.cullMs = 0.08f;
                hud.cullMsCount = kFixedSampleCount;
                std::memcpy(hud.cullMsHistory, kFixedCullSamples, sizeof(kFixedCullSamples));
                hud.deltaSeconds = 1.0f / 60.0f;
                hud.mouseX = -100.0f; hud.mouseY = -100.0f;  // 不落在 HUD 窗口内
                hud.mouseLeftDown = false;
                hud.mouseWheel = 0.0f;
            } else {
                hud.fps = dtMs > 0.0 ? static_cast<float>(1000.0 / dtMs) : 0.0f;
                hud.frameMs = static_cast<float>(dtMs);
                hud.deltaSeconds = static_cast<float>(std::max(dtMs / 1000.0, 1.0 / 1000.0));
                hud.mouseX = mouseX;
                hud.mouseY = mouseY;
                hud.mouseLeftDown = window.leftButtonDown();
                hud.mouseWheel = scroll;
                if (frameHistoryCount < 120) {
                    frameHistory[frameHistoryCount++] = hud.frameMs;
                } else {
                    std::memmove(frameHistory, frameHistory + 1, 119 * sizeof(float));
                    frameHistory[119] = hud.frameMs;
                }
                hud.frameMsCount = frameHistoryCount;
                std::memcpy(hud.frameMsHistory, frameHistory,
                            static_cast<std::size_t>(frameHistoryCount) * sizeof(float));
                // M0.6：GPU 曲线由上一帧 renderFrame 写回的 hud.gpuMs 累积（异步 1~2 帧延迟）。
                hud.gpuMsCount = gpuHistoryCount;
                std::memcpy(hud.gpuMsHistory, gpuHistory,
                            static_cast<std::size_t>(gpuHistoryCount) * sizeof(float));
                // M4.2：cull pass 曲线同一条累积路（renderer 写回 hud.cullMs）。
                hud.cullMsCount = cullHistoryCount;
                std::memcpy(hud.cullMsHistory, cullHistory,
                            static_cast<std::size_t>(cullHistoryCount) * sizeof(float));
            }
        }

        // M-UI0：RmlUi 通道（--rmlui-demo 才 enabled；输入缓冲与 HudFrame 同源复制）。
        if (o.rmluiDemo) {
            rmlFrame.enabled = true;
            rmlFrame.displayWidth = static_cast<float>(extent.width);
            rmlFrame.displayHeight = static_cast<float>(extent.height);
            rmlFrame.deltaSeconds = hud.deltaSeconds;
            rmlFrame.mouseX = o.screenshot ? -100.0f : mouseX;
            rmlFrame.mouseY = o.screenshot ? -100.0f : mouseY;
            rmlFrame.mouseLeftDown = !o.screenshot && window.leftButtonDown();
            if (o.rmluiClickFrame >= 0 &&
                (frame == o.rmluiClickFrame || frame == o.rmluiClickFrame + 1)) {
                // M-UI0：无头合成点击（frame 按下、frame+1 释放，覆盖鼠标位）。
                rmlFrame.mouseX = o.rmluiClickX;
                rmlFrame.mouseY = o.rmluiClickY;
                rmlFrame.mouseLeftDown = (frame == o.rmluiClickFrame);
            }
            rmlFrame.mouseWheel = o.screenshot ? 0.0f : scroll;
            for (std::size_t k = 0; k < nKeys && k < 16; ++k) {
                rmlFrame.keyEvents[k].key = keyBuf[k].key;
                rmlFrame.keyEvents[k].down = keyBuf[k].down;
                rmlFrame.keyEvents[k].ctrl = keyBuf[k].ctrl;
                rmlFrame.keyEvents[k].shift = keyBuf[k].shift;
                rmlFrame.keyEvents[k].alt = keyBuf[k].alt;
            }
            rmlFrame.keyEventCount = static_cast<int>(std::min<std::size_t>(nKeys, 16));
            for (std::size_t k = 0; k < nChars && k < 32; ++k) rmlFrame.textChars[k] = textBuf[k];
            rmlFrame.textCharCount = static_cast<int>(std::min<std::size_t>(nChars, 32));
        }

        // M-SP1：--sprite-demo 世界空间 2D 精灵（帧号纯函数，截图路径确定性；
        // 多图集每帧幂等重推 + flipbook 帧选择 + 逐桶 draw 全走）。
        if (o.spriteDemo) {
            spriteDemoState.buildFrame(static_cast<std::uint64_t>(frame));
            spriteFrame.enabled = true;
            spriteFrame.sprites = spriteDemoState.sprites;
            spriteFrame.spriteCount = 24;
            spriteFrame.atlases = spriteDemoState.atlases;
            spriteFrame.atlasCount = 2;
            spriteFrame.displayWidth = static_cast<float>(extent.width);
            spriteFrame.displayHeight = static_cast<float>(extent.height);
            // M-SP0 投影公式：ndc.x=(x-camX)*sx-1 / ndc.y=(y+camY)*sy+1（sy<0）。
            // 想让 world 原点落屏幕中心：camX = -W/(2*ppu)（消掉 -1），camY =
            // +H/(2*ppu)（消掉 +1）。推导实测见 M-SP1 台账踩坑。
            spriteFrame.cameraX = -static_cast<float>(extent.width) / (2.0f * 32.0f);
            spriteFrame.cameraY = static_cast<float>(extent.height) / (2.0f * 32.0f);
            spriteFrame.pixelsPerUnit = 32.0f;
            // M-SP1-d：--rmlui-demo 同开时把两图集共享进 RmlUi <sprite> 账本
            //（幂等；首帧图集纹理未就绪时返回 false，次帧起注册成功）。
            if (o.rmluiDemo) {
                for (std::uint32_t id : {1u, 2u}) {
                    if (nvrhi::ITexture* tex = renderer->spriteAtlasTexture(id)) {
                        renderer->rmlRegisterExternalTexture(
                            nl::renderer::kRmlSpriteTexKeyBase + id, tex);
                    }
                }
            }
        }

        maybeTriggerRenderDocCapture(frame + 1, o.captureFrame);   // M-TR2
        if (!renderer->renderFrame(o.clearColorSet ? nl::renderer::ClearColor{o.clearColor[0], o.clearColor[1], o.clearColor[2], o.clearColor[3]} : kColors[colorIndex], fp, capturePath,
                                   (hudEnabled || consoleOpen || editorActive || inputHud || driveHudOn || navPanelActive || o.profilingHud || o.propPanelOn) ? &hud : nullptr,
                                   o.rmluiDemo ? &rmlFrame : nullptr,
                                   o.spriteDemo ? &spriteFrame : nullptr)) {
            nl::core::log::errorCh("viewer", "renderFrame failed: ", renderer->lastError());
            failed = true;
            break;
        }
        renderer->drainMessages();
        // M-ABS2/4：IME 统一开关——RmlUi 输入框聚焦 或 console 输入行激活才开，
        // 其余帧一律关（反引号等热键不被中文输入法抢走）。逐帧幂等调用。
        if (o.rmluiDemo || (hudEnabled && hud.wantCaptureKeyboard))
            window.setImeEnabled(rmlFrame.imeActive || (hudEnabled && hud.wantCaptureKeyboard));
        else
            window.setImeEnabled(false);
        if (hud.propPanel) propPanelState = hud.propPanelState;   // M-SC10：编辑拷回
        NL_PROFILE_FRAME();   // M-TR0：present 完成处，对齐 RenderDoc 帧边界
        // M-PT0：稳态机械证据——最终帧的活粒子数（固定步长下 = 帧号的纯函数；
        // run.bat 断言落在发射率×平均寿命的理论区间 [rate*lifeMin, rate*lifeMax]）。
        // M-PT1：--nfx 时锚点换 nfx 标记（rate/life 从资产读，数值进 .nfx 内容）。
        if (o.particles && o.screenshot && frame + 1 == static_cast<std::uint64_t>(o.frames)) {
            if (o.nfxPath.empty()) {
                nl::core::log::infoCh("viewer", "particles steady: alive=", renderer->info().particleAlive,
                                    " (rate=300/s, life=[1.6,2.3]s)");
            } else {
                nl::core::log::infoCh("viewer", "particles steady: alive=", renderer->info().particleAlive,
                                    " (nfx)");
            }
        }
        // M0.6：renderFrame 之后 renderer 可能已把最新 GPU 计时写回 hud.gpuMs，追加进曲线。
        if (hudEnabled && !o.screenshot && hud.gpuTimingAvailable && hud.gpuMs > 0.0f) {
            if (gpuHistoryCount < 120) {
                gpuHistory[gpuHistoryCount++] = hud.gpuMs;
            } else {
                std::memmove(gpuHistory, gpuHistory + 1, 119 * sizeof(float));
                gpuHistory[119] = hud.gpuMs;
            }
        }
        // M4.2：cull pass 计时同一条追加路（cullTimingAvailable 只在 cull 模式置位）。
        // M6.2：整帧 GPU 时间累计（lastGpuMs 由 backend 每帧 poll，真实值）。
        if (o.screenshot && info.lastGpuMs > 0.0f) {
            gpuMsSum += info.lastGpuMs;
            ++gpuMsFrames;
        }
        if (hudEnabled && !o.screenshot && hud.cullTimingAvailable && hud.cullMs > 0.0f) {
            if (cullHistoryCount < 120) {
                cullHistory[cullHistoryCount++] = hud.cullMs;
            } else {
                std::memmove(cullHistory, cullHistory + 1, 119 * sizeof(float));
                cullHistory[119] = hud.cullMs;
            }
        }
        if (hudEnabled || consoleOpen || editorActive || inputHud || driveHudOn || navPanelActive || o.profilingHud || o.propPanelOn) {   // 帧跑了才消费控件写回
            // P8 M-I2：注入请求读回（checkbox 双向态；下一帧帧首转 feed 边沿）
            if (inputHud) {
                reqState[0] = hud.inputDebug.reqW;
                reqState[1] = hud.inputDebug.reqA;
                reqState[2] = hud.inputDebug.reqS;
                reqState[3] = hud.inputDebug.reqD;
                reqState[4] = hud.inputDebug.reqSpace;
                reqState[5] = hud.inputDebug.reqEsc;
                reqState[6] = hud.inputDebug.reqLmb;
                reqUiSetActive = hud.inputDebug.reqUiSetActive;
            }
            if (hud.resetCamera) camera.reset();
            cullBack = hud.cullBack;
            if (hizMode) hizEnabled = hud.hizEnable;   // M6.2：开关写回
            // M10.0：探针滑条写回（clamp 同 ensureProbeTargets 闸口径 4..32）。
            if (probeMode) {
                probeBaseRes = std::clamp(hud.probeBaseRes, 4, 32);
                probeNormalOffset = hud.probeNormalOffset;
                probeDotSize = hud.probeDotSize;
                if (isProbeViz) probeGatherMode = hud.probeGatherMode;   // M10.2 写回
                // M10.3（Q14-3）：调参写回（阈值/天穹背景；probe 模式 gather 恒开）。
                std::memcpy(probeLevels, hud.probeLevels, sizeof(probeLevels));
                probeSkyBgLocal = hud.probeSkyBg;
                // S12 M12.0：时域参数 HUD 双向（面板没画时字段保持 POD 默认，不回读）。
                if (isFilter && hud.filterPanelShow) {
                    temporalEnableLocal = hud.temporalEnable;
                    temporalAlphaLocal = hud.temporalAlpha;
                    temporalHistoryMaxLocal = hud.temporalHistoryMax;
                    filterSpatialLocal = hud.filterSpatial;
                    filterRejectLocal = hud.filterReject;
                    rejectThresholdLocal = hud.rejectThreshold;
                }
            }
            shading = std::clamp(hud.shading, 0, kShadingCount - 1);
            // 非簇场景唯一非法值是 4=cluster（无 CLUSTERCOLOR 属性）；5=pbr 合法
            //（psMain 的 pbr 分支，pbr-direct 起放开）。
            if (!cluster && !cullMode && shading == 4) shading = 3;
            wireframe = hud.wireframe;
            colorIndex = std::clamp(hud.colorIndex, 0, kColorCount - 1);
            // M2.3：滑条写了新层号才真的换资产（渲染资源只在 viewer 这一侧被动，
            // HUD 永远不直接碰 GPU）。失败保持原层并把这次运行判为失败。
            if (lodMode && lodCount > 0) {
                const int want = std::clamp(hud.lodLevel, 0, lodCount - 1);
                if (want != lodLevel) {
                    if (renderer->setLodLevel(want)) {
                        lodLevel = want;
                    } else {
                        nl::core::log::errorCh("viewer", "lod switch failed: ", renderer->lastError());
                        failed = true;
                    }
                }
            }
            // M3.2：dag 下钻滑条同一套双向约定；失败保持原画面并判失败。
            if (dagTop && dagGroupCount > 0) {
                const int want = std::clamp(hud.dagGroup, -1, dagGroupCount - 1);
                if (want != dagGroup) {
                    if (renderer->setDagCut(want)) {
                        dagGroup = want;
                    } else {
                        nl::core::log::errorCh("viewer", "dag cut switch failed: ", renderer->lastError());
                        failed = true;
                    }
                }
            }
            // M6.0：金字塔 mip 滑条回读（GPU 覆盖层按它选层；只显示不换资源）。
            if (hizMode && info.hizMipCount > 0)
                hizViewLevel = std::clamp(hud.hizViewLevel, 0, info.hizMipCount - 1);
            // M5.0：cut 阈值滑条回读（M5.1 GPU 遍历消费同一参数）。只在滑条真的
            // 画出来时回读（HUD 侧条件 = frame.dagGroupCount > 0）：dag 遍历模式
            // 不显示滑条，hud.cutThresholdPx 保持 POD 默认 1.0，无条件回读会把
            // 命令行 --cut-thr 每帧覆盖回 1.0（M5.2 实测踩坑：far HUD 图 237/3936
            // = thr 被钳回 1.0 的结果；s5.1 near 没踩到纯属 thr 恰好 = 1.0）。
            if (dagTop && dagGroupCount > 0)
                cutThresholdPx = std::clamp(hud.cutThresholdPx, 0.25f, 4.0f);
            hudWantsMouse = hud.wantCaptureMouse;
            hudWantsKeyboard = hud.wantCaptureKeyboard;   // M-C1：输入行打字时屏蔽游戏热键
        }
        if (capturePath) {
            ++screenshotsSaved;
            nl::core::log::infoCh("viewer", "screenshot written: ", capturePath);
        }
        // M9.2：reference 模式截图后写同名 .json 侧车（相机/灯光/采样元数据），
        // 供回归对拍与裁判 M9.1 阴影射线用。仅 reference 模式产出，且只在末帧触发。
        if (referenceMode && capturePath) {
            std::string jsonPath = capturePath;
            const std::string pngExt = ".png";
            if (jsonPath.size() >= pngExt.size() &&
                jsonPath.compare(jsonPath.size() - pngExt.size(), pngExt.size(), pngExt) == 0)
                jsonPath.replace(jsonPath.size() - pngExt.size(), pngExt.size(), ".json");
            else
                jsonPath += ".json";
            nlohmann::json side;
            side["mode"] = fp.pathTrace ? "pathtrace"
                                        : (fp.referenceGI ? "reference-gi" : "reference");
            side["model"] = o.modelFile;
            side["size"] = {static_cast<int>(o.width), static_cast<int>(o.height)};
            side["yaw"] = camera.yawDegrees();
            side["pitch"] = camera.pitchDegrees();
            side["dist"] = camera.distance();
            side["lightDir"] = {fp.lightDir[0], fp.lightDir[1], fp.lightDir[2]};
            side["lightColor"] = {1.0f, 1.0f, 1.0f, 2.5f};
            side["frames"] = static_cast<int>(o.frames);
            side["sppPerFrame"] = 64;
            side["spp"] = static_cast<int>(o.frames) * 64;
            std::ofstream js(jsonPath);
            if (js) {
                js << side.dump(2) << '\n';
                nl::core::log::infoCh("viewer", "reference sidecar written: ", jsonPath);
            } else {
                nl::core::log::warnCh("viewer", "reference sidecar write failed: ", jsonPath);
            }
        }
        // M4.1：截图模式下把 GPU 剔除计数写进日志——自检脚本与 frustum_check.py
        // 逐数字对照的机械证据（HUD 在截图基线里是关闭的，日志才是可解析出口）。
        // M5.1：dag 遍历复用同一回读通路（visible = 被 emit 的簇数）。
        // M5.2：追加 GPU 可见三角数（同一延迟窗口的回读环形高 4 字节）。
        if (o.screenshot && (cullMode || dagMode) && info.totalClusters > 0 &&
            info.visibleClusters >= 0) {
            if (hizMode) {
                // M6.1：金字塔最高 mip 回读值（≈ 整屏最远表面径向距离的机械验收
                // 证据）+ 遮挡剔除后的可见簇数。-2 = 背景像素主导（max 口径合法）。
                // M6.2：追加剔除前/后对照（occluded of visited，整树语义）——
                // run.bat findstr 机器断言出口。
                const bool occValid = info.hizOccluded >= 0;
                const int visited = occValid ? info.visibleClusters + info.hizOccluded
                                             : info.visibleClusters;
                if (info.hizTopFar >= 0.0f) {
                    nl::core::log::infoCh("viewer", "hiz stats: pyramid top far ", info.hizTopFar,
                                        " (visible ", info.visibleClusters, " / ",
                                        info.totalClusters, " clusters",
                                        occValid ? ", occluded " : "",
                                        occValid ? info.hizOccluded : 0, " of ",
                                        visited, " visited, mips ",
                                        info.hizMipCount, ")");
                } else if (info.hizTopFar <= -1.5f) {
                    nl::core::log::infoCh("viewer", "hiz stats: pyramid top far background-dominates",
                                        " (visible ", info.visibleClusters, " / ",
                                        info.totalClusters, " clusters",
                                        occValid ? ", occluded " : "",
                                        occValid ? info.hizOccluded : 0, " of ",
                                        visited, " visited, mips ",
                                        info.hizMipCount, ")");
                } else {
                    nl::core::log::infoCh("viewer", "hiz stats: top far pending (mips ",
                                        info.hizMipCount, ")");
                }
            } else if (dagMode) {
                nl::core::log::infoCh("viewer", "dag stats: visible ", info.visibleClusters, " / ",
                                    info.totalClusters, " clusters (threshold ",
                                    cutThresholdPx, " px, tris ",
                                    info.visibleTriangles, ")");
            } else {
                nl::core::log::infoCh("viewer", "cull stats: visible ", info.visibleClusters, " / ",
                                    info.totalClusters, " clusters (frustum on, tris ",
                                    info.visibleTriangles, ")");
            }
        }

        if (frame % 15 == 0 || o.screenshot) {
            const auto e = renderer->extent();
            // 里程碑号取 stage 前缀（kStage 以 "M0.x ..." 开头），避免每版漏改硬编码。
            const std::string stageStr(st.stage);
            const std::string stagePrefix = stageStr.substr(0, stageStr.find(' '));
            std::ostringstream title;
            title << "nl-engine | " << stagePrefix << " | " << st.backend
                  << " | mode " << nl::core::modeName(o.mode)
                  << " | HUD " << (hudOn ? "on" : "off")
                  << " | frame " << frame
                  << " | " << std::fixed << std::setprecision(1) << dtMs << " ms"
                  << " | yaw " << std::setprecision(1) << camera.yawDegrees()
                  << " pitch " << camera.pitchDegrees()
                  << " dist " << camera.distance()
                  << " | cull " << (cullBack ? "back" : "none")
                  << " | cam " << camera.modeName()
                  << " | shading " << shadingName(shading) << (wireframe ? " wire" : "")
                  << " | " << e.width << "x" << e.height;
            // M2.3：lod 模式在标题栏也标层号，交互时不必盯着 HUD 滑条。
            if (lodMode) title << " | lod " << lodLevel << "/" << lodCount;
            // M3.2：dag-top 标题栏标下钻组（-1 = 纯顶层）。
            if (dagTop) title << " | dag " << (dagGroup >= 0 ? "g" + std::to_string(dagGroup) : "top");
            window.setTitle(title.str());
        }

        // 退出闸（2026-11-14 根修，M15.2 无头验证挂死事故 + M14C1 收口修正并留）：
        // 自动化旗标（--screenshot / --pass-timing / 显式 --frames）任一存在即按
        // 帧数退出；纯交互开窗（三者都没有）不受影响，保持常驻。
        const bool autoRun = o.screenshot || o.passTiming || o.framesExplicit;
        if (autoRun && frame >= static_cast<std::uint64_t>(o.frames)) break;
        if (!autoRun) std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }

    // M-IBL0 诊断：--dump-env（主循环刚结束、teardown 前跑——shutdown 后设备
    // 会被 remove，dump 的 staging copy/map 必须在设备活着时做）。
    if (o.dumpEnv) renderer->dumpEnvDebug();

    if (o.navCrowdOn && navCrowdSystem) {
        char pair[96];
        std::snprintf(pair, sizeof(pair), "minPairDist=%.4f",
                      navCrowdSystem->minPairDistance());
        nl::core::log::infoCh("viewer", "nav-crowd: final agents=", navCrowdSystem->agentCount(),
                            " steps=", navCrowdSystem->stepCount(),
                            " arrived=", navCrowdSystem->arrivedCount(),
                            " ", pair);
    }
    nl::core::log::infoCh("viewer", "shutdown ok (frames=", frame,
                        " screenshots=", screenshotsSaved,
                        " deviceErrors=", nl::core::log::deviceErrorCount(), ")");
    // M4.2：60fps 验收的 CPU 侧机械证据（截图模式无节流，测渲染吞吐上限）。
    // M6.2：追加整帧 GPU 时间均值（NVRHI timer 真值，deterministic 也 resolve）——
    // 帧时间下降验收的机器出口（CPU 循环在 draw 段轻时不敏感，GPU 口径才显性）。
    if (o.screenshot && frame > 1) {
        nl::core::log::infoCh("viewer", "frame timing: avg ",
                            dtSumMs / static_cast<double>(frame), " ms  max ",
                            dtMaxMs, " ms  over ", frame, " frames (unthrottled)");
        if (gpuMsSum > 0.0 && gpuMsFrames > 0)
            nl::core::log::infoCh("viewer", "gpu timing: avg ", gpuMsSum / gpuMsFrames,
                                " ms over ", gpuMsFrames, " resolved frames (NVRHI timer)");
    }

    if (o.screenshot && screenshotsSaved == 0) {
        nl::core::log::errorCh("viewer", "screenshot was not written");
        failed = true;
    }
    if (nl::core::log::deviceErrorCount() != 0 || nl::core::log::errorCount() != 0) {
        nl::core::log::errorCh("viewer", "acceptance failed: device/error counters must be zero");
        failed = true;
    }
    // M-SC8 收尾（次序铁律同 runScene M-GL4 块）：先解绑场景/时钟（热重载窗口
    // 兜底口径）→ 卸脚本（内部先清 tickFn_ / 命令 thunk）→ 析构 Vm。
    if (scriptLoaded) {
        nl::script::driveSetScene(nullptr);
        nl::script::querySetScene(nullptr);   // M-PQ1：先解绑再析构（S15 纪律）
        scriptQueryLive.detach();
        nl::script::timeSetClock(nullptr);
        const auto ur = nl::script::ScriptHost::get().unloadScript();
        if (!ur.ok)
            nl::core::log::errorCh("viewer", "script: unloadScript failed: ", ur.message);
        scriptVmNormal.reset();
    }
    return failed ? 1 : 0;
}


// Mat4 -> TRS 分解（列主序：三列长度 = scale、归一化列 = 旋转、m[12..14] = pos）。
// 四元数用 Shepperd 法（quatToMat4 的逆变换，trace 判主元分支，数值稳定）；
// 退化保护：任一 scale 列近零时不除（旋转按单位阵，组件层不允许奇异但防御）。

} // namespace nl::renderer::detail
