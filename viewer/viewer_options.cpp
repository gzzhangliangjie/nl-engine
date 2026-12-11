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



Options parseArgs(int argc, char** argv) {
    Options o;
    // M-RG1：--ktx2 独立预扫（主梯子 + 输入预扫环均已贴 MSVC C1061 嵌套上限，
    // 新旗标用单独循环取参，不碰任何既有 else-if 链）。
    // M-EFF1：--hot-reload 同款独立预扫（两次实测并入链内即爆 C1061(1136)）。
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--ktx2") == 0 && i + 1 < argc) o.ktx2Path = argv[++i];
        if (std::strcmp(argv[i], "--hot-reload") == 0) o.hotReload = true;  // M-EFF1（默认关）
        if (std::strcmp(argv[i], "--mesh-raster") == 0) o.meshRaster = true;   // M-MS0
        if (std::strcmp(argv[i], "--rect-light") == 0) o.rectLight = true;     // M-LTC0
        // M-PTR0：--pathtrace <spp>（>=1；隐含 --mode reference，见 parseArgs 尾）
        if (std::strcmp(argv[i], "--pathtrace") == 0 && i + 1 < argc)
            o.pathtraceSpp = std::max(1, std::atoi(argv[++i]));
        // M-IBL0：--env <hdr>（Radiance RGBE；equirect IBL，拍板 docs/IBL-PLAN.md）
        if (std::strcmp(argv[i], "--env") == 0 && i + 1 < argc) o.envFile = argv[++i];
        if (std::strcmp(argv[i], "--dump-env") == 0) o.dumpEnv = true;
        // P0-1：--tonemap <mode>（none|aces|narkowicz）+ --exposure <f>，链外前置环
        if (std::strcmp(argv[i], "--tonemap") == 0 && i + 1 < argc) {
            const std::string tm = argv[++i];
            if      (tm == "none")      o.toneMapMode = 0;
            else if (tm == "aces")      o.toneMapMode = 1;
            else if (tm == "narkowicz") o.toneMapMode = 2;
        }
        if (std::strcmp(argv[i], "--exposure") == 0 && i + 1 < argc)
            o.exposure = static_cast<float>(std::atof(argv[++i]));
        if (std::strcmp(argv[i], "--cam-official") == 0) o.camOfficial = true;
        if (std::strcmp(argv[i], "--cam-direct") == 0 && i + 1 < argc) {
            // 效果对齐：逗号分隔 6~7 值 ex,ey,ez,tx,ty,tz[,fovDeg]（缺省 fov 45）。
            const std::string v = argv[++i];
            float vals[7] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 45.0f};
            int n = 0;
            size_t pos = 0;
            while (n < 7) {
                const size_t next = v.find(',', pos);
                const std::string tok = v.substr(
                    pos, next == std::string::npos ? std::string::npos : next - pos);
                if (!tok.empty()) vals[n++] = static_cast<float>(std::atof(tok.c_str()));
                if (next == std::string::npos) break;
                pos = next + 1;
            }
            if (n >= 6) {
                for (int k = 0; k < n; ++k) o.camDirect[k] = vals[k];
                o.camDirectSet = true;
            } else {
                std::cerr << "invalid --cam-direct (expected ex,ey,ez,tx,ty,tz[,fovDeg])\n";
                o.help = true;
            }
        }
        if (std::strcmp(argv[i], "--no-env-bg") == 0) o.noEnvBg = true;
        if (std::strcmp(argv[i], "--env-rot") == 0 && i + 1 < argc) {
            o.envRotDeg = static_cast<float>(std::atof(argv[++i]));
            o.envRotSet = true;
        }
        // M-EXT0：--sun <f> 直射光强度倍率（<0 不覆写；0 = 官方纯 IBL 对照口径）。
        // 走预扫环（主梯子贴 C1061 上限，见下方注释）。
        if (std::strcmp(argv[i], "--sun") == 0 && i + 1 < argc)
            o.sunIntensity = static_cast<float>(std::atof(argv[++i]));
        // M-GIV2a：--wc-giv2a <0|1>（世界缓存升级总开关：查询 jitter/终止门/
        // 自适应 blend/active-list；缺省 0 = s11-* 冻结基线零漂）
        if (std::strcmp(argv[i], "--wc-giv2a") == 0 && i + 1 < argc) {
            o.wcGiv2a = std::atoi(argv[++i]) != 0;
        }
    }
    // M-I3~I5 输入轨旗标独立预扫（2026-11-15 实证：主 else-if 梯子 120 项已贴
    // MSVC C1061 块嵌套上限 ~128，再往里加选项整条链编译爆限——新旗标一律走本环，
    // 主梯子保持 master 原样不动）。
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--mouse-capture") o.mouseCapture = true;                 // M-I3 指针锁定
        else if (a == "--pick") o.pick = true;                             // M-I4 交互拾取
        else if (a == "--pick-at" && i + 1 < argc) o.pickAt = argv[++i];   // M-I4 注入拾取
        else if (a == "--drop-sim" && i + 1 < argc) o.dropSim = argv[++i]; // M-I5 模拟拖拽
        else if (a == "--outline" && i + 1 < argc) {                       // toon 穿插项：描边壳宽度（世界空间）
            const std::string v = argv[++i];
            char* end = nullptr;
            const double w = std::strtod(v.c_str(), &end);
            if (!end || *end != '\0' || w < 0.0 || w > 1.0) {
                std::cerr << "invalid --outline '" << v
                          << "' (expected width in [0,1], world units)\n";
                std::exit(1);
            }
            o.outlineWidth = static_cast<float>(w);
        }
        else if (a == "--outline-clip" && i + 1 < argc) {                  // toon 全做：等屏宽描边
            const std::string v = argv[++i];
            char* end = nullptr;
            const double w = std::strtod(v.c_str(), &end);
            if (!end || *end != '\0' || w < 0.0 || w > 1.0) {
                std::cerr << "invalid --outline-clip '" << v
                          << "' (expected width in [0,1], clip-space units; NDC offset = w)\n";
                std::exit(1);
            }
            o.outlineWidth = static_cast<float>(w);
            o.outlineScreen = true;
        }
        else if (a == "--toon-soft" && i + 1 < argc) {                     // toon 全做：色阶软过渡半宽
            const std::string v = argv[++i];
            char* end = nullptr;
            const double e = std::strtod(v.c_str(), &end);
            if (!end || *end != '\0' || e < 0.0 || e >= 0.5) {
                std::cerr << "invalid --toon-soft '" << v
                          << "' (expected softness in [0,0.5); 0 = hard steps)\n";
                std::exit(1);
            }
            o.toonSoft = static_cast<float>(e);
        }
        else if (a == "--toon-ramp" && i + 1 < argc) {                     // M-ASG0：ramp LUT（raw N×RGBA8）
            o.toonRampFile = argv[++i];
            if (o.toonRampFile.empty()) {
                std::cerr << "invalid --toon-ramp: empty path\n";
                std::exit(1);
            }
        }
        else if (a == "--gtao") {                                          // M-ASG2：GTAO（nanite deferred 链，缺省关）
            o.gtao = true;
        }
        else if (a == "--gtao-radius" && i + 1 < argc) {                    // M-ASG2：AO 世界半径（米）
            o.gtaoRadius = static_cast<float>(std::atof(argv[++i]));
            if (!(o.gtaoRadius > 0.0f) || !std::isfinite(o.gtaoRadius)) {
                std::cerr << "invalid --gtao-radius: expect positive number\n";
                std::exit(1);
            }
        }
        // M-GIV0：froxel 体积雾四旗标（density > 0 开启整链，缺省关零扰动）
        else if (a == "--froxel-density" && i + 1 < argc) {
            o.froxeDensity = static_cast<float>(std::atof(argv[++i]));
            if (!(o.froxeDensity >= 0.0f) || !std::isfinite(o.froxeDensity)) {
                std::cerr << "invalid --froxel-density: expect non-negative number\n";
                std::exit(1);
            }
        }
        else if (a == "--froxel-height" && i + 1 < argc) {
            o.froxeHeight = static_cast<float>(std::atof(argv[++i]));
            if (!(o.froxeHeight > 0.0f) || !std::isfinite(o.froxeHeight)) {
                std::cerr << "invalid --froxel-height: expect positive number\n";
                std::exit(1);
            }
        }
        else if (a == "--froxel-far" && i + 1 < argc) {
            o.froxeFar = static_cast<float>(std::atof(argv[++i]));
            if (!(o.froxeFar > 4.0f) || !std::isfinite(o.froxeFar)) {
                std::cerr << "invalid --froxel-far: expect number > 4\n";
                std::exit(1);
            }
        }
        else if (a == "--froxel-phase" && i + 1 < argc) {
            o.froxePhase = static_cast<float>(std::atof(argv[++i]));
            if (!(o.froxePhase >= 0.0f && o.froxePhase < 0.99f) || !std::isfinite(o.froxePhase)) {
                std::cerr << "invalid --froxel-phase: expect [0, 0.99)\n";
                std::exit(1);
            }
        }
        // M-GIV1：键方向灯阴影注入（缺省 0 = M-GIV0 零扰动）
        else if (a == "--froxel-shadow" && i + 1 < argc) {
            o.froxeShadow = static_cast<float>(std::atof(argv[++i]));
            if (!(o.froxeShadow == 0.0f || o.froxeShadow == 1.0f)) {
                std::cerr << "invalid --froxel-shadow: expect 0 or 1\n";
                std::exit(1);
            }
        }
        else if (a == "--scene-nanite" && i + 1 < argc) {                  // M-ASG2：场景模式显式 nanite pulling 链
            o.sceneNanite = argv[++i];
            if (o.sceneNanite.empty()) {
                std::cerr << "invalid --scene-nanite: empty spec\n";
                std::exit(1);
            }
        }
        else if (a == "--toon-tint" && i + 1 < argc) {                     // M-ASG0：暗部偏色 r,g,b[,strength]
            const std::string v = argv[++i];
            float tk[4] = {1.0f, 1.0f, 1.0f, 0.0f};
            int n = 0;
            size_t pos = 0;
            while (n < 4 && pos < v.size()) {
                size_t next = v.find(',', pos);
                const std::string tok = (next == std::string::npos) ? v.substr(pos) : v.substr(pos, next - pos);
                char* end = nullptr;
                const double d = std::strtod(tok.c_str(), &end);
                if (!end || *end != '\0' || tok.empty() || d < 0.0 || d > 1.0) {
                    std::cerr << "invalid --toon-tint '" << v
                              << "' (expected r,g,b[,strength] each in [0,1])\n";
                    std::exit(1);
                }
                tk[n++] = static_cast<float>(d);
                if (next == std::string::npos) { pos = v.size(); break; }   // 末段：消费到串尾，防误报 trailing check
                pos = next + 1;
            }
            if (n < 3 || pos < v.size()) {
                std::cerr << "invalid --toon-tint '" << v
                          << "' (expected r,g,b[,strength] each in [0,1])\n";
                std::exit(1);
            }
            o.toonTint[0] = tk[0]; o.toonTint[1] = tk[1]; o.toonTint[2] = tk[2];
            o.toonTintStrength = tk[3];
        }
        else if (a == "--outline-color" && i + 1 < argc) {                 // M-ASG0：描边色 r,g,b
            const std::string v = argv[++i];
            float ck[3] = {0.05f, 0.05f, 0.05f};
            int n = 0;
            size_t pos = 0;
            while (n < 3 && pos < v.size()) {
                size_t next = v.find(',', pos);
                const std::string tok = (next == std::string::npos) ? v.substr(pos) : v.substr(pos, next - pos);
                char* end = nullptr;
                const double d = std::strtod(tok.c_str(), &end);
                if (!end || *end != '\0' || tok.empty() || d < 0.0 || d > 1.0) {
                    std::cerr << "invalid --outline-color '" << v
                              << "' (expected r,g,b each in [0,1])\n";
                    std::exit(1);
                }
                ck[n++] = static_cast<float>(d);
                if (next == std::string::npos) { pos = v.size(); break; }   // 末段：消费到串尾，防误报 trailing check
                pos = next + 1;
            }
            if (n < 3 || pos < v.size()) {
                std::cerr << "invalid --outline-color '" << v
                          << "' (expected r,g,b each in [0,1])\n";
                std::exit(1);
            }
            o.outlineColor[0] = ck[0]; o.outlineColor[1] = ck[1]; o.outlineColor[2] = ck[2];
        }
        else if (a == "--shadow-hw") {                                     // M-ASG0：硬件比较 PCF（DX12；Vulkan 回落）
            o.shadowHw = true;
        }
        else if (a == "--obj-attrs" && i + 1 < argc) {                     // M-ASG1：ECS 逐实例属性表 JSON
            o.objAttrsFile = argv[++i];
            if (o.objAttrsFile.empty()) {
                std::cerr << "invalid --obj-attrs (expected <json path>)\n";
                std::exit(1);
            }
        }
        else if (a == "--prim-mode" && i + 1 < argc) {                     // M-ASG1：glTF 逐 prim 着色模式
            const std::string v = argv[++i];
            const auto colon = v.find(':');
            char* end = nullptr;
            const long idx = colon == std::string::npos
                ? -1 : std::strtol(v.substr(0, colon).c_str(), &end, 10);
            if (colon == std::string::npos || !end || *end != '\0' || idx < 0) {
                std::cerr << "invalid --prim-mode '" << v << "' (expected <primIdx>:<mode>)\n";
                std::exit(1);
            }
            char* end2 = nullptr;
            const long md = std::strtol(v.substr(colon + 1).c_str(), &end2, 10);
            if (!end2 || *end2 != '\0' || md < 0 || md > 6) {
                std::cerr << "invalid --prim-mode '" << v << "' (mode in [0,6])\n";
                std::exit(1);
            }
            o.primModes.emplace_back(static_cast<std::uint32_t>(idx),
                                     static_cast<std::uint32_t>(md));
        }
        else if (a == "--tod" && i + 1 < argc) {                           // M-ASG1 §3：TOD 时刻（小时）
            const std::string v = argv[++i];
            char* end = nullptr;
            const double h = std::strtod(v.c_str(), &end);
            if (!end || *end != '\0' || h < 0.0 || h >= 24.0) {
                std::cerr << "invalid --tod '" << v << "' (expected hour in [0,24))\n";
                std::exit(1);
            }
            o.todHour = h;
        }
        else if (a == "--tod-curve" && i + 1 < argc) {                     // M-ASG1 §3：TOD 曲线 JSON
            o.todCurveFile = argv[++i];
            if (o.todCurveFile.empty()) {
                std::cerr << "invalid --tod-curve (expected <json path>)\n";
                std::exit(1);
            }
        }
    }
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        // GIV2b（判定 1=A）：history 并轨 + lumDelta 自适应。不进下方 else-if 链：
        // 该链已达 MSVC C1061 块嵌套极限（HEAD 184 分支恰过，链内加分支即挂），
        // 故用链外前置 if+continue（普通 if 不占嵌套深度）。
        if (a == "--filter-sync") { o.filterSync = true; continue; }
        if (a == "--filter-lumdelta" && i + 1 < argc) {
            o.filterLumSigma = static_cast<float>(std::atof(argv[++i]));
            continue;
        }
        // GIV2b Phase 2：城市链 + 城市 filter 验收尺（同上，链外）。
        if (a == "--gi") { o.cityGi = true; continue; }
        if (a == "--city-filter") { o.cityFilter = true; continue; }
        if (a == "--selftest") o.selftest = true;
        else if (a == "--editor-bridge") o.editorBridge = true;   // M-E2：外置编辑器嵌入
        else if (a == "--editor-endpoint" && i + 1 < argc) o.editorEndpoint = argv[++i]; // M-E6
        else if (a == "--view-id" && i + 1 < argc) o.viewId = argv[++i];                 // M-E6
        else if (a == "--help") o.help = true;
        else if (a == "--no-debug") o.debug = false;
        else if (a == "--pbr-naive") o.pbrNaive = true;   // pbr-direct：验收对照（过亮的错误路径）
        else if (a == "--probe-gather") o.probeGather = true;   // M10.2：final gather 态
        else if (a == "--probe-adaptive-dots") o.probeAdaptiveDots = true;  // M14C1：布点显示
        else if (a == "--probe-adaptive-nospawn") o.probeAdaptiveNoSpawn = true;  // M14C2：spawn 池总开关（验收仪表）
        else if (a == "--probe-sky-fixup-off") o.probeSkyFixupOff = true;  // M14C3：天空质量门反向关
        else if (a == "--probe-base-res" && i + 1 < argc)   // M14C1：0 级 cascade 分辨率（4..32），probe(8) 同网格验收对照用
            o.probeBaseRes = std::clamp(std::atoi(argv[++i]), 4, 32);
        // M10.3：--compare 右半参考图 / --sky-bg 解析天穹背景（Q14-2/Q14-4 拍板）。
        else if (a == "--compare" && i + 1 < argc) o.comparePath = argv[++i];
        else if (a == "--sky-bg") o.skyBg = true;
        else if (a == "--cache-viz-radiance") o.cacheVizRadiance = true;  // M11.1
        else if (a == "--ssr") o.ssr = true;   // M-WAT0（water 轨）：SSR 反射开关
        // M11.2：探针命中查缓存（默认关）+ 灯强度缩放（关灯余晖取证）。
        else if (a == "--probe-cache-bounce") o.probeCacheBounce = true;
        else if (a == "--probe-light-scale" && i + 1 < argc)
            o.probeLightScale = static_cast<float>(std::atof(argv[++i]));
        // M-WEA1：天气链开关（seed>=0 开启；t 固定时刻；preset 可选锁态）。
        else if (a == "--weather-seed" && i + 1 < argc)
            o.weatherSeed = std::atoi(argv[++i]);
        else if (a == "--weather-t" && i + 1 < argc)
            o.weatherT = std::atof(argv[++i]);
        else if (a == "--weather-preset" && i + 1 < argc)
            o.weatherPreset = argv[++i];
        // 2026-11-30：--clear-color r,g,b[,a]（官方黑底对拍口径）
        else if (a == "--clear-color" && i + 1 < argc) {
            std::string v(argv[++i]);
            float vals[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            int n = 0;
            size_t pos = 0;
            while (pos <= v.size() && n < 4) {
                const size_t nx = v.find(',', pos);
                const std::string tok = v.substr(pos, nx == std::string::npos ? std::string::npos : nx - pos);
                if (!tok.empty()) vals[n++] = static_cast<float>(std::atof(tok.c_str()));
                if (nx == std::string::npos) break;
                pos = nx + 1;
            }
            if (n >= 3) {
                o.clearColor[0] = vals[0]; o.clearColor[1] = vals[1];
                o.clearColor[2] = vals[2]; o.clearColor[3] = vals[3];
                o.clearColorSet = true;
            }
        }
        // M-WEA2：雾参数手调（仅 --weather-seed 开启时生效）
        else if (a == "--weather-fog-density" && i + 1 < argc)
            o.weatherFogDensity = std::atof(argv[++i]);
        else if (a == "--weather-fog-height" && i + 1 < argc)
            o.weatherFogHeight = std::atof(argv[++i]);
        else if (a == "--weather-t-step" && i + 1 < argc)
            o.weatherTStep = std::atof(argv[++i]);
        else if (a == "--weather-wetness" && i + 1 < argc)
            o.weatherWetness = std::atof(argv[++i]);
        else if (a == "--probe-cache-diag") o.probeCacheDiag = true;
        else if (a == "--probe-atlas-dump") o.probeAtlasDump = true;
        else if (a == "--probe-place-readback" && i + 1 < argc)
            o.probePlaceReadback = argv[++i];
        // S12 M12.0/M12.1：时域累积 + 空间联合双边参数（仅 --mode filter 消费；
        // 拒绝层留 M12.2，空间层默认关以保持 M12.0 基线零重拍）。
        else if (a == "--temporal-alpha" && i + 1 < argc)
            o.temporalAlpha = static_cast<float>(std::atof(argv[++i]));
        else if (a == "--temporal-history-max" && i + 1 < argc)
            o.temporalHistoryMax = static_cast<int>(std::atol(argv[++i]));
        else if (a == "--temporal-off") o.temporalEnable = false;
        // S12 验收：合成图在本场景结构性读不到 GI 变化 → 直出累积 GI 分量
        //（M11.2 --probe-atlas-dump 同款方法论，默认关，非 filter 态零副作用）。
        else if (a == "--filter-gi-dump") o.filterGiDump = true;
        // S12 M12.1（Q12-C A）：显式开启空间层（默认关）。
        else if (a == "--spatial") o.filterSpatial = true;
        // S12 M12.2（Q12-B 续拍 B1）：拒绝层 + 阈值（默认关 / 0.01）。
        else if (a == "--filter-reject") o.filterReject = true;
        else if (a == "--reject-threshold" && i + 1 < argc)
            o.rejectThreshold = static_cast<float>(std::atof(argv[++i]));
        // GIV2b：--filter-sync / --filter-lumdelta 已移到链外（C1061 极限，见 791 行注）。
        // M-PERF1（Q-P5）：per-pass GPU 计时 HUD + 日志锚（默认关）。
        else if (a == "--pass-timing") o.passTiming = true;
        // M-NL0：bloom post-chain 辉光（缺省关；参数 cvar/CLI 手调语义）。
        else if (a == "--bloom") o.bloomEnable = true;
        else if (a == "--bloom-threshold" && i + 1 < argc)
            o.bloomThreshold = std::atof(argv[++i]);
        else if (a == "--bloom-weight" && i + 1 < argc)
            o.bloomWeight = std::atof(argv[++i]);
        // M-NL1：godrays 体积光柱（缺省关；GPU Gems 3 屏幕空间口径）。
        else if (a == "--godrays") o.godraysEnable = true;
        // M-AA0：主画面 TAA（缺省关；jitter+velocity+history 累积，docs/M-AA0-PLAN.md）。
        else if (a == "--taa") o.taaEnable = true;
        else if (a == "--godrays-weight" && i + 1 < argc)
            o.godraysWeight = std::atof(argv[++i]);
        // M-RT0：后视镜 render-to-texture（--mirror，缺省关）。
        else if (a == "--mirror") o.mirrorEnable = true;
        // M8.1：TLAS 实例每帧 spin / RayQuery 探针（仅 dag/hiz 等 BLAS 就位模式生效）。
        else if (a == "--tlas-spin") o.tlasSpin = true;
        else if (a == "--tlas-probe") o.tlasProbe = true;
        else if (a == "--cluster-blas") o.clusterBlas = true;
        else if (a == "--water") o.water = true;        // M-WAT1
        else if (a == "--water-noreflect") o.waterNoReflect = true;  // M-WAT2 验收 A/B
        else if (a == "--water-norefract") o.waterNoRefract = true;  // M-WAT2 验收 A/B
        else if (a == "--water-noshore") o.waterNoShore = true;      // M-WAT3 验收 A/B
        else if (a == "--vsm") o.vsm = true;   // M15.0：VSM（仅 --mode shadow 生效）
        else if (a == "--vsm-panel") o.vsmPanel = true;   // M15.1：VSM 占用面板（需 --vsm）
        else if (a == "--vsm-rayref") o.vsmRayRef = true; // M15.1：同 blob 射线基准（需 --vsm）
        else if (a == "--rt-debug" && i + 1 < argc) {   // M8.2：rt 模式调试可视化档
            const std::string v = argv[++i];
            if (v == "dist" || v == "0") o.rtDebugMode = 0;
            else if (v == "id" || v == "1") o.rtDebugMode = 1;
            else {
                std::cerr << "invalid --rt-debug '" << v << "' (expected dist|id)\n";
                std::exit(1);
            }
        }
        else if (a == "--hud") { o.hudSet = true; o.hudEnabled = true; }
        else if (a == "--no-hud") { o.hudSet = true; o.hudEnabled = false; }
        else if (a == "--mode" && i + 1 < argc) o.modeText = argv[++i];
        else if (a == "--lod" && i + 1 < argc) {
            // M2.3：层号必须是十进制整数；越界（相对的层数上限）在 renderer 探测后
            // 再报错——这里只拒绝非数字与负数，绝不静默落回 0。
            const std::string v = argv[++i];
            char* end = nullptr;
            const long n = std::strtol(v.c_str(), &end, 10);
            if (!end || *end != '\0' || n < 0) {
                std::cerr << "invalid --lod '" << v << "' (expected an integer >= 0)\n";
                std::exit(1);
            }
            o.lod = static_cast<int>(n);
        }
        else if (a == "--dag-group" && i + 1 < argc) {
            // M3.2：dag-top 模式初始下钻组。-1 = 纯顶层；其它负数/非数字直接拒
            // （组数上限在 renderer 侧探测后校验，同样绝不静默落回 -1）。
            const std::string v = argv[++i];
            char* end = nullptr;
            const long n = std::strtol(v.c_str(), &end, 10);
            if (!end || *end != '\0' || n < -1) {
                std::cerr << "invalid --dag-group '" << v << "' (expected an integer >= -1)\n";
                std::exit(1);
            }
            o.dagGroup = static_cast<int>(n);
        }
        else if (a == "--cut-thr" && i + 1 < argc) {
            // M5.1：dag 模式屏幕误差阈值（px）。必须为正数；截图回归靠它定死选层。
            const std::string v = argv[++i];
            char* end = nullptr;
            const double d = std::strtod(v.c_str(), &end);
            if (!end || *end != '\0' || !(d > 0.0)) {
                std::cerr << "invalid --cut-thr '" << v << "' (expected a number > 0)\n";
                std::exit(1);
            }
            o.cutThresholdPx = static_cast<float>(d);
        }
        else if (a == "--model" && i + 1 < argc) {
            o.modelFile = argv[++i];
            o.modelSet = true;
        }
        else if (a == "--scene" && i + 1 < argc) {
            // M-E1b.0：ECS 场景文件（World::serialise 的 JSON）。路径按传入直读
            //（不是 assets 白名单资产）；ASCII + 存在性校验在 runScene 落地，
            // 失败走用法错误码 2。
            o.scenePath = argv[++i];
        }
        else if (a == "--preview") {
            // M-E7：预览小场景糖旗标（mode/scenePath 生效逻辑在 parseViewMode 前，
            // 见 main() 末段；显式 --mode/--scene 仍可覆盖，便于自定义布景）。
            o.preview = true;
        }
        else if (a == "--preview-model" && i + 1 < argc) {
            // M-E7：覆写 preview-model 实体的 meshFile（.glb 白名单在 runScene
            // 替换点校验，与 scene 链同口径；坏名 exit 1 不静默）。
            o.previewModel = argv[++i];
        }
        else if (a == "--traffic-city" && i + 1 < argc) {
            // P8 M-T3：城市交通模式（TRAFFIC-PLAN §11.2）。DIR 须含
            // city.scene.engine + roadnet.json；scenePath 推导为
            // <DIR>/city.scene.engine，主路径校验照常生效。DIR 的 ASCII +
            // 存在性在这里显式校验（runScene 只见推导后的 scene 路径）。
            o.trafficCityDir = argv[++i];
            for (const char c : o.trafficCityDir) {
                const auto u = static_cast<unsigned char>(c);
                if (u < 0x20 || u > 0x7E) {
                    std::cerr << "invalid --traffic-city: path must be printable ASCII\n";
                    std::exit(1);
                }
            }
            std::error_code ec;
            if (!std::filesystem::is_directory(
                    std::filesystem::path(o.trafficCityDir), ec) || ec) {
                std::cerr << "invalid --traffic-city: not a directory: "
                          << o.trafficCityDir << "\n";
                std::exit(1);
            }
            o.scenePath =
                (std::filesystem::path(o.trafficCityDir) /
                 "city.scene.engine").string();
            o.tickMode = "serial";   // 交通模式隐含逐帧 tick（§11.2）
        }
        else if (a == "--traffic-steps" && i + 1 < argc) {
            const int n = std::atoi(argv[++i]);
            if (n < 0 || n > 600) {
                std::cerr << "invalid --traffic-steps (expected 0..600)\n";
                std::exit(1);
            }
            o.trafficSteps = n;
        }
        else if (a == "--traffic-seed" && i + 1 < argc) {
            o.trafficSeed = std::strtoull(argv[++i], nullptr, 10);
        }
        else if (a == "--editor" && i + 1 < argc) {
            // T1：材质图编辑器（material_graph v1 文本文件）。
            o.editorGraph = argv[++i];
        }
        else if (a == "--nav-panel") {
            // M-N2：NavMesh 调参/五阶段面板（默认 --model 几何为烘焙输入）。
            o.navPanelOn = true;
        }
        else if (a == "--nav-crowd") {
            // M-N6 Q6-2：独立模式，复用 NavPanel 的 POD / ImDrawList 俯视画布
            // 画 NavMesh 线框 + 多 Agent 圆点 + 轨迹。cvar 注册沿用面板路径，
            // 但 crowd 模式下 navPanelSync 跳过全部参数双向同步。
            o.navCrowdOn = true;
            o.navPanelOn = true;
        }
        else if (a == "--nav-crowd-agents" && i + 1 < argc) {
            const int n = std::atoi(argv[++i]);
            if (n < 1 || n > 8) {
                std::cerr << "invalid --nav-crowd-agents (expected 1..8)\n";
                std::exit(1);
            }
            o.navCrowdAgents = n;
        }
        else if (a == "--nav-crowd-steps" && i + 1 < argc) {
            const int n = std::atoi(argv[++i]);
            if (n < 1 || n > 600) {
                std::cerr << "invalid --nav-crowd-steps (expected 1..600)\n";
                std::exit(1);
            }
            o.navCrowdSteps = n;
        }
        else if (a == "--nav-model" && i + 1 < argc) {
            // M-N3 补充：只换面板烘焙输入，不动渲染模型（--model 仍需可贴图资产）。
            o.navModelFile = argv[++i];
        }
        else if (a == "--cull" && i + 1 < argc) {
            const std::string v = argv[++i];
            o.cullBack = (v != "none" && v != "off" && v != "0");
        } else if (a == "--camera" && i + 1 < argc) {
            o.cameraMode = argv[++i];
            if (o.cameraMode != "orbit" && o.cameraMode != "free" &&
                o.cameraMode != "chase" && o.cameraMode != "track") {
                std::cerr << "invalid --camera '" << o.cameraMode
                          << "' (expected orbit|free|chase|track)\n";
                o.help = true;
            }
        } else if (a == "--camera-track" && i + 1 < argc) {
            o.cameraTrack = argv[++i];
        } else if (a == "--frustum" && i + 1 < argc) {
            // M4.1：GPU 视锥剔除开关（仅 cull 模式消费；off = 恒等可见列表，M4.0 行为）。
            const std::string v = argv[++i];
            if (v == "on" || v == "1" || v == "true") o.frustumOn = true;
            else if (v == "off" || v == "0" || v == "none" || v == "false") o.frustumOn = false;
            else {
                std::cerr << "invalid --frustum '" << v << "' (expected on|off)\n";
                std::exit(1);
            }
        } else if (a == "--hiz" && i + 1 < argc) {
            // M6.2：Hi-Z 遮蔽剔除开关（仅 hiz 模式消费；off = 只做视锥/误差遍历，
            // 退化可验证——UE r.Nanite.Culling.HZB 同定位；缺省 on）。
            const std::string v = argv[++i];
            if (v == "on" || v == "1" || v == "true") o.hizOn = true;
            else if (v == "off" || v == "0" || v == "none" || v == "false") o.hizOn = false;
            else {
                std::cerr << "invalid --hiz '" << v << "' (expected on|off)\n";
                std::exit(1);
            }
        } else if (a == "--vis-viz" && i + 1 < argc) {
            // M7.0：vis buffer 解码档（仅 visbuf 模式消费；其它模式恒 0 不读）。
            const std::string v = argv[++i];
            if (v == "cluster" || v == "0") o.visVizMode = 0;
            else if (v == "triangle" || v == "tri" || v == "1") o.visVizMode = 1;
            else {
                std::cerr << "invalid --vis-viz '" << v << "' (expected cluster|triangle)\n";
                std::exit(1);
            }
        }
        // C1061 修复：这条参数链太长（>128 层嵌套），从 --shading 起拆成第二条
        // 独立语句。全部为 a == "--xxx" 精确匹配，不会与上半段双处理。
        if (a == "--shading" && i + 1 < argc) {
            const std::string v = argv[++i];
            o.shading = -1;
            o.shadingSet = true;
            for (int s = 0; s < kShadingCount; ++s)
                if (v == shadingName(s)) o.shading = s;
            if (o.shading < 0) {
                // 也接受 0..3；除此之外一律报错退出，绝不静默落回 textured
                char* end = nullptr;
                const long n = std::strtol(v.c_str(), &end, 10);
                if (end && *end == '\0' && n >= 0 && n < kShadingCount) o.shading = static_cast<int>(n);
            }
            if (o.shading < 0 || o.shading >= kShadingCount) {
                std::cerr << "unknown --shading '" << v << "'. available: "
                          << "textured, normal, uv, tri-id\n";
                std::exit(1);
            }
        } else if (a == "--wireframe") {
            o.wireframe = true;
        } else if (a == "--particles") {           // M-PT0：粒子叠加层（instanced billboard 喷泉）
            o.particles = true;
        } else if (a == "--rmlui-demo") {         // M-UI0：RmlUi UI 层（声明式文档 + 热重载 + F8 调试器）
            o.rmluiDemo = true;
        } else if (a == "--sprite-demo") {        // M-SP1：世界空间 2D 精灵 demo（多图集 + 逐桶 draw）
            o.spriteDemo = true;
        } else if (a == "--rmlui-click" && i + 1 < argc) { // M-UI0：无头合成点击（验收用）
            if (std::sscanf(argv[++i], "%d,%f,%f", &o.rmluiClickFrame, &o.rmluiClickX, &o.rmluiClickY) != 3) {
                std::cerr << "invalid --rmlui-click (expected frame,x,y)\n";
                std::exit(1);
            }
        } else if (a == "--nfx" && i + 1 < argc) { // M-PT1：.nfx v1 加载（隐含 --particles）
            o.nfxPath = argv[++i];
            o.particles = true;
        } else if (a == "--physics-debug") {       // M-P3：物理调试叠加层（Jolt 碰撞形状线框）
            o.physicsDebug = true;
        } else if (a == "--physics-scenario" && i + 1 < argc) {   // M-P3：场景选择（0 = 落体盒/球/胶囊）
            o.physicsScenario = std::atoi(argv[++i]);
        } else if (a == "--physics-seed" && i + 1 < argc) {       // M-P3：随机种子（当前仅记录）
            o.physicsSeed = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (a == "--console" && i + 1 < argc) {   // M-C1：初始开关（on|off）
            const std::string v = argv[++i];
            if (v == "on" || v == "1") o.consoleOpen = true;
            else if (v == "off" || v == "0") o.consoleOpen = false;
            else {
                std::cerr << "invalid --console '" << v << "' (expected on|off)\n";
                std::exit(1);
            }
        } else if (a == "--console-exec" && i + 1 < argc) {  // M-C1：启动时执行的命令行
            o.consoleExecLines.push_back(argv[++i]);
        } else if (a == "--console-type" && i + 1 < argc) {  // M-C1：输入行预填（补全演示）
            o.consolePrefill = argv[++i];
        } else if (a == "--tick" && i + 1 < argc) {   // M-E1b.5：off|serial|parallel
            o.tickMode = argv[++i];
            if (o.tickMode != "off" && o.tickMode != "serial" && o.tickMode != "parallel") {
                std::cerr << "invalid --tick '" << o.tickMode << "' (expected off|serial|parallel)\n";
                std::exit(1);
            }
        } else if (a == "--yaw" && i + 1 < argc) {
            o.yawDeg = static_cast<float>(std::atof(argv[++i]));
        } else if (a == "--pitch" && i + 1 < argc) {
            o.pitchDeg = static_cast<float>(std::atof(argv[++i]));
        } else if (a == "--orbit-speed" && i + 1 < argc) {
            o.orbitSpeed = static_cast<float>(std::atof(argv[++i]));
        } else if (a == "--orbit-dist-speed" && i + 1 < argc) {
            o.orbitDistSpeed = static_cast<float>(std::atof(argv[++i]));
        } else if (a == "--screenshot-seq" && i + 1 < argc) {
            o.screenshotSeqDir = argv[++i];
        } else if (a == "--dist" && i + 1 < argc) {
            o.distance = static_cast<float>(std::atof(argv[++i]));
            o.distSet = true;
        } else if (a == "--fov" && i + 1 < argc) {
            // M-IBL 对拍：垂直 FOV 度数（官方参考截图同取景用；交互里仍走
            // cam.fov CVar，此处只是 CLI 直传）。
            o.fovYDegrees = static_cast<float>(std::atof(argv[++i]));
            o.fovSet = true;
        } else if (a == "--pivot" && i + 1 < argc) {   // M-NG1 跟进：x,z（nmesh 局部空间）
            if (std::sscanf(argv[++i], "%f,%f", &o.pivotX, &o.pivotZ) == 2)
                o.pivotSet = true;
        } else if (a == "--pivot-y" && i + 1 < argc) { // 效果对齐：轨道 pivot 的 Y（贴地资产球心）
            o.pivotY = static_cast<float>(std::atof(argv[++i]));
            o.pivotYSet = true;
        } else if (a == "--anim-time" && i + 1 < argc) {
            // M-A5：固定蒙皮动画时间（秒，clip 内循环采样）——截图确定性与验收用。
            o.animTimeSet = true;
            o.animTime = static_cast<float>(std::atof(argv[++i]));
        } else if (a == "--fixed-dt" && i + 1 < argc) {
            // M-GL1：钉渲染帧 dt（毫秒，>0）。供 GameClock 双帧模型的对拍确定性。
            const double v = std::atof(argv[++i]);
            if (!(v > 0.0)) {
                std::cerr << "invalid --fixed-dt (expected positive ms)\n";
                std::exit(1);
            }
            o.fixedDtMs = v;
        } else if (a == "--interp") {
            // M-GL3：渲染帧插值开关（见 Options::interp 注释）。
            o.interp = true;
        } else if (a == "--script" && i + 1 < argc) {
            // M-GL4：脚本示例工程目录（scene 模式装载脚本宿主 + OnTick 接逻辑帧）。
            o.scriptProject = argv[++i];
        } else if (a == "--script-type" && i + 1 < argc) {
            o.scriptType = argv[++i];
        } else if (a == "--script-bootstrap" && i + 1 < argc) {
            o.scriptBootstrap = argv[++i];
        } else if (a == "--prop-panel") {
            // P8 M-SC10：脚本属性面板（additive；[Prop] 描述表 + PropGet/PropSet 通道）。
            o.propPanelOn = true;
        } else if (a == "--screenshot" && i + 1 < argc) {
            o.screenshot = true;
            o.screenshotPath = argv[++i];
        } else if (a == "--color" && i + 1 < argc) {
            o.color = std::atoi(argv[++i]) % kColorCount;
        } else if (a == "--frames" && i + 1 < argc) {
            o.frames = std::max(1, std::atoi(argv[++i]));
            o.framesExplicit = true;
        } else if (a == "--input-demo") {
            // P8 M-I2：注入脚本开关；可选起始迭代号（1-based，缺省 5；仅 input-hud
            // 模式消费）。无值形式兼容 flag 直跟其它 --arg 的用法。
            o.inputDemo = true;
            if (i + 1 < argc && argv[i + 1][0] != '-')
                o.inputDemoStart = std::max(1, std::atoi(argv[++i]));
        } else if (a == "--drive-demo") {
            o.driveDemo = true;
        } else if (a == "--free-demo") {
            o.freeDemo = true;   // M-CAM5：自由相机确定性飞行脚本（仅 runNormal 消费）
        } else if (a == "--drive-hud") {
            o.driveHud = true;
        } else if (a == "--net-server" && i + 1 < argc) {   // NET M-NET2
            o.netServer = true;
            o.netPort = std::atoi(argv[++i]);
        } else if (a == "--net-client" && i + 1 < argc) {   // NET M-NET2
            o.netClient = true;
            o.netAddress = argv[++i];
        } else if (a == "--interp-delay" && i + 1 < argc) { // NET M-NET3
            o.interpDelay = static_cast<float>(std::atof(argv[++i]));
        } else if (a == "--profiling-hud") {
            o.profilingHud = true;   // M-TR0：独立性能统计窗口，默认关
        } else if (a == "--capture-frame" && i + 1 < argc) {  // M-TR2
            const int n = std::atoi(argv[++i]);
            if (n < 1) {
                std::cerr << "invalid --capture-frame '" << n
                          << "' (expected an integer >= 1)\n";
                std::exit(1);
            }
            o.captureFrame = n;
        } else if (a == "--size" && i + 1 < argc) {
            int w = 0, h = 0;
            if (std::sscanf(argv[++i], "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
                o.width = w; o.height = h; o.sizeSet = true;
            }
        } else if (a == "--resize" && i + 1 < argc) {
            int w = 0, h = 0;
            if (std::sscanf(argv[++i], "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
                o.resize = true; o.resizeWidth = w; o.resizeHeight = h;
            }
        }
    }
    // 截图模式默认小窗口：两后端 PNG 逐像素对照，跑得快、文件小。
    if (o.screenshot && !o.sizeSet) { o.width = 640; o.height = 360; }
    // M-PTR0：--pathtrace <spp> 隐含 --mode reference；spp 总量换算帧数
    //（64 spp/frame = samplesPerFrame_ 设计常量，scene.hpp 同源注释）。
    // 显式 --frames 优先（可跑更多帧继续收敛）；否则按 spp 换算。
    if (o.pathtraceSpp > 0) {
        // 注意：main 流程会用 --mode 文本重新 parseViewMode 覆写 o.mode（7826 行），
        // 所以这里必须覆写 modeText 而非只改 o.mode——否则覆写被洗掉（M-PTR0 实测坑）。
        o.mode     = nl::core::ViewMode::Reference;
        o.modeText = "reference";
        if (!o.framesExplicit)
            o.frames = (o.pathtraceSpp + 63) / 64;
    }
    if (o.frames < 1) o.frames = 1;
    if (!o.hudSet) o.hudEnabled = !o.screenshot;
    // M-N3 补充：未显式 --nav-model 时沿用 --model（M-N2 零回归）。
    if (o.navModelFile.empty()) o.navModelFile = o.modelFile;
    return o;
}

} // namespace nl::renderer::detail
