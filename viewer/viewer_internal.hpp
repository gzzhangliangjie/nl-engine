// ============================================================================
// viewer_internal.hpp — M-RF1（REFACTOR-PLAN，2026-12-01）：viewer 五 TU 拆分
// 的共享头——Options / 共享常量 / 各 run 与胶水函数声明。ns 由本头提供
//（nl::renderer::detail），各 TU 不再自包 namespace。
#pragma once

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
#include "nl/core/input.hpp"       // P8 M-I2：input-hud 模式（注入路径；单消费者铁律）
#include "nl/core/action_map.hpp"  // P8 M-I2：驾驶映射表（默认组态 + 冻结值快照）
#include "nl/core/window.hpp"
#include "nl/net/Net.hpp"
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

namespace nl::renderer::detail {

struct Options {
    bool selftest   = false;
    bool help       = false;
    bool debug      = true;
    bool screenshot = false;
    bool sizeSet    = false;
    bool resize     = false;
    bool cullBack   = true;   // C 键 / --cull / HUD 复选框控制
    bool frustumOn  = true;   // M4.1：GPU 视锥剔除（--frustum off 走恒等列表 = M4.0 行为）
    bool hizOn      = true;   // M6.2：Hi-Z 遮蔽剔除（--hiz off = 纯视锥/误差遍历，退化可验证）
    int  visVizMode = 0;     // M7.0：visbuf 可视化档（0 cluster / 1 triangle）
    // M8.2：--rt-debug <dist|id>（0 = 命中距离灰度 / 1 = instanceId+triangleId 伪彩）。
    int  rtDebugMode = 0;
    int  shading    = 0;      // M0.8：0 textured / 1 normal / 2 uv / 3 tri-id；M1.3：4 cluster（N 键 / HUD combo）；toon：6
    bool wireframe  = false;  // M0.8：线框（V 键 / --wireframe / HUD 复选框）
    float outlineWidth = 0.0f;  // toon 穿插项：描边壳宽度（--outline <w>，0 = 关）
    bool  outlineScreen = false; // toon 全做：等屏宽描边（--outline-clip <w>，与 --outline 后到者生效）
    float toonSoft = 0.0f;       // toon 全做：色阶软过渡半宽 e（--toon-soft <e>，0 = 硬阶梯保形）
    // M-ASG0：toon 三小项 + 阴影硬件 PCF（全部旗标门控，缺省 = tag toon 旧行为）
    std::string toonRampFile;    // --toon-ramp <path>（raw N×RGBA8；空 = 缺省复刻）
    bool gtao = false;           // M-ASG2：--gtao（nanite deferred 链 GTAO；缺省关零扰动）
    float gtaoRadius = 2.0f;     // M-ASG2：--gtao-radius（AO 世界半径，米；
                                 //  2600m 航拍需 30~100 级，2m 投影 <1px 会 NaN 条纹）
    // M-GIV0：froxel 体积雾（density 缺省 0 = 整链关 = 基线 bytes 零扰动）
    float froxeDensity = 0.0f;   // --froxel-density（消光系数 1/m；>0 开启）
    float froxeHeight  = 60.0f;  // --froxel-height（高度衰减尺度，米）
    float froxeFar     = 150.0f; // --froxel-far（froxel 远平面，米）
    float froxePhase   = 0.3f;   // --froxel-phase（HG 相位 g；0=各向同性）
    float froxeShadow  = 0.0f;   // --froxel-shadow（M-GIV1 键灯阴影注入 0/1；缺省 0）
    bool  wcGiv2a      = false;  // --wc-giv2a（M-GIV2a 世界缓存升级；缺省关）
    std::string sceneNanite;     // --scene-nanite <nmesh1,glb1;nmesh2,glb2;...>
                                 //（场景模式显式 nanite pulling 链，gz-drive 三链接线同款；
                                 //  空 = 既有 forward ECS 路径，bytes 保形）
    float toonTint[3] = {1.0f, 1.0f, 1.0f};   // --toon-tint r,g,b（暗部偏色；白 = 恒等）
    float toonTintStrength = 0.0f;               // --toon-tint 第 4 段（0 = 恒等）
    float outlineColor[3] = {0.05f, 0.05f, 0.05f}; // --outline-color（缺省 = 旧写死近黑）
    bool  shadowHw = false;                      // --shadow-hw（DX12 硬件 PCF；Vulkan 回落）
    // M-ASG1：per-object 混渲/灯组 + TOD（全部旗标门控，缺省 = tag asg-m0 旧行为）
    std::string objAttrsFile;                    // --obj-attrs <json>（ECS 逐实例 mode|group）
    std::vector<std::pair<std::uint32_t, std::uint32_t>> primModes;   // --prim-mode idx:mode（glTF）
    double todHour = -1.0;                       // --tod <小时>（[0,24)；<0 = 关）
    std::string todCurveFile;                    // --tod-curve <json>（缺省 = 内建曲线）
    bool shadingSet = false;  // 用户显式给了 --shading（lod 模式的缺省着色不同）
    bool pbrNaive   = false;  // pbr-direct：--pbr-naive 对照开关（跳过 sRGB->linear，验收证据用）
    bool probeAdaptiveDots = false; // M14C1：--probe-adaptive-dots（adaptive 模式
                                    // 关 gather 画布点，品红 = 自适应探针布点显示）
    bool probeAdaptiveNoSpawn = false; // M14C2：--probe-adaptive-nospawn（g_gAdaptive.z
                                       // 置 0 跳过 spawn 池；禁 spawn ≡ u8 逐位一致验收仪表）
    bool probeSkyFixupOff = false;     // M14C3：--probe-sky-fixup-off（spawn 探针级
                                       // 天空质量门反向关；缺省开 = miss texel 污染修复生效）
    int  probeBaseRes = 16;   // M14C1：--probe-base-res N（4..32；probe(8) 同网格
                              // 验收对照用；HUD probeBaseRes 初值同步此值）
    bool probeGather = false; // M10.2：--probe-gather（probe-viz gather 态，Q13-3；
                              // 默认关保 M10.1 probe-viz 点色行为与 s10-probe 基线保形）
    std::string comparePath;  // M10.3：--compare <png>（Q14-2 右半参考图同屏贴片）
    std::string ktx2Path;     // M-RG1：--ktx2 <file>（BC7 原生上传，右半屏同类贴片）
    bool meshRaster  = false; // M-MS0：--mesh-raster（mesh shader 硬件光栅分支，缺省关）
    bool rectLight   = false; // M-LTC0：--rect-light（ECS 场景追加测试矩形面光，缺省关）
    int  pathtraceSpp = 0;    // M-PTR0：--pathtrace <spp>（路径追踪参考图总样本数，0=关）
    bool skyBg       = false; // M10.3：--sky-bg（Q14-4 背景 = 解析天穹，probe 链生效）
    std::string envFile;      // M-IBL0：--env <hdr>（IBL 环境光 + 天空盒背景，缺省空 = 保形）
    bool dumpEnv = false;     // M-IBL0 诊断：--dump-env（prefilter/LUT 回读统计）
    // 效果对齐 P0-1：--tonemap none|aces|narkowicz（默认 aces=旧行为保形；none=官方默认）
    int  toneMapMode = -1;    // -1=未指定（走旧行为 ACES_HILL=1）；0=NONE 1=ACES 2=NARKOWICZ
    float exposure = 1.0f;    // --exposure（官方 u_Exposure 默认 1）
    bool cacheVizRadiance = false; // M11.1：--cache-viz-radiance（viz 亮度=出射辐照度）
    bool ssr = false;              // M-WAT0（water 轨）：--ssr（pulling 模式 SSR 反射，
                                   //  缺省关 = 冻结基线 bytes）
    bool probeCacheBounce = false; // M11.2：--probe-cache-bounce（命中查缓存，默认关保形）
    float probeLightScale = 1.0f;  // M11.2：--probe-light-scale 0..1（关灯余晖序列）
    // M-WEA1：天气链（Q-WE5 已拍板）。seed <0 = 关（缺省常量保形）；>=0 开启后
    // WeatherState 覆写太阳方向/强度/色温与天穹两色（全链一致）。
    int weatherSeed = -1;          // --weather-seed N
    double weatherT = 0.0;         // --weather-t 秒（固定时刻 = 确定性截图源）
    double weatherTStep = 0.0;     // --weather-t-step 秒/帧（M-WEA3：帧号驱动 t = T + step*frame，
                                   //  大步进跨过渡窗触发帧间差 reject；默认 0 = 固定时刻）
    // 2026-11-30：--clear-color r,g,b[,a] 显式清屏色（官方 Babylon harness
    //   scene.clearColor=(0,0,0,1)；对拍须同口径，否则透射/背景串色）。
    bool  clearColorSet = false;
    float clearColor[4] = {0.05f, 0.08f, 0.15f, 1.0f};
    std::string weatherPreset;     // --weather-preset clear|partly|overcast|rain（可选锁态）
    // M-WEA2（Q-W2-2）：雾参数 CLI 手调（cvar/CLI 手调语义，--probe-light-scale 先例）。
    // <0 = 不覆写（跟随天气模型 profile）；>=0 = 锁定（证据卡放大雾效用）。
    double weatherFogDensity = -1.0;   // --weather-fog-density X（1/m）
    double weatherFogHeight  = -1.0;   // --weather-fog-height Y（m）
    double weatherWetness = -1.0;      // --weather-wetness W（M-WEA3：0..1 锁定；
                                       // <0 = 跟随 ODE 记忆态。同相位湿度对比用）
    float sunIntensity = -1.0f;        // M-EXT0：--sun <f>（<0 不覆写；0 = 官方纯 IBL 口径）
    bool probeCacheDiag = false;   // M11.2：--probe-cache-diag（命中查缓存 RGB 伪彩）
    bool probeAtlasDump = false;   // M11.2：--probe-atlas-dump（irrad atlas 直出，开关自比验收）
    // M-NL0：bloom post-chain 辉光（--bloom，缺省关 → tonemap 复合恒等 bytes 保形）。
    bool bloomEnable = false;      // --bloom
    double bloomThreshold = 0.7;   // --bloom-threshold X（亮部软阈值，亮度空间）
    double bloomWeight = 0.5;      // --bloom-weight X（复合加法权重）
    // M-NL1：godrays 体积光柱（--godrays，缺省关；单光源 = 场景最强点光源）。
    bool godraysEnable = false;    // --godrays
    double godraysWeight = 0.4;    // --godrays-weight X（复合加法权重）
    // M-AA0：主画面 TAA（--taa，缺省关 → 渲染路径零改动、历史基线 bytes 保形）。
    bool taaEnable = false;        // --taa（jitter 注入 mvp + Scene tonemap 前 resolve）
    // M-RT0：后视镜（--mirror，缺省关 → 整条 mirror pass 不建、基线逐字节不变）。
    bool mirrorEnable = false;     // --mirror
    // M-AA1.5：IBL 全局开关热切换（I 键；FrameParams.iblEnable 缺省 true 恒接，
    // 此前 viewer 侧无字段 = 无法运行时切——补字段接 fp，A/B 环境光对比用）。
    bool iblEnable = true;         // I 键（缺省 true = 现状恒接零漂）
    std::string probePlaceReadback;   // M14C1 诊断：--probe-place-readback <path>（place atlas L0 全精度落盘）
    bool tlasSpin   = false;  // M8.1：--tlas-spin（TLAS 实例每帧 spin，光栅化不受影响）
    bool tlasProbe  = false;  // M8.1：--tlas-probe（RayQuery 探针 dispatch + hit t 读回日志）
    bool clusterBlas = false; // M13.0：--cluster-blas（per-cluster BLAS 预建，S13-PLAN M13.0）
    bool water = false;       // M-WAT1：--water（pulling 链水体；缺省关零扰动）
    bool waterNoReflect = false; // M-WAT2：--water-noreflect（composite 反射项归零，验收 A/B 对比）
    bool waterNoRefract = false; // M-WAT2：--water-norefract（折射路径关闭，验收 A/B 对比）
    bool waterNoShore = false;   // M-WAT3：--water-noshore（岸线软化关闭，验收 A/B 对比）
    bool vsm        = false;  // M15.0：--vsm（S15 VSM；仅 --mode shadow 生效）
    bool vsmPanel   = false;  // M15.1：--vsm-panel（VSM 页池占用面板，仅 --vsm 生效）
    bool vsmRayRef  = false;  // M15.1：--vsm-rayref（csDirectVsm 入口射线兜底基准渲染，
                              // 与 VSM 查表同 blob 同本底；vsm-vs-ray 门的对位渲染）
    bool inputDemo  = false;  // P8 M-I2：--input-demo（input-hud 模式的帧序号驱动注入脚本）
    bool mouseCapture = false; // M-I3：--mouse-capture（指针锁定，CapturePermanently 语义；F10 切换，缺省关=零漂移）
    bool pick = false;         // M-I4：--pick（交互拾取：左键点击反投影命中实体，log 锚）
    std::string pickAt;        // M-I4：--pick-at <px,py>（确定性注入拾取，首帧执行；不依赖真实鼠标）
    std::string dropSim;       // M-I5：--drop-sim <path>（模拟文件拖拽，首帧注入同一消费队列）
    bool rmluiDemo  = false;  // M-UI0：--rmlui-demo（RmlUi UI 层，默认关 = 零扰动）
    bool hotReload  = false;  // M-EFF1：--hot-reload（资产热重载监听，默认关 = 零监听零扰动）
    bool spriteDemo = false;  // M-SP1：--sprite-demo（世界空间 2D 精灵 demo，默认关 = 零扰动）
    // M-UI0 验收：无头合成点击（A 类旗标缺省关）。--rmlui-click <frame>,<x>,<y>
    // = 第 frame 帧在 (x,y) 按下、frame+1 释放——走 RmlUi 完整 ProcessMouseButton
    // 管线产出 click（比 DispatchEvent 更真实：含 hover/active 状态与边沿检测）。
    int rmluiClickFrame = -1;
    float rmluiClickX = -100.0f, rmluiClickY = -100.0f;
    bool driveDemo  = false;  // M-D3 Q-D3-2 A：--drive-demo（帧序号驾驶脚本，确定性截图源）
    bool freeDemo   = false;  // M-CAM5：--free-demo（帧序号自由飞行脚本，确定性截图源）
    bool driveHud   = false;  // M-D3 Q-D3-3 A：--drive-hud（默认关的独立参数窗口）
    bool netServer  = false;  // NET M-NET2：--net-server <port>（服务器权威形态）
    int  netPort    = 0;      //   端口（1..65535；非法值由 runNormal 拒绝 exit 2）
    bool netClient  = false;  // NET M-NET2：--net-client <host:port>[,name]
    std::string netAddress;   //   原样保留，runNormal 解析 host/port/name
    float interpDelay = 2.0f; // NET M-NET3：--interp-delay <ticks>（client 插值回看深度，1.0..8.0）
    bool profilingHud = false; // M-TR0：--profiling-hud（默认关的独立性能统计窗口 K1/K5）
    int  captureFrame = 0;     // M-TR2：--capture-frame N（0=关）；RenderDoc 进程内抓第 N 帧，默认关
    std::string cameraMode = "orbit";   // P8 M-CAM b-segment：初始相机模式 orbit|free|chase|track
    std::string cameraTrack;            // --camera-track <file>：track 模式轨迹 tsv
    int  inputDemoStart = 5;  // 脚本起始迭代号（1-based；W@start D@+1 Space@+2 Esc@+3）
    bool hudSet     = false;  // 用户显式给了 --hud / --no-hud
    bool hudEnabled = false;  // 最终值：交互默认开，截图回归默认关
    float cutThresholdPx = 1.0f;  // M5.0/M5.1：cut 阈值 px（--cut-thr 设初值，HUD 滑条双向）
    int  width      = 1280;
    int  height     = 720;
    int  resizeWidth  = 0;
    int  resizeHeight = 0;
    int  color      = 0;
    int  frames     = 8;
    bool framesExplicit = false;              // 显式传了 --frames（无头验证意图：到帧数即退，不依赖 --screenshot）
    float yawDeg    = 12.0f;  // 与 OrbitCamera 默认一致，默认正脸、截图可复现
    float pitchDeg  = 9.2f;
    bool distSet = false;                     // 用户显式给了 --dist（skin 模式缺省距离不同）
    float distance  = 4.2f;
    bool fovSet = false;                      // 用户显式给了 --fov（垂直 FOV 度数）
    float fovYDegrees = 60.0f;
    // 效果对齐：--cam-official = 官方 UserCamera.fitViewToScene(AABB) 取景，
    // 绕开 orbit 相机 dist>=0.45 硬下限（ToyCar 官方 dist≈0.089）。
    bool camOfficial = false;
    // 效果对齐：--cam-direct ex,ey,ez,tx,ty,tz[,fovDeg] 直给机位（glb 内嵌相机
    // 复原用，如 ToyCar Camera002；与 --cam-official 同 setDirect 通道，后者优先级低）。
    bool  camDirectSet = false;
    float camDirect[7] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 45.0f};
    // 效果对齐：--no-env-bg = IBL 环境照常生效但不画天空盒背景（官方样例缺省
    // 画布是纯色 clear，HDR 只喂 IBL）。缺省 false 逐位兼容历史截图。
    bool noEnvBg = false;
    // 效果对齐探针：--env-rot <deg> 显式覆盖环境旋转（缺省走官方 +90°）。
    bool envRotSet = false;
    float envRotDeg = 90.0f;
    // M-NG1 跟进（lm-m0）：--pivot x,z（nmesh 局部空间）把轨道中心挪到建成区。
    // 全城 nmesh recentre 后原点在无楼区，pulling-city 机位需要 pivot 才有内容。
    bool  pivotSet = false;
    float pivotX   = 0.0f;
    float pivotZ   = 0.0f;
    bool  pivotYSet = false;               // 效果对齐：--pivot-y（贴地 glb 球心 y≈0.49）
    float pivotY   = 0.0f;
    std::string screenshotPath;
    float orbitSpeed = 0.0f;               // M11.3：每帧 yaw 增量（度/帧），快速移动压力测试
    float orbitDistSpeed = 0.0f;           // M13.2：每帧 dist 增量（正拉远/负拉近，camera clamp 钳住后恒定），LOD 切换压力测试
    std::string screenshotSeqDir;          // M11.3：逐帧序列截图目录（非空时每帧落 PNG）
    std::string modelFile = "Suzanne.glb";  // M0.7：--model 选 assets/ 下的资产
    bool modelSet = false;                  // M1.3：cluster 模式缺省模型是 Suzanne.nmesh
    std::string scenePath;                  // M-E1b.0：--scene <file>（World JSON，非 assets 资产）
    // M-E7：--preview 预览小场景（拍板「新建专用预览小场景」）。糖旗标：mode 强制
    // scene + scenePath 缺省 assets/scenes/preview.scene.json（显式 --scene 仍优先，
    // 便于自定义预览布景）。材质写回 / 场景树 / 相机 RPC 全部复用 scene 链既有
    // handler，零 renderer 改动；光照经 light.* cvar（反射胶水层，拍板通道）。
    bool preview = false;
    std::string previewModel;               // --preview-model <name>.glb：覆写 preview-model 实体 meshFile
    // P8 M-T3：--traffic-city <DIR>（DIR 含 city.scene.engine + roadnet.json，
    // city-tools/city2engine 产物）。scenePath 自动推导为 <DIR>/city.scene.engine；
    // runScene 反序列化后给 car_* 实体挂 TrafficCarComponent + 注册
    // TrafficCarSystem（TRAFFIC-PLAN §11.2；不指定时逐位走原路径）。
    std::string trafficCityDir;
    int trafficSteps = 0;                   // --traffic-steps <N>：每渲染帧强制 N 个
                                            // 逻辑 tick（截图确定性口径，nav-crowd-steps
                                            // 同款；0 = GameClock 自然节奏）
    std::uint64_t trafficSeed = 12345;      // --traffic-seed <N>：route 生成的 fnv1a64 种子
    // M-E1b.5 渲染用例：--tick off|serial|parallel。off（缺省）= 静态场景（既有
    // 基线零风险）；serial/parallel = 帧循环注册 spin+read 系统并逐帧 tick（固定
    // dt=1/60，截图确定性——parallel/serial 同帧数逐字节一致）。
    std::string tickMode = "off";
    std::string editorGraph;                // T1：--editor <file.mg> 挂材质图编辑器
    bool navPanelOn = false;                // M-N2：--nav-panel 挂 NavMesh 调参面板
    // M-N6 Q1=B：--nav-crowd 独立模式（隐含 navPanelOn，复用其 ImDrawList 画布）。
    // ECS World / NavAgentSystem 只在本模式创建；kStage 不 bump、既有截图不重拍。
    bool navCrowdOn = false;
    int  navCrowdAgents = 4;               // [1, 8]
    int  navCrowdSteps = 1;                // 每渲染帧跑几个固定步（截图 8 帧 ×75 = 600）
    // M-N3 补充：面板烘焙输入可与渲染模型解耦（HizScene.glb 无 baseColor，
    // 不能作 --model）。缺省 = modelFile，M-N2 行为与截图逐字节不变。
    std::string navModelFile;
    std::string modeText = "normal";
    nl::core::ViewMode mode = nl::core::ViewMode::Normal;
    int  lod = 0;             // M2.3：--lod N，lod 模式的初始层（HUD 滑条可再切）
    int  dagGroup = -1;       // M3.2：--dag-group N，dag-top 模式初始下钻组（-1 = 纯顶层）
    // M-A5：skin 模式动画时间（秒）。未指定 = 实时累加；指定 = 固定（截图确定性）。
    bool animTimeSet = false;
    float animTime = 0.0f;
    // M-GL1：--fixed-dt <ms> 把渲染帧 delta 钉成常量（喂 GameClock + 帧统计）。
    // 0 = 关（真实 dt）。截图/对拍确定性用：暂停帧、倍速帧的 PNG 才能逐字节对拍。
    // 优先级：--anim-time > 时钟（animTimeSet 时 skinTime 直接钉值，绕过 GameClock，
    // 既有基线逐字节零风险）；--fixed-dt 只钉「每帧喂多少」，不钉绝对时间。
    double fixedDtMs = 0.0;
    // M-GL3：--interp 渲染帧插值（alpha = accumulator/step，bevy Fixed
    // overstep/timestep 同口径）。渲染专用不回写 sim state；截图模式恒走
    // 不插值原路径（PNG 与不插值逐字节同），插值证据走捕获帧 probe 日志。
    bool interp = false;
    // M-GL4：--script <示例工程目录>（scene 模式）——脚本宿主装载 + 宿主级
    // OnTick 接逻辑帧（nl-script 工具同款产物定位：proj/bin/Debug/net8.0/）。
    // 空串 = 不装载脚本（viewer 默认零脚本依赖）。typeName 缺省推导
    // "NlScript.Examples.<stem>Script, <stem>"；bootstrap 缺省仓库根相对路径。
    std::string scriptProject;                 // --script
    std::string scriptType;                    // --script-type（可省，缺省推导）
    std::string scriptBootstrap = "script/bootstrap/bin/Debug/net8.0/NlScriptBootstrap.dll"; // --script-bootstrap
    // P8 M-SC10：脚本属性面板（additive 独立窗口默认关；--script 装载 [Prop] 表后生效）。
    bool propPanelOn = false;                  // --prop-panel
    // M-C1：开发者控制台（` 呼出）。console 开关 + 预执行命令行 + 输入行预填。
    bool consoleOpen = false;
    std::vector<std::string> consoleExecLines;  // 启动时按序执行（演示/截图证据）
    std::string consolePrefill;                 // 输入行预填（Tab 补全演示）
    bool physicsDebug = false;                   // M-P3：物理调试叠加层（Jolt 碰撞形状线框）
    int  physicsScenario = 0;                    // M-P3：--physics-scenario N
    std::uint32_t physicsSeed = 0;               // M-P3：--physics-seed N（当前仅记录）
    bool particles = false;                      // M-PT0：粒子叠加层（instanced billboard 喷泉）
    std::string nfxPath;                         // M-PT1：.nfx v1 加载（隐含 --particles）
    bool editorBridge = false;                   // M-E2：--editor-bridge 连接外置编辑器（连不上降级单机）
    // M-E6：传输 endpoint（TCP 默认 / 命名管道可选）+ 多视口路由键。
    // 同一编辑器里跑多个 viewer 进程时，各带一个不同 --view-id，各自嵌入独立面板。
    std::string editorEndpoint = "tcp://127.0.0.1:29110";
    std::string viewId = "main";
    // ---- S12 M12.0：GI 分量时域累积（Q12-A 方案 A，仅 --mode filter 消费）----
    // 其它模式缺省值零副作用（T5 保形硬边界：非 filter 的 compose 路径一字不动）。
    float temporalAlpha      = 0.1f;  // 当前帧 GI 权重下限（α 越小历史越重）
    int   temporalHistoryMax = 32;    // 历史长度上限（自适应 α=1/(len+1) 的收敛上限）
    bool  temporalEnable     = true;  // 时间层独立开关（关 = 单层当前帧 GI）
    bool  filterGiDump       = false; // S12 验收：GI 分量直出（ON/OFF 自比的真正对象）
    // S12 M12.1：空间层默认关 → M12.0 的 105 张卡与 hf/MAE 尺子逐字沿用。
    bool  filterSpatial      = false;
    // S12 M12.2：拒绝层默认关（B1 维持不落盘）；阈值写入 g_flags.w，0 = 层关。
    bool  filterReject       = false;
    float rejectThreshold    = 0.01f;
    // GIV2b（判定 1=A）：history 并轨 + lumDelta 自适应，默认关 = S12 基线零漂。
    bool  filterSync         = false;
    float filterLumSigma     = 0.0f;
    // GIV2b Phase 2：城市链 S12 filter 验收尺（--gi 开城市链、--city-filter 开
    // filter 链；时域/空间参数复用上方 S12 字段）。缺省全关 = 基线零漂。
    bool  cityGi             = false;
    bool  cityFilter         = false;
    // M-PERF1：per-pass GPU 计时（Q-P5，默认关 = 渲染路径零变化）。
    bool  passTiming         = false;
};

inline const nl::renderer::ClearColor kColors[] = {
    {0.05f, 0.08f, 0.15f, 1.0f},  // 深蓝
    {0.95f, 0.35f, 0.10f, 1.0f},  // 橙
    {0.10f, 0.65f, 0.35f, 1.0f},  // 绿
    {0.45f, 0.20f, 0.80f, 1.0f},  // 紫
};
inline constexpr int kColorCount = static_cast<int>(sizeof(kColors) / sizeof(kColors[0]));

constexpr int kShadingCount = 12;
inline const char* shadingName(int s) {
    static const char* kNames[kShadingCount] =
        { "textured", "normal", "uv", "tri-id", "cluster", "pbr", "toon",
          "diag1", "diag2", "diag3",
          "diag4",
          "albedo" };   // 7 = d1；8/9 = d2/d3（2026-11-30 停用，输出黑）；10 = diag4（GGX atlas lod 扫描）；11 = albedo（M-CS1 K1 标定卡）
    return (s >= 0 && s < kShadingCount) ? kNames[s] : "?";
}

// --screenshot 回归模式下 HUD 的时序样本固定：实时 FPS 每次都不同，写进 PNG
// 就会让基线 MD5 永远对不上。交互窗口里显示的是真实采样。

constexpr int kFixedSampleCount = 8;
inline constexpr float kFixedSamples[kFixedSampleCount] = {
    16.6f, 16.8f, 16.5f, 16.9f, 16.7f, 16.6f, 17.1f, 16.4f
};

// M0.6：GPU 耗时的固定样本，与 CPU 样本独立——截图回归模式下真实 GPU 计时
// 每次运行都不同，写进 PNG 会毁掉基线 MD5，故固定并在面板标 fixed samples。
inline constexpr float kFixedGpuSamples[kFixedSampleCount] = {
    0.62f, 0.64f, 0.61f, 0.66f, 0.63f, 0.62f, 0.68f, 0.60f
};

// M4.2：cull pass GPU 耗时的固定样本（同上理由；Suzanne 量级剔除段远小于整帧）。
inline constexpr float kFixedCullSamples[kFixedSampleCount] = {
    0.08f, 0.09f, 0.08f, 0.10f, 0.08f, 0.09f, 0.11f, 0.08f
};


// M-UI0：UiSink 实现（转发 Renderer::rml*；--rmlui-demo 时经 uiSetSink 注入
// Bindings，未开 = Ui 导出回 kUiNoSource 不隐式建表）。
struct ViewerRmlUiSink final : nl::script::UiSink {
    nl::renderer::Renderer* renderer = nullptr;
    int loadDocument(const char* path) override {
        return renderer ? renderer->rmlLoadDocument(path) : 0;
    }
    bool closeDocument(int handle) override {
        return renderer && renderer->rmlCloseDocument(handle);
    }
    bool showDocument(int handle, bool show) override {
        return renderer && renderer->rmlShowDocument(handle, show);
    }
    bool elementSetText(int handle, const char* elId, const char* text) override {
        return renderer && renderer->rmlElementSetText(handle, elId, text);
    }
    bool elementGetText(int handle, const char* elId, const char** outText) override {
        return renderer && renderer->rmlElementGetText(handle, elId, outText);
    }
};

struct EditorEmbed {
    nl::editor::RpcBridge bridge;
    bool enabled = false;      // M-E4a：--editor-bridge 且非截图模式才启用泵/重连
    bool connected = false;
    void* engineHwnd = nullptr;
    nl::viewer::ViewerCamera* camera = nullptr;   // M-E3：相机 RPC 的操作目标（两处主循环各 bind 一次）
    std::chrono::steady_clock::time_point nextRetry{};  // M-E4a：重连退避时间点
    // M-E6：endpoint 与多视口路由键（由 --editor-endpoint / --view-id 注入）
    std::string endpoint = "tcp://127.0.0.1:29110";
    std::string viewId = "main";

    void start(void* engineHwnd_, bool enable,
               const std::string& ep = "tcp://127.0.0.1:29110",
               const std::string& vid = "main") {
        engineHwnd = engineHwnd_;
        enabled = enable;
        endpoint = ep;
        viewId = vid.empty() ? "main" : vid;
        if (!enabled) return;
        bridge.registerHandler("engine.echo",
                               [](const nl::editor::RpcValue& p) { return p; });
        bindConsole();   // M-E7：cvar 反射层 RPC（两模式通用，不依赖相机/场景对象）
        tryConnect(/*first=*/true);
    }

    // M-E7：CVar 反射层的编辑器消费口（拍板「参数设置走反射胶水层，不另做一套」）。
    // 光照面板/后续属性面板一律按名字寻址 cvar，不再逐参数手写 RPC handler。
    // 语义对齐绑定面 Engine.cvarGet/cvarSet（exports.api v1 同源口径）：
    //   engine.cvar.list {prefix?} -> [{name,type,value,help}...]
    //   engine.cvar.get  {name}    -> {name,type,value,help}（未知名 error 100）
    //   engine.cvar.set  {name,value} -> {name,value}（类型/格式不符 error 101）
    void bindConsole() {
        auto cvarToMap = [](const nl::core::console::CVar* cv) {
            nl::editor::msgpack::Map m;
            m["name"]  = cv->name();
            m["type"]  = std::string(nl::core::console::cvarTypeName(cv->type()));
            m["value"] = cv->value().toString();
            m["help"]  = cv->help();
            return m;
        };
        bridge.registerHandler("engine.cvar.list", [cvarToMap](const nl::editor::RpcValue& p) -> nl::editor::RpcValue {
            std::string prefix;
            if (p.isMap()) {
                auto it = p.asMap().find("prefix");
                if (it != p.asMap().end() && it->second.isStr()) prefix = it->second.asStr();
            }
            nl::editor::msgpack::Array arr;
            for (const auto& e : nl::core::console::Console::get().allEntries()) {
                if (!e.isCVar) continue;
                if (!prefix.empty() && e.name.compare(0, prefix.size(), prefix) != 0) continue;
                const auto* cv = nl::core::console::Console::get().findCVar(e.name);
                if (!cv) continue;
                arr.push_back(nl::editor::RpcValue(cvarToMap(cv)));
            }
            return nl::editor::RpcValue(std::move(arr));
        });
        bridge.registerHandler("engine.cvar.get", [cvarToMap](const nl::editor::RpcValue& p) -> nl::editor::RpcResult {
            if (!p.isMap()) return nl::editor::RpcError{101, "engine.cvar.get: params must be a map"};
            auto it = p.asMap().find("name");
            if (it == p.asMap().end() || !it->second.isStr())
                return nl::editor::RpcError{101, "engine.cvar.get: missing string field 'name'"};
            const auto* cv = nl::core::console::Console::get().findCVar(it->second.asStr());
            if (!cv) return nl::editor::RpcError{100, "engine.cvar.get: unknown cvar"};
            return nl::editor::RpcValue(cvarToMap(cv));
        });
        bridge.registerHandler("engine.cvar.set", [cvarToMap](const nl::editor::RpcValue& p) -> nl::editor::RpcResult {
            if (!p.isMap()) return nl::editor::RpcError{101, "engine.cvar.set: params must be a map"};
            auto itN = p.asMap().find("name");
            auto itV = p.asMap().find("value");
            if (itN == p.asMap().end() || !itN->second.isStr() ||
                itV == p.asMap().end() || !itV->second.isStr())
                return nl::editor::RpcError{101, "engine.cvar.set: need string fields 'name' and 'value'"};
            auto* cv = nl::core::console::Console::get().findCVar(itN->second.asStr());
            if (!cv) return nl::editor::RpcError{100, "engine.cvar.set: unknown cvar"};
            if (!cv->setFromString(itV->second.asStr()))
                return nl::editor::RpcError{101, "engine.cvar.set: value rejected for type "
                                          + std::string(nl::core::console::cvarTypeName(cv->type()))};
            return nl::editor::RpcValue(cvarToMap(cv));
        });
    }

    // M-E4a/M-E4b：连接 + announce（caps 带窗体像素尺寸与渲染后端名）。
    // 连不上不再永久降级：pump() 每 2s 重试，编辑器后启/重启都能被接管。
    void tryConnect(bool first = false) {
        if (bridge.connect(endpoint)) {
            connected = true;
            nl::editor::msgpack::Map caps;
            RECT rc{};
            if (engineHwnd && GetClientRect(static_cast<HWND>(engineHwnd), &rc)) {
                caps["w"] = (std::int64_t)(rc.right - rc.left);
                caps["h"] = (std::int64_t)(rc.bottom - rc.top);
            }
            caps["backend"] = std::string(NL_BACKEND_NAME);
            // M-E6：viewId 让编辑器把本进程 HWND 嵌进对应视口面板
            nl::editor::EmbedWindow::announce(bridge, engineHwnd,
                                              static_cast<int>(::GetCurrentProcessId()), 1,
                                              nl::editor::RpcValue(std::move(caps)), viewId);
            nl::core::log::infoCh("viewer", std::string("editor bridge: connected view=") + viewId
                                + " endpoint=" + bridge.endpoint()
                                + " (backend=" + NL_BACKEND_NAME + ")");
        } else {
            nextRetry = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
            if (first) nl::core::log::infoCh("viewer", std::string("editor bridge: no editor at ") + endpoint
                                           + " -> standalone (retry every 2s)");
        }
    }

    // M-E3：相机控制 handler（编辑器插件经 RPC 驱动引擎相机）。
    // params 统一命名 Map（RPC-SPEC）；set 类回读 clamp 后实际值，编辑器 UI 直接对齐。
    // 未连接也照常注册（无 RPC 泵就不会被调到），standalone 零开销。
    void bindCamera(nl::viewer::ViewerCamera* cam) {
        camera = cam;
        if (!camera) return;
        auto field = [](const nl::editor::RpcValue& p, const char* k, double def) -> double {
            if (p.isMap()) {
                auto it = p.asMap().find(k);
                if (it != p.asMap().end() && it->second.isDouble()) return it->second.asDouble();
                if (it != p.asMap().end() && it->second.isInt()) return (double)it->second.asInt();
            }
            return def;
        };
        bridge.registerHandler("camera.getState", [this](const nl::editor::RpcValue&) -> nl::editor::RpcValue {
            nl::editor::msgpack::Map m;
            m["fov"]   = (double)camera->fovYDegrees();
            m["dist"]  = (double)camera->distance();
            m["yaw"]   = (double)camera->yawDegrees();
            m["pitch"] = (double)camera->pitchDegrees();
            return nl::editor::RpcValue(std::move(m));
        });
        bridge.registerHandler("camera.setFov", [this, field](const nl::editor::RpcValue& p) -> nl::editor::RpcValue {
            float fov = (float)field(p, "fov", camera->fovYDegrees());
            if (fov < 20.0f) fov = 20.0f;
            if (fov > 120.0f) fov = 120.0f;
            camera->setFovYDegrees(fov);  // M-CAM b-segment 合并适配：ViewerCamera 自身 fovY_ 不 clamp，RPC 侧守住 20..120 契约
            return nl::editor::RpcValue((double)camera->fovYDegrees());
        });
        bridge.registerHandler("camera.setDistance", [this, field](const nl::editor::RpcValue& p) -> nl::editor::RpcValue {
            camera->setDistance((float)field(p, "dist", camera->distance()));       // 内部 clamp
            return nl::editor::RpcValue((double)camera->distance());
        });
        bridge.registerHandler("camera.orbit", [this, field](const nl::editor::RpcValue& p) -> nl::editor::RpcValue {
            camera->orbit((float)field(p, "dx", 0.0), (float)field(p, "dy", 0.0));  // 增量（度）
            nl::editor::msgpack::Map m;
            m["yaw"]   = (double)camera->yawDegrees();
            m["pitch"] = (double)camera->pitchDegrees();
            return nl::editor::RpcValue(std::move(m));
        });
        bridge.registerHandler("camera.reset", [this](const nl::editor::RpcValue&) -> nl::editor::RpcValue {
            camera->reset();
            nl::core::log::infoCh("viewer", "camera reset (via editor RPC)");
            return nl::editor::RpcValue();  // nil = ack
        });
        // M-E7：预设视角一键切换（「多方位无死角预览」）。保持当前 dist，仅落
        // yaw/pitch；非 orbit 模式拒绝（位姿数据主权口径同 cameraSetPose 绑定面）。
        // 约定：yaw=0 = 相机在 +Z（正视模型正面）；dist 由编辑器 dist 滑条独立控。
        bridge.registerHandler("camera.preset", [this](const nl::editor::RpcValue& p) -> nl::editor::RpcResult {
            if (camera->modeOf() != nl::viewer::CameraMode::Orbit)
                return nl::editor::RpcError{102, "camera.preset: orbit mode only"};
            if (!p.isMap())
                return nl::editor::RpcError{101, "camera.preset: params must be a map"};
            auto it = p.asMap().find("name");
            if (it == p.asMap().end() || !it->second.isStr())
                return nl::editor::RpcError{101, "camera.preset: missing string field 'name'"};
            const std::string n = it->second.asStr();
            float yaw = 0.0f, pitch = 0.0f;
            if      (n == "front") { yaw = 0.0f;   pitch = 0.0f;  }
            else if (n == "back")  { yaw = 180.0f; pitch = 0.0f;  }
            else if (n == "left")  { yaw = -90.0f; pitch = 0.0f;  }
            else if (n == "right") { yaw = 90.0f;  pitch = 0.0f;  }
            else if (n == "top")   { yaw = 0.0f;   pitch = 89.9f; }
            else if (n == "iso")   { yaw = 45.0f;  pitch = 35.264f; }  // arctan(1/sqrt(2)) 等轴测
            else return nl::editor::RpcError{100, "camera.preset: unknown preset '" + n
                                             + "' (front|back|left|right|top|iso)"};
            camera->setOrbit(yaw, pitch, camera->distance());
            nl::editor::msgpack::Map m;
            m["yaw"]   = (double)camera->yawDegrees();
            m["pitch"] = (double)camera->pitchDegrees();
            m["dist"]  = (double)camera->distance();
            return nl::editor::RpcValue(std::move(m));
        });
    }

    // M-E4d：场景树数据源。runScene 传 &objects（每帧原地刷新，指针即实时）；
    // runNormal 传 nullptr（model 模式：单模型无实例表）。
    std::vector<nl::renderer::SceneObjectDesc>* sceneObjects = nullptr;
    // M-E8：层级树数据源（scene 模式专用；model 模式两指针为 null）。
    const nl::scene::World* sceneWorld = nullptr;
    const std::vector<nl::scene::EntityID>* sceneModelIds = nullptr;

    // M-E9：场景编辑通道数据源（bindSceneEdit 注入；model 模式保持 null =
    // 编辑 handler 统一 error 100）。renderer/灯缓冲指针供 setProp 灯同步。
    nl::scene::World* editWorld = nullptr;
    std::vector<nl::renderer::SceneLightDesc>* sceneLights = nullptr;
    std::vector<nl::scene::EntityID>* sceneLightIds = nullptr;   // lights[i] 来源实体（0=preview key）
    float* sceneAmbient = nullptr;
    bool previewMode = false;
    nl::renderer::Renderer* editRenderer = nullptr;

    // ---- M-E12：编辑 undo-redo 命令栈（viewer 侧单源；RPC 与 GUI 编辑共用）----
    // 设计：五类编辑操作成功路径 push 逆操作记录（pushUndo 清 redo 栈——新编辑
    // 作废重做分支）；scene.undo/redo 弹栈执行。remove 的 undo 走子树快照重建，
    // 重建 id 变化 → oldId→newId 映射修正双栈全部引用（50 实体规模锚，O(栈×N)）。
    struct EditCmd {
        enum class Kind : int { Rename, Link, Prop, Structural };
        Kind kind = Kind::Rename;
        std::uint64_t id = 0;          // 操作主体（Structural: 根）
        std::uint64_t parent = 0;      // Link: parent 旧值（undo 目标）
        std::uint64_t parentNew = 0;   // Link: parent 新值（redo 目标）
        bool wasReparent = false;      // Link: 正向经 reparent（保世界变换）则 undo/redo 同路
        std::string sa, sb;            // Rename: 旧/新名称（undo/redo 后交换）
        // Prop 记录（旧值/新值各一份；valueKind 区分载荷形态：vec|scalar|bool|string）
        std::string comp, propName, propValueKind;
        float fOld[4] = {}, fNew[4] = {};
        double sOld = 0.0, sNew = 0.0;
        bool bOld = false, bNew = false;
        std::string strOld, strNew;
        // Structural：删除前子树快照 + 方向位（undoIsDelete=true = undo 执行删除，
        // 即正向是 add；false = undo 执行重建，即正向是 remove。执行后翻转压对侧）。
        struct Snap {
            std::uint64_t id = 0, parent = 0;
            std::string name, kind, mesh;
            bool hasTransform = false, hasModel = false, hasLight = false;
            float tPos[3] = {}, tScale[3] = {1, 1, 1}, tRot[4] = {0, 0, 0, 1};
            float mTint[3] = {1, 1, 1}, mRough = 1.f, mMetal = 0.f;
            float lColor[3] = {1, 1, 1}, lDir[3] = {0, -1, 0}, lPos[3] = {};
            double lIntensity = 1.0, lRange = 10.0;
            int lType = 0;
            bool lShadow = false;
        };
        std::vector<Snap> removed;
        bool undoIsDelete = false;
    };
    std::vector<EditCmd> editUndoStack_, editRedoStack_;
    static constexpr std::size_t kEditUndoDepth = 128;   // 上限防无界增长

    template <typename Vec>
    static void editTrimPush(Vec& v, typename Vec::value_type&& c, std::size_t cap) {
        if (v.size() >= cap) v.erase(v.begin());
        v.push_back(std::move(c));
    }
    void editPushUndo(EditCmd&& c) {
        editRedoStack_.clear();   // 新编辑作废重做分支
        editTrimPush(editUndoStack_, std::move(c), kEditUndoDepth);
    }

    // M-E8：场景变更推送（连接未建立时静默忽略；编辑器侧 registerNotify 置
    // dirty 自动刷新 outliner，替换手动 Refresh）。
    void notifySceneChanged() {
        nl::core::log::infoCh("viewer", "sceneChanged notify: connected=", bridge.isConnected());
        bridge.notify("editor.sceneChanged", nl::editor::RpcValue());
    }

    void bindScene(std::vector<nl::renderer::SceneObjectDesc>* objs,
                   const nl::scene::World* world = nullptr,
                   const std::vector<nl::scene::EntityID>* modelIds = nullptr) {
        sceneObjects = objs;
        sceneWorld = world;
        sceneModelIds = modelIds;
        if (!camera) return;
        // getState 两模式都注册：model 模式返回 mode="model" 空表，编辑器可优雅显示
        bridge.registerHandler("scene.getState", [this](const nl::editor::RpcValue&) -> nl::editor::RpcValue {
            nl::editor::msgpack::Array arr;
            if (sceneObjects) {
                arr.reserve(sceneObjects->size());
                for (const auto& d : *sceneObjects) {
                    nl::editor::msgpack::Map o;
                    o["mesh"] = std::string(d.meshFile ? d.meshFile : "?");
                    // 世界矩阵平移分量（列主序 m[12..14]）
                    nl::editor::msgpack::Array pos;
                    pos.push_back((double)d.world[12]);
                    pos.push_back((double)d.world[13]);
                    pos.push_back((double)d.world[14]);
                    o["pos"] = nl::editor::RpcValue(std::move(pos));
                    nl::editor::msgpack::Array tint;
                    tint.push_back((double)d.tint[0]);
                    tint.push_back((double)d.tint[1]);
                    tint.push_back((double)d.tint[2]);
                    o["tint"] = nl::editor::RpcValue(std::move(tint));
                    o["rough"] = (double)d.roughness;
                    o["metal"] = (double)d.metallic;
                    arr.push_back(nl::editor::RpcValue(std::move(o)));
                }
            }
            nl::editor::msgpack::Map m;
            m["mode"]  = std::string(sceneObjects ? "scene" : "model");
            m["count"] = (std::int64_t)(sceneObjects ? sceneObjects->size() : 0);
            m["objects"] = nl::editor::RpcValue(std::move(arr));
            m["yaw"]   = (double)camera->yawDegrees();
            m["pitch"] = (double)camera->pitchDegrees();
            m["dist"]  = (double)camera->distance();
            return nl::editor::RpcValue(std::move(m));
        });
        // M-E8：层级树数据源——World 全集实体（含无 Model 的灯/空实体）+ parent 链
        // + 组件参数快照。idx = sceneObjects 下标（仅 kind="model" 有效，-1 = 无实例
        // 行，focus/setMaterial 不可用）；roots 由编辑器侧按 parent==0 归组。
        bridge.registerHandler("scene.getTree", [this](const nl::editor::RpcValue&) -> nl::editor::RpcValue {
            nl::editor::msgpack::Map m;
            nl::editor::msgpack::Array nodes;
            if (sceneWorld) {
                std::unordered_map<std::uint64_t, long long> idxOf;
                for (std::size_t k = 0; k < sceneModelIds->size(); ++k)
                    idxOf[static_cast<std::uint64_t>((*sceneModelIds)[k])] = static_cast<long long>(k);
                const auto& ids = sceneWorld->getEntityIDs();
                nodes.reserve(ids.size());
                for (nl::scene::EntityID id : ids) {
                    nl::editor::msgpack::Map n;
                    n["id"]     = static_cast<std::int64_t>(static_cast<std::uint64_t>(id));
                    n["name"]   = sceneWorld->getName(id);
                    auto par    = sceneWorld->getParentID(id);
                    n["parent"] = par ? static_cast<std::int64_t>(static_cast<std::uint64_t>(*par)) : 0;
                    auto itIdx  = idxOf.find(static_cast<std::uint64_t>(id));
                    n["idx"]    = itIdx == idxOf.end() ? -1 : itIdx->second;
                    const auto* mc = sceneWorld->getComponent<nl::scene::ModelComponent>(id);
                    if (mc) {
                        n["kind"] = std::string("model");
                        n["mesh"] = mc->meshFile;
                        nl::editor::msgpack::Array tint;
                        tint.push_back((double)mc->tint.x);
                        tint.push_back((double)mc->tint.y);
                        tint.push_back((double)mc->tint.z);
                        n["tint"]  = nl::editor::RpcValue(std::move(tint));
                        n["rough"] = (double)mc->roughness;
                        n["metal"] = (double)mc->metallic;
                    } else {
                        const auto* lc = sceneWorld->getComponent<nl::scene::LightComponent>(id);
                        if (lc) {
                            n["kind"] = std::string("light");
                            n["lightType"] = (std::int64_t)lc->type;
                            n["intensity"] = (double)lc->intensity;
                        } else {
                            n["kind"] = std::string("empty");
                        }
                    }
                    nodes.push_back(nl::editor::RpcValue(std::move(n)));
                }
            }
            m["mode"]  = std::string(sceneWorld ? "scene" : "model");
            m["count"] = (std::int64_t)nodes.size();
            m["nodes"] = nl::editor::RpcValue(std::move(nodes));
            return nl::editor::RpcValue(std::move(m));
        });
        if (!sceneObjects) return;   // model 模式：无实例表，focus 无意义
        // 聚焦：把 orbit 相机对准对象方向（eye 落在 origin→P 射线上，距离取 |P|·2.5）。
        // 相机恒看 origin，因此对准 = 让 eye 方向与 P 同向，对象近似画面中心。
        bridge.registerHandler("scene.focus", [this](const nl::editor::RpcValue& p) -> nl::editor::RpcResult {
            auto field = [](const nl::editor::RpcValue& v, const char* k) -> double {
                if (v.isMap()) {
                    auto it = v.asMap().find(k);
                    if (it != v.asMap().end() && it->second.isInt()) return (double)it->second.asInt();
                    if (it != v.asMap().end() && it->second.isDouble()) return it->second.asDouble();
                }
                return -1.0;
            };
            const long long idx = (long long)field(p, "i");
            if (idx < 0 || idx >= (long long)sceneObjects->size())
                return nl::editor::RpcError{100, "scene.focus: bad index"};
            const auto& d = (*sceneObjects)[(size_t)idx];
            const float px = d.world[12], py = d.world[13], pz = d.world[14];
            const float rXZ = std::sqrt(px * px + pz * pz);
            const float len = std::sqrt(px * px + py * py + pz * pz);
            if (len < 1e-4f)
                return nl::editor::RpcError{100, "scene.focus: object at origin"};
            constexpr float kPiF = 3.14159265358979323846f;
            const float yawDeg   = std::atan2(px, pz) * 180.0f / kPiF;
            const float pitchDeg = std::atan2(py, rXZ) * 180.0f / kPiF;
            camera->setOrbit(yawDeg, pitchDeg, len * 2.5f);
            nl::core::log::infoCh("viewer", "scene.focus[", (long long)idx, "] -> yaw=", yawDeg, " pitch=", pitchDeg, " dist=", len * 2.5f);
            nl::editor::msgpack::Map m;
            m["yaw"]  = (double)camera->yawDegrees();
            m["pitch"]= (double)camera->pitchDegrees();
            m["dist"] = (double)camera->distance();
            return nl::editor::RpcValue(std::move(m));
        });
    }

    void pump() {
        if (!enabled) return;
        if (connected) {
            bridge.update();   // 泵入站 + 心跳（编辑器挂了也照跑）
            if (!bridge.isConnected()) {   // M-E4a：掉线转重连态，2s 后重试
                connected = false;
                nextRetry = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
                nl::core::log::infoCh("viewer", "editor bridge lost -> will retry connect every 2s");
            }
        } else if (std::chrono::steady_clock::now() >= nextRetry) {
            tryConnect();
        }
    }

    // ---- M-E5：材质检查接口 ----
    std::string modelFile_;   // runNormal 传入（model 模式 .nmesh 探测用）；scene 模式留空
    // M-E8：setMaterial 写回 World 的数据源（scene 模式 bindMaterials 传入）。
    nl::scene::World* sceneWorldMut = nullptr;
    const std::vector<nl::scene::EntityID>* sceneModelIdsMut = nullptr;

    // .nmesh NSUB 子网格/材质表读取（assets/meshlets/<file>；材质 id = 子网格序号，
    // M7.2 约定）。非 .nmesh 返回 nil；读取失败返回 {error: msg}。
    nl::editor::RpcValue nmeshInfo(const std::string& file) {
        if (file.size() < 6 || file.compare(file.size() - 6, 6, ".nmesh") != 0)
            return nl::editor::RpcValue();   // nil = 非 .nmesh 资产
        const std::string path = std::string(nl::core::paths::meshletDir() + "/") + file;
        nl::core::NMeshData nm;
        std::string err;
        if (!nl::core::loadNMesh(path.c_str(), nm, err)) {
            nl::editor::msgpack::Map e;
            e["error"] = err;
            return nl::editor::RpcValue(std::move(e));
        }
        nl::editor::msgpack::Map m;
        m["name"] = nm.name;
        m["meshlets"] = (std::int64_t)nm.meshlets.size();
        const std::int64_t subCount = nm.submeshesPresent ? (std::int64_t)nm.submeshes.size() : 1;
        m["submeshCount"] = subCount;
        nl::editor::msgpack::Array subs;
        if (nm.submeshesPresent) {
            for (std::size_t i = 0; i < nm.submeshes.size(); ++i) {
                nl::editor::msgpack::Map s;
                s["materialId"]   = (std::int64_t)i;   // 材质 id = 子网格序号（M7.2）
                s["clusterFirst"] = (std::int64_t)nm.submeshes[i].clusterFirst;
                s["clusterCount"] = (std::int64_t)nm.submeshes[i].clusterCount;
                subs.push_back(nl::editor::RpcValue(std::move(s)));
            }
        }
        m["submeshes"] = nl::editor::RpcValue(std::move(subs));
        return nl::editor::RpcValue(std::move(m));
    }

    // M-E5：scene.getMaterials（读）+ scene.setMaterial（写，仅 scene 模式）。
    // setMaterial 改 (*sceneObjects)[i] 的 tint/rough/metal——viewer 每帧原地刷新
    // 传给 renderer updateEcsObjects，改动下一帧可见。params 统一命名 Map，逐字段可选。
    void bindMaterials(const char* modelFile,
                       nl::scene::World* world = nullptr,
                       const std::vector<nl::scene::EntityID>* modelIds = nullptr) {
        if (modelFile) modelFile_ = modelFile;
        sceneWorldMut = world;
        sceneModelIdsMut = modelIds;
        bridge.registerHandler("scene.getMaterials", [this](const nl::editor::RpcValue&) -> nl::editor::RpcValue {
            nl::editor::msgpack::Map m;
            if (!sceneObjects) {
                m["mode"] = std::string("model");
                m["file"] = modelFile_;
                m["nmesh"] = nmeshInfo(modelFile_);
                return nl::editor::RpcValue(std::move(m));
            }
            m["mode"]  = std::string("scene");
            m["count"] = (std::int64_t)sceneObjects->size();
            nl::editor::msgpack::Array arr;
            arr.reserve(sceneObjects->size());
            for (std::size_t i = 0; i < sceneObjects->size(); ++i) {
                const auto& d = (*sceneObjects)[i];
                nl::editor::msgpack::Map o;
                o["i"] = (std::int64_t)i;
                o["mesh"] = std::string(d.meshFile ? d.meshFile : "?");
                nl::editor::msgpack::Array tint;
                tint.push_back((double)d.tint[0]);
                tint.push_back((double)d.tint[1]);
                tint.push_back((double)d.tint[2]);
                o["tint"]  = nl::editor::RpcValue(std::move(tint));
                o["rough"] = (double)d.roughness;
                o["metal"] = (double)d.metallic;
                arr.push_back(nl::editor::RpcValue(std::move(o)));
            }
            m["objects"] = nl::editor::RpcValue(std::move(arr));
            return nl::editor::RpcValue(std::move(m));
        });
        bridge.registerHandler("scene.setMaterial", [this](const nl::editor::RpcValue& p) -> nl::editor::RpcResult {
            if (!sceneObjects)
                return nl::editor::RpcError{100, "scene.setMaterial: model mode has no instance table"};
            if (!p.isMap())
                return nl::editor::RpcError{100, "scene.setMaterial: params must be a map"};
            auto field = [](const nl::editor::RpcValue& v, const char* k) -> double {
                auto it = v.asMap().find(k);
                if (it != v.asMap().end() && it->second.isDouble()) return it->second.asDouble();
                if (it != v.asMap().end() && it->second.isInt())    return (double)it->second.asInt();
                return -1.0;
            };
            const long long idx = (long long)field(p, "i");
            if (idx < 0 || idx >= (long long)sceneObjects->size())
                return nl::editor::RpcError{100, "scene.setMaterial: bad index"};
            auto& d = (*sceneObjects)[(std::size_t)idx];
            bool touched = false;   // M-E8：任一字段改动 → World 写回 + 指纹变 → notify
            auto itTint = p.asMap().find("tint");
            if (itTint != p.asMap().end() && itTint->second.isArray() &&
                itTint->second.asArray().size() == 3) {
                const auto& ta = itTint->second.asArray();
                for (int c = 0; c < 3; ++c) {
                    if (ta[c].isDouble()) {
                        d.tint[c] = (float)ta[c].asDouble();
                        d.tint[c] = std::min(1.0f, std::max(0.0f, d.tint[c]));
                        touched = true;
                    }
                }
            }
            auto itRough = p.asMap().find("rough");
            if (itRough != p.asMap().end() && itRough->second.isDouble()) {
                d.roughness = std::min(1.0f, std::max(0.0f, (float)itRough->second.asDouble()));
                touched = true;
            }
            auto itMetal = p.asMap().find("metal");
            if (itMetal != p.asMap().end() && itMetal->second.isDouble()) {
                d.metallic = std::min(1.0f, std::max(0.0f, (float)itMetal->second.asDouble()));
                touched = true;
            }
            // M-E8：写回 World ModelComponent（源头单写）——帧循环每帧从 World
            // 重读覆盖 sceneObjects，不回写则改动当帧即被冲掉且树/指纹无感。
            if (touched && sceneWorldMut && sceneModelIdsMut &&
                idx < (long long)sceneModelIdsMut->size()) {
                if (auto* mc = sceneWorldMut->getComponent<nl::scene::ModelComponent>(
                        (*sceneModelIdsMut)[(std::size_t)idx])) {
                    mc->tint.x = d.tint[0]; mc->tint.y = d.tint[1]; mc->tint.z = d.tint[2];
                    mc->roughness = d.roughness;
                    mc->metallic = d.metallic;
                }
            }
            nl::editor::msgpack::Map m;
            m["ok"] = (std::int64_t)1;
            m["i"] = idx;
            nl::editor::msgpack::Array tint;
            tint.push_back((double)d.tint[0]);
            tint.push_back((double)d.tint[1]);
            tint.push_back((double)d.tint[2]);
            m["tint"]  = nl::editor::RpcValue(std::move(tint));
            m["rough"] = (double)d.roughness;
            m["metal"] = (double)d.metallic;
            return nl::editor::RpcValue(std::move(m));
        });
    }

    // ---- M-E9：场景树编辑通道（rename/setParent/reparent/addEntity/removeEntity）
    // ---- M-E10：对象级参数泛化面（getProps/setProp，显式描述表口径）----
    // 拍板「参数设置走反射胶水层不另做一套」的落点二（其一 = engine.cvar.*，M-E7）：
    // 对象级组件字段走显式描述表（M-SC10 PropAttribute 同构：name/type/Range 显式
    // 注册；Default 不注册 = getProps 拉现值快照），RPC 只做传输。
    // 全部写操作 = World 源头单写 + 渲染表直写（setMaterial M-E8 同构）：
    //   Transform → objects[i].world 直刷；Model 材质 → objects[i] 三字段直刷；
    //   Light → lights[i] 重算 + updateEcsLights 单 upload（M-E7 通道复用）；
    //   集合变更（增删实体/meshFile）→ 帧边界签名重建（runScene M-SC7 块移出
    //   ticking 版，preview tick off 也生效）。
    static bool editGetScalar(const nl::editor::RpcValue& p, const char* k, double& out) {
        if (!p.isMap()) return false;
        auto it = p.asMap().find(k);
        if (it == p.asMap().end()) return false;
        if (it->second.isDouble()) { out = it->second.asDouble(); return true; }
        if (it->second.isInt())    { out = (double)it->second.asInt(); return true; }
        return false;
    }
    static bool editGetU64(const nl::editor::RpcValue& p, const char* k, std::uint64_t& out) {
        double d = 0.0;
        if (!editGetScalar(p, k, d) || d < 0.0) return false;
        out = static_cast<std::uint64_t>(d);
        return true;
    }
    static bool editGetVecN(const nl::editor::RpcValue& p, const char* k, float* out, int n) {
        if (!p.isMap()) return false;
        auto it = p.asMap().find(k);
        if (it == p.asMap().end() || !it->second.isArray() ||
            static_cast<int>(it->second.asArray().size()) != n) return false;
        const auto& a = it->second.asArray();
        for (int c = 0; c < n; ++c) {
            if (a[c].isDouble())     out[c] = static_cast<float>(a[c].asDouble());
            else if (a[c].isInt())   out[c] = static_cast<float>(a[c].asInt());
            else return false;
        }
        return true;
    }
    // 环防护（World::setParent assert 的 RPC 化：显式 error 不 assert，探针可断言）。
    static bool editIsDescendantOrSelf(const nl::scene::World& w,
                                       nl::scene::EntityID ancestor,
                                       nl::scene::EntityID node) {
        for (int guard = 0; guard < 4096; ++guard) {
            if (node == ancestor) return true;
            auto p = w.getParentID(node);
            if (!p || *p == nl::scene::kInvalidEntity) return false;
            if (!w.exists(*p)) return false;
            node = *p;
        }
        return false;
    }
    static nl::editor::RpcError editErrNeedsWorld() {
        return nl::editor::RpcError{100, "scene edit: model mode has no World"};
    }
    static nl::editor::RpcError editErrMap(const char* what) {
        return nl::editor::RpcError{101, std::string(what) + ": params must be a map"};
    }
    // M-E9：meshFile 存在性校验（白名单只管文件名格式；不存在的资产会在帧边界
    // rebuild → loadEcsScene 失败 → 渲染循环退出——必须在建实体前拒绝）。
    static bool editGlbAssetExists(const std::string& name) {
        const std::string path = std::string(nl::core::paths::assetDir() + "/") + name;
        std::error_code ec;
        return std::filesystem::is_regular_file(path, ec);
    }
    void bindSceneEdit(nl::scene::World* world,
                       std::vector<nl::renderer::SceneLightDesc>* lights,
                       std::vector<nl::scene::EntityID>* lightIds,
                       float* ambient, bool preview,
                       nl::renderer::Renderer* renderer) {
        editWorld = world;
        sceneLights = lights;
        sceneLightIds = lightIds;
        sceneAmbient = ambient;
        previewMode = preview;
        editRenderer = renderer;
        if (!editWorld) return;
        // 渲染表直刷：modelIds 全量重取世界矩阵（setParent/reparent 后子树世界
        // 矩阵变化；50 物体规模锚，O(N) 直刷足够）。
        auto refreshObjectMatrices = [this]() {
            if (!sceneObjects || !sceneModelIdsMut) return;
            for (std::size_t k = 0; k < sceneModelIdsMut->size(); ++k) {
                const auto* t = editWorld->getComponent<nl::scene::TransformComponent>(
                    (*sceneModelIdsMut)[k]);
                if (!t) continue;
                const auto wm = t->getWorldMatrix();
                std::memcpy((*sceneObjects)[k].world, wm.m, sizeof((*sceneObjects)[k].world));
            }
        };
        // 灯缓冲单 upload 同步（M-E7 updateEcsLights 通道复用；收集段镜像——
        // 方向归一化；非法值在 setProp 分发处已拒绝，此处纯搬运）。
        auto syncLightBuffer = [this](std::size_t k) {
            if (!sceneLights || !sceneLightIds || !editRenderer ||
                k >= sceneLightIds->size()) return;
            const auto id = (*sceneLightIds)[k];
            const auto* lc = editWorld->getComponent<nl::scene::LightComponent>(id);
            if (!lc) return;
            auto& l = (*sceneLights)[k];
            const float len = std::sqrt(lc->direction.x * lc->direction.x +
                                        lc->direction.y * lc->direction.y +
                                        lc->direction.z * lc->direction.z);
            if (len > 1e-8f) {
                l.dir[0] = lc->direction.x / len;
                l.dir[1] = lc->direction.y / len;
                l.dir[2] = lc->direction.z / len;
            } else {
                l.dir[0] = l.dir[1] = l.dir[2] = 0.0f;
            }
            l.color[0] = lc->color.x; l.color[1] = lc->color.y; l.color[2] = lc->color.z;
            l.intensity = lc->intensity;
            l.type = lc->type;
            l.position[0] = lc->position.x; l.position[1] = lc->position.y;
            l.position[2] = lc->position.z;
            l.range = lc->range;
            l.shadow = lc->shadow;
            float amb = sceneAmbient ? *sceneAmbient : 0.0f;
            if (previewMode) {   // preview ambient 走 cvar（M-E7 口径）
                const auto* av = nl::core::console::Console::get().findCVar("light.ambient");
                if (av) amb = static_cast<float>(av->value().f);
            }
            editRenderer->updateEcsLights(sceneLights->data(),
                                          static_cast<std::uint32_t>(sceneLights->size()),
                                          amb);
        };
        // 挂接校验共用（rename/reparent 双 handler 的语义闸）。
        auto validateLink = [this](std::uint64_t id, std::uint64_t parent, const char* what)
                -> std::optional<nl::editor::RpcError> {
            if (!editWorld->exists(static_cast<nl::scene::EntityID>(id)))
                return nl::editor::RpcError{100, std::string(what) + ": unknown entity"};
            if (parent != 0) {
                if (!editWorld->exists(static_cast<nl::scene::EntityID>(parent)))
                    return nl::editor::RpcError{100, std::string(what) + ": unknown parent entity"};
                if (parent == id)
                    return nl::editor::RpcError{101, std::string(what) + ": parent == self"};
                if (editIsDescendantOrSelf(*editWorld,
                                           static_cast<nl::scene::EntityID>(id),
                                           static_cast<nl::scene::EntityID>(parent)))
                    return nl::editor::RpcError{101, std::string(what) + ": would create cycle"};
            }
            return std::nullopt;
        };

        // ---- M-E12：undo-redo 执行机制（数据 = EditCmd；push 点在各 handler 成功路径）----
        // 结构命令（Add/Remove 同构）：undo 方向 = 重建快照（id 变化 → oldId→newId
        // 映射修正双栈全部引用），redo 方向 = 再删 + 快照重抓。50 实体规模锚。
        auto snapshotSubtree = [this](std::uint64_t root) -> std::vector<EditCmd::Snap> {
            std::vector<EditCmd::Snap> out;
            std::vector<std::uint64_t> live{root};
            const auto& ids = editWorld->getEntityIDs();
            bool grew = true;
            while (grew) {   // 子树集合闭包（父在集合内的实体全收）
                grew = false;
                for (std::uint64_t e : ids) {
                    if (std::find(live.begin(), live.end(), e) != live.end()) continue;
                    auto par = editWorld->getParentID(static_cast<nl::scene::EntityID>(e));
                    const std::uint64_t p = par ? static_cast<std::uint64_t>(*par) : 0;
                    if (p && std::find(live.begin(), live.end(), p) != live.end()) {
                        live.push_back(e);
                        grew = true;
                    }
                }
            }
            // 重建序 = 祖先先于后代（每轮追加「父已定位」者）
            std::vector<std::uint64_t> ordered;
            std::vector<std::uint64_t> placed{root};
            grew = true;
            while (ordered.size() + 1 < live.size() && grew) {
                grew = false;
                for (std::uint64_t e : live) {
                    if (e == root || std::find(ordered.begin(), ordered.end(), e) != ordered.end())
                        continue;
                    auto par = editWorld->getParentID(static_cast<nl::scene::EntityID>(e));
                    const std::uint64_t p = par ? static_cast<std::uint64_t>(*par) : 0;
                    if (p == root || std::find(placed.begin(), placed.end(), p) != placed.end()) {
                        ordered.push_back(e);
                        placed.push_back(e);
                        grew = true;
                    }
                }
            }
            auto fillCommon = [&](EditCmd::Snap& s, std::uint64_t e) {
                s.id = e;
                auto par = editWorld->getParentID(static_cast<nl::scene::EntityID>(e));
                s.parent = par ? static_cast<std::uint64_t>(*par) : 0;
                s.name = editWorld->getName(static_cast<nl::scene::EntityID>(e));
                if (auto* t = editWorld->getComponent<nl::scene::TransformComponent>(
                        static_cast<nl::scene::EntityID>(e))) {
                    s.hasTransform = true;
                    s.tPos[0] = t->local.position.x; s.tPos[1] = t->local.position.y;
                    s.tPos[2] = t->local.position.z;
                    s.tScale[0] = t->local.scale.x; s.tScale[1] = t->local.scale.y;
                    s.tScale[2] = t->local.scale.z;
                    s.tRot[0] = t->local.rotation.x; s.tRot[1] = t->local.rotation.y;
                    s.tRot[2] = t->local.rotation.z; s.tRot[3] = t->local.rotation.w;
                }
                if (auto* mc = editWorld->getComponent<nl::scene::ModelComponent>(
                        static_cast<nl::scene::EntityID>(e))) {
                    s.hasModel = true;
                    s.kind = "model";
                    s.mesh = mc->meshFile;
                    s.mTint[0] = mc->tint.x; s.mTint[1] = mc->tint.y; s.mTint[2] = mc->tint.z;
                    s.mRough = mc->roughness;
                    s.mMetal = mc->metallic;
                }
                if (auto* lc = editWorld->getComponent<nl::scene::LightComponent>(
                        static_cast<nl::scene::EntityID>(e))) {
                    s.hasLight = true;
                    if (s.kind.empty()) s.kind = "light";
                    s.lType = lc->type;
                    s.lIntensity = lc->intensity;
                    s.lRange = lc->range;
                    s.lShadow = lc->shadow;
                    s.lColor[0] = lc->color.x; s.lColor[1] = lc->color.y; s.lColor[2] = lc->color.z;
                    s.lDir[0] = lc->direction.x; s.lDir[1] = lc->direction.y;
                    s.lDir[2] = lc->direction.z;
                    s.lPos[0] = lc->position.x; s.lPos[1] = lc->position.y;
                    s.lPos[2] = lc->position.z;
                }
                if (s.kind.empty()) s.kind = "empty";
            };
            EditCmd::Snap rootSnap;
            fillCommon(rootSnap, root);
            out.push_back(std::move(rootSnap));
            for (std::uint64_t e : ordered) {
                EditCmd::Snap s;
                fillCommon(s, e);
                out.push_back(std::move(s));
            }
            return out;
        };
        auto rebuildFromSnaps = [this](const std::vector<EditCmd::Snap>& snaps,
                                       std::unordered_map<std::uint64_t, std::uint64_t>& idMap)
                -> std::uint64_t {
            std::uint64_t newRoot = 0;
            for (const auto& s : snaps) {
                std::uint64_t par = 0;
                if (s.parent) {
                    auto it = idMap.find(s.parent);
                    if (it != idMap.end()) {
                        par = it->second;
                    } else if (editWorld->exists(static_cast<nl::scene::EntityID>(s.parent))) {
                        par = s.parent;   // 活父（未删实体，如 addEntity 的挂父）→ 直接挂
                    } else {
                        continue;   // 父在快照内但未重建（防御；快照序正常不发生）
                    }
                }
                auto ent = editWorld->newEntity(s.name);
                if (par)
                    editWorld->setParent(ent.getID(),
                                         std::optional<nl::scene::EntityID>(
                                             static_cast<nl::scene::EntityID>(par)));
                if (s.hasTransform) {
                    auto t = std::make_unique<nl::scene::TransformComponent>(ent);
                    t->local.position = {s.tPos[0], s.tPos[1], s.tPos[2]};
                    t->local.scale = {s.tScale[0], s.tScale[1], s.tScale[2]};
                    t->local.rotation = {s.tRot[0], s.tRot[1], s.tRot[2], s.tRot[3]};
                    ent.addComponent(std::move(t));
                }
                if (s.hasModel) {
                    auto mc = std::make_unique<nl::scene::ModelComponent>(ent);
                    mc->meshFile = s.mesh;
                    mc->tint = {s.mTint[0], s.mTint[1], s.mTint[2]};
                    mc->roughness = s.mRough;
                    mc->metallic = s.mMetal;
                    ent.addComponent(std::move(mc));
                }
                if (s.hasLight) {
                    auto lc = std::make_unique<nl::scene::LightComponent>(ent);
                    lc->type = s.lType;
                    lc->intensity = static_cast<float>(s.lIntensity);
                    lc->range = static_cast<float>(s.lRange);
                    lc->shadow = s.lShadow;
                    lc->color = {s.lColor[0], s.lColor[1], s.lColor[2]};
                    lc->direction = {s.lDir[0], s.lDir[1], s.lDir[2]};
                    lc->position = {s.lPos[0], s.lPos[1], s.lPos[2]};
                    ent.addComponent(std::move(lc));
                }
                const std::uint64_t nid = static_cast<std::uint64_t>(ent.getID());
                idMap[s.id] = nid;
                if (s.id == snaps.front().id) newRoot = nid;
            }
            editWorld->flushEntityCreationAndRemoval();
            return newRoot;
        };
        auto remapStacks = [this](const std::unordered_map<std::uint64_t, std::uint64_t>& m) {
            auto fix = [&m](std::uint64_t& v) {
                if (!v) return;
                auto it = m.find(v);
                if (it != m.end()) v = it->second;
            };
            for (auto& c : editUndoStack_) {
                fix(c.id); fix(c.parent); fix(c.parentNew);
                for (auto& s : c.removed) { fix(s.id); fix(s.parent); }   // 快照内部引用同步
            }
            for (auto& c : editRedoStack_) {
                fix(c.id); fix(c.parent); fix(c.parentNew);
                for (auto& s : c.removed) { fix(s.id); fix(s.parent); }
            }
        };
        // Prop undo/redo 写回镜像（值来自此前合法写入，不再走校验；联动刷新同 setProp）。
        auto applyPropValue = [this, refreshObjectMatrices, syncLightBuffer](
                nl::scene::EntityID eid, const std::string& comp, const std::string& name,
                const std::string& vk, const float* fv, double s, bool b, const std::string& str) {
            if (comp == "Transform") {
                auto* t = editWorld->getComponent<nl::scene::TransformComponent>(eid);
                if (!t) return;
                if (name == "position")       t->local.position = {fv[0], fv[1], fv[2]};
                else if (name == "scale")     t->local.scale = {fv[0], fv[1], fv[2]};
                else if (name == "rotation")  t->local.rotation = {fv[0], fv[1], fv[2], fv[3]};
                refreshObjectMatrices();
            } else if (comp == "Model") {
                auto* mc = editWorld->getComponent<nl::scene::ModelComponent>(eid);
                if (!mc) return;
                if (name == "meshFile")      mc->meshFile = str;   // 集合签名变 → 帧边界重建
                else if (name == "tint")     mc->tint = {fv[0], fv[1], fv[2]};
                else if (name == "roughness") mc->roughness = static_cast<float>(s);
                else if (name == "metallic") mc->metallic = static_cast<float>(s);
            } else if (comp == "Light") {
                auto* lc = editWorld->getComponent<nl::scene::LightComponent>(eid);
                if (!lc) return;
                if (name == "type")            lc->type = static_cast<int>(s);
                else if (name == "direction")  lc->direction = {fv[0], fv[1], fv[2]};
                else if (name == "color")      lc->color = {fv[0], fv[1], fv[2]};
                else if (name == "position")   lc->position = {fv[0], fv[1], fv[2]};
                else if (name == "intensity")  lc->intensity = static_cast<float>(s);
                else if (name == "range")      lc->range = static_cast<float>(s);
                else if (name == "shadow")     lc->shadow = b;
            }
            (void)vk;   // 形态标注自描述（vec=4 float / scalar / bool / string）
        };
        auto applyPropSide = [this, applyPropValue, syncLightBuffer](EditCmd& c, bool forward) {
            const float* fv = forward ? c.fNew : c.fOld;
            const double s = forward ? c.sNew : c.sOld;
            const bool b = forward ? c.bNew : c.bOld;
            const std::string& str = forward ? c.strNew : c.strOld;
            applyPropValue(static_cast<nl::scene::EntityID>(c.id), c.comp, c.propName,
                           c.propValueKind, fv, s, b, str);
            // 灯联动（setProp 同款：槽位查找 + 单 upload）
            if (c.comp == "Light" && sceneLightIds && sceneLights) {
                for (std::size_t k = 0; k < sceneLightIds->size(); ++k)
                    if ((*sceneLightIds)[k] == static_cast<nl::scene::EntityID>(c.id)) {
                        syncLightBuffer(k);
                        break;
                    }
            }
            std::swap(c.fOld, c.fNew);
            std::swap(c.sOld, c.sNew);
            std::swap(c.bOld, c.bNew);
            std::swap(c.strOld, c.strNew);
        };
        // undo/redo 执行（弹栈后的 cmd；Rename/Link/Prop 三类 cmd 自含旧/新双值，
        // 两方向执行体完全同构 = 执行 c 的「当前正向侧」+ swap 双值 + 压对侧栈；
        // Structural 两方向不对称，分写）。
        // Structural 双向执行体：act=true = 删除（先重抓快照保证 removed 与当前
        // id 对齐，再 remove+flush）；act=false = 重建（id 变化 → remapStacks 修正
        // 双栈引用）。动作由来源栈决定：undo 栈 act=undoIsDelete，redo 栈取反；
        // 执行后不翻转——同 cmd 在两栈间往返动作交替由栈来源天然保证。
        auto doStructural = [this, snapshotSubtree, rebuildFromSnaps, remapStacks](
                                    EditCmd& c, bool act) -> bool {
            if (act) {
                c.removed = snapshotSubtree(c.id);
                editWorld->removeEntity(static_cast<nl::scene::EntityID>(c.id));
                editWorld->flushEntityCreationAndRemoval();
                return true;
            }
            if (c.removed.empty()) return false;
            std::unordered_map<std::uint64_t, std::uint64_t> idMap;
            const std::uint64_t newRoot = rebuildFromSnaps(c.removed, idMap);
            if (!newRoot) return false;
            remapStacks(idMap);
            c.id = newRoot;
            return true;
        };
        auto execUndo = [this, applyPropSide, refreshObjectMatrices, doStructural](
                                EditCmd c) -> bool {
            switch (c.kind) {
            case EditCmd::Kind::Rename:
                editWorld->updateName(static_cast<nl::scene::EntityID>(c.id), c.sa);
                std::swap(c.sa, c.sb);
                break;
            case EditCmd::Kind::Link:
                if (c.wasReparent)
                    editWorld->reparent(static_cast<nl::scene::EntityID>(c.id),
                                        c.parent ? std::optional<nl::scene::EntityID>(
                                                       static_cast<nl::scene::EntityID>(c.parent))
                                                 : std::nullopt);
                else
                    editWorld->setParent(static_cast<nl::scene::EntityID>(c.id),
                                         c.parent ? std::optional<nl::scene::EntityID>(
                                                        static_cast<nl::scene::EntityID>(c.parent))
                                                  : std::nullopt);
                refreshObjectMatrices();
                std::swap(c.parent, c.parentNew);
                break;
            case EditCmd::Kind::Prop:
                applyPropSide(c, false);
                break;
            case EditCmd::Kind::Structural:
                if (!doStructural(c, c.undoIsDelete)) return false;
                break;
            }
            editTrimPush(editRedoStack_, std::move(c), kEditUndoDepth);
            return true;
        };
        auto execRedo = [this, applyPropSide, refreshObjectMatrices, doStructural](
                                EditCmd c) -> bool {
            switch (c.kind) {
            case EditCmd::Kind::Rename:
                editWorld->updateName(static_cast<nl::scene::EntityID>(c.id), c.sa);
                std::swap(c.sa, c.sb);
                break;
            case EditCmd::Kind::Link:
                if (c.wasReparent)
                    editWorld->reparent(static_cast<nl::scene::EntityID>(c.id),
                                        c.parent ? std::optional<nl::scene::EntityID>(
                                                       static_cast<nl::scene::EntityID>(c.parent))
                                                 : std::nullopt);
                else
                    editWorld->setParent(static_cast<nl::scene::EntityID>(c.id),
                                         c.parent ? std::optional<nl::scene::EntityID>(
                                                        static_cast<nl::scene::EntityID>(c.parent))
                                                  : std::nullopt);
                refreshObjectMatrices();
                std::swap(c.parent, c.parentNew);
                break;
            case EditCmd::Kind::Prop:
                applyPropSide(c, false);
                break;
            case EditCmd::Kind::Structural:
                if (!doStructural(c, !c.undoIsDelete)) return false;
                break;
            }
            editTrimPush(editUndoStack_, std::move(c), kEditUndoDepth);
            return true;
        };
        bridge.registerHandler("scene.undo", [this, execUndo](const nl::editor::RpcValue&) -> nl::editor::RpcResult {
            if (!editWorld) return editErrNeedsWorld();
            if (editUndoStack_.empty())
                return nl::editor::RpcError{102, "scene.undo: undo stack empty"};
            EditCmd c = std::move(editUndoStack_.back());
            editUndoStack_.pop_back();
            if (!execUndo(std::move(c)))
                return nl::editor::RpcError{103, "scene.undo: rebuild failed"};
            nl::editor::msgpack::Map m;
            m["ok"] = (std::int64_t)1;
            m["undoDepth"] = (std::int64_t)editUndoStack_.size();
            m["redoDepth"] = (std::int64_t)editRedoStack_.size();
            return nl::editor::RpcValue(std::move(m));
        });
        bridge.registerHandler("scene.redo", [this, execRedo](const nl::editor::RpcValue&) -> nl::editor::RpcResult {
            if (!editWorld) return editErrNeedsWorld();
            if (editRedoStack_.empty())
                return nl::editor::RpcError{102, "scene.redo: redo stack empty"};
            EditCmd c = std::move(editRedoStack_.back());
            editRedoStack_.pop_back();
            if (!execRedo(std::move(c)))
                return nl::editor::RpcError{103, "scene.redo: rebuild failed"};
            nl::editor::msgpack::Map m;
            m["ok"] = (std::int64_t)1;
            m["undoDepth"] = (std::int64_t)editUndoStack_.size();
            m["redoDepth"] = (std::int64_t)editRedoStack_.size();
            return nl::editor::RpcValue(std::move(m));
        });

        // 结构命令 push（undoIsDelete：add 正向 = true（undo 删新实体）；
        // remove 正向 = false（undo 重建快照）。快照统一在「实体存在」时抓：
        // add 调用点 = flush 后（快照 = redo 重建数据源）；remove 调用点 = 删除前
        // （快照 = undo 重建数据源）。
        auto pushStructural = [this, snapshotSubtree](std::uint64_t root, bool undoIsDelete) {
            EditCmd c;
            c.kind = EditCmd::Kind::Structural;
            c.id = root;
            c.undoIsDelete = undoIsDelete;
            c.removed = snapshotSubtree(root);
            editPushUndo(std::move(c));
        };

        // ---- scene.rename {id, name} ----
        bridge.registerHandler("scene.rename", [this](const nl::editor::RpcValue& p) -> nl::editor::RpcResult {
            if (!editWorld) return editErrNeedsWorld();
            if (!p.isMap()) return editErrMap("scene.rename");
            std::uint64_t id = 0;
            if (!editGetU64(p, "id", id))
                return nl::editor::RpcError{101, "scene.rename: missing field 'id'"};
            auto itN = p.asMap().find("name");
            if (itN == p.asMap().end() || !itN->second.isStr() || itN->second.asStr().empty())
                return nl::editor::RpcError{101, "scene.rename: missing non-empty string field 'name'"};
            if (!editWorld->exists(static_cast<nl::scene::EntityID>(id)))
                return nl::editor::RpcError{100, "scene.rename: unknown entity"};
            const std::string oldName = editWorld->getName(static_cast<nl::scene::EntityID>(id));
            editWorld->updateName(static_cast<nl::scene::EntityID>(id), itN->second.asStr());
            {
                EditCmd c;
                c.kind = EditCmd::Kind::Rename;
                c.id = id;
                c.sa = oldName;
                c.sb = itN->second.asStr();
                editPushUndo(std::move(c));
            }
            nl::editor::msgpack::Map m;
            m["ok"] = (std::int64_t)1;
            m["id"] = static_cast<std::int64_t>(id);
            m["name"] = itN->second.asStr();
            return nl::editor::RpcValue(std::move(m));
        });
        // ---- scene.setParent {id, parent}（纯关系，不动变换；parent 0 = 解除）----
        bridge.registerHandler("scene.setParent", [this, validateLink, refreshObjectMatrices](const nl::editor::RpcValue& p) -> nl::editor::RpcResult {
            if (!editWorld) return editErrNeedsWorld();
            if (!p.isMap()) return editErrMap("scene.setParent");
            std::uint64_t id = 0, parent = 0;
            if (!editGetU64(p, "id", id))
                return nl::editor::RpcError{101, "scene.setParent: missing field 'id'"};
            if (!editGetU64(p, "parent", parent))
                return nl::editor::RpcError{101, "scene.setParent: missing field 'parent'"};
            if (auto e = validateLink(id, parent, "scene.setParent")) return *e;
            auto oldPar = editWorld->getParentID(static_cast<nl::scene::EntityID>(id));
            editWorld->setParent(static_cast<nl::scene::EntityID>(id),
                                 parent ? std::optional<nl::scene::EntityID>(
                                              static_cast<nl::scene::EntityID>(parent))
                                        : std::nullopt);
            refreshObjectMatrices();
            {
                EditCmd c;
                c.kind = EditCmd::Kind::Link;
                c.id = id;
                c.parent = oldPar ? static_cast<std::uint64_t>(*oldPar) : 0;
                c.parentNew = parent;
                editPushUndo(std::move(c));
            }
            nl::editor::msgpack::Map m;
            m["ok"] = (std::int64_t)1;
            m["id"] = static_cast<std::int64_t>(id);
            m["parent"] = static_cast<std::int64_t>(parent);
            return nl::editor::RpcValue(std::move(m));
        });
        // ---- scene.reparent {id, parent}（保世界变换挂父）----
        bridge.registerHandler("scene.reparent", [this, validateLink, refreshObjectMatrices](const nl::editor::RpcValue& p) -> nl::editor::RpcResult {
            if (!editWorld) return editErrNeedsWorld();
            if (!p.isMap()) return editErrMap("scene.reparent");
            std::uint64_t id = 0, parent = 0;
            if (!editGetU64(p, "id", id))
                return nl::editor::RpcError{101, "scene.reparent: missing field 'id'"};
            if (!editGetU64(p, "parent", parent))
                return nl::editor::RpcError{101, "scene.reparent: missing field 'parent'"};
            if (auto e = validateLink(id, parent, "scene.reparent")) return *e;
            auto oldPar = editWorld->getParentID(static_cast<nl::scene::EntityID>(id));
            editWorld->reparent(static_cast<nl::scene::EntityID>(id),
                                parent ? std::optional<nl::scene::EntityID>(
                                             static_cast<nl::scene::EntityID>(parent))
                                       : std::nullopt);
            refreshObjectMatrices();
            {
                EditCmd c;
                c.kind = EditCmd::Kind::Link;
                c.id = id;
                c.parent = oldPar ? static_cast<std::uint64_t>(*oldPar) : 0;
                c.parentNew = parent;
                c.wasReparent = true;
                editPushUndo(std::move(c));
            }
            nl::editor::msgpack::Map m;
            m["ok"] = (std::int64_t)1;
            m["id"] = static_cast<std::int64_t>(id);
            m["parent"] = static_cast<std::int64_t>(parent);
            return nl::editor::RpcValue(std::move(m));
        });
        // ---- scene.addEntity {name?, parent?, kind, mesh?, lightType?, intensity?} ----
        // kind = "empty"|"light"|"model"；model 自动挂 Transform（收集段硬要求）。
        // 校验失败回滚新建实体（不留半成品）。flush 即时落表（getEntityIDs/
        // 签名/树当帧可见）。
        bridge.registerHandler("scene.addEntity", [this, validateLink, pushStructural](const nl::editor::RpcValue& p) -> nl::editor::RpcResult {
            if (!editWorld) return editErrNeedsWorld();
            if (!p.isMap()) return editErrMap("scene.addEntity");
            auto itKind = p.asMap().find("kind");
            if (itKind == p.asMap().end() || !itKind->second.isStr())
                return nl::editor::RpcError{101, "scene.addEntity: missing string field 'kind' (empty|light|model)"};
            const std::string kind = itKind->second.asStr();
            if (kind != "empty" && kind != "light" && kind != "model")
                return nl::editor::RpcError{101, "scene.addEntity: unknown kind '" + kind + "' (empty|light|model)"};
            std::string name = "entity";
            auto itName = p.asMap().find("name");
            if (itName != p.asMap().end() && itName->second.isStr() && !itName->second.asStr().empty())
                name = itName->second.asStr();
            std::uint64_t parent = 0;
            if (auto it = p.asMap().find("parent");
                it != p.asMap().end() && !(it->second.isNil())) {
                if (!editGetU64(p, "parent", parent))
                    return nl::editor::RpcError{101, "scene.addEntity: bad field 'parent'"};
            }
            // mesh 白名单先验（建实体前拒绝，不留回滚痕迹）。
            std::string mesh;
            if (kind == "model") {
                auto itMesh = p.asMap().find("mesh");
                if (itMesh == p.asMap().end() || !itMesh->second.isStr() || itMesh->second.asStr().empty())
                    return nl::editor::RpcError{101, "scene.addEntity: kind=model needs string field 'mesh'"};
                mesh = itMesh->second.asStr();
                if (!nl::scene::validGlbAssetName(mesh.c_str()))
                    return nl::editor::RpcError{101, "scene.addEntity: meshFile '" + mesh +
                                                    "' rejected by asset whitelist"};
                if (!editGlbAssetExists(mesh))
                    return nl::editor::RpcError{101, "scene.addEntity: asset '" + mesh +
                                                    "' not found under " + nl::core::paths::assetDir()};
            }
            double lightType = 0.0, intensity = 1.0;
            if (kind == "light") {
                auto itT = p.asMap().find("lightType");
                if (itT != p.asMap().end() && !editGetScalar(p, "lightType", lightType))
                    return nl::editor::RpcError{101, "scene.addEntity: bad field 'lightType'"};
                if (lightType != 0.0 && lightType != 1.0)
                    return nl::editor::RpcError{101, "scene.addEntity: lightType must be 0 (directional) or 1 (point)"};
                auto itI = p.asMap().find("intensity");
                if (itI != p.asMap().end() && !editGetScalar(p, "intensity", intensity))
                    return nl::editor::RpcError{101, "scene.addEntity: bad field 'intensity'"};
                if (intensity < 0.0)
                    return nl::editor::RpcError{101, "scene.addEntity: intensity must be >= 0"};
            }
            // 新实体无环风险（尚无子链），只验 parent 存在性。
            if (parent != 0 && !editWorld->exists(static_cast<nl::scene::EntityID>(parent)))
                return nl::editor::RpcError{100, "scene.addEntity: unknown parent entity"};
            auto ent = editWorld->newEntity(name);
            if (parent != 0)
                editWorld->setParent(ent.getID(),
                                     std::optional<nl::scene::EntityID>(
                                         static_cast<nl::scene::EntityID>(parent)));
            if (kind == "model") {
                ent.addComponent(std::make_unique<nl::scene::TransformComponent>(ent));
                auto mc = std::make_unique<nl::scene::ModelComponent>(ent);
                mc->meshFile = mesh;
                ent.addComponent(std::move(mc));
            } else if (kind == "light") {
                auto lc = std::make_unique<nl::scene::LightComponent>(ent);
                lc->type = static_cast<int>(lightType);
                lc->intensity = static_cast<float>(intensity);
                ent.addComponent(std::move(lc));
            }
            editWorld->flushEntityCreationAndRemoval();
            pushStructural(static_cast<std::uint64_t>(ent.getID()), true);   // M-E12：undo=删新实体
            nl::editor::msgpack::Map m;
            m["ok"] = (std::int64_t)1;
            m["id"] = static_cast<std::int64_t>(ent.getID());
            m["name"] = name;
            m["kind"] = kind;
            return nl::editor::RpcValue(std::move(m));
        });
        // ---- scene.removeEntity {id}（父删递归删子；flush 即时落表）----
        // M-E12：删除前先抓子树快照（undo 重建数据源；删后抓 = 空树假快照）。
        bridge.registerHandler("scene.removeEntity", [this, pushStructural](const nl::editor::RpcValue& p) -> nl::editor::RpcResult {
            if (!editWorld) return editErrNeedsWorld();
            if (!p.isMap()) return editErrMap("scene.removeEntity");
            std::uint64_t id = 0;
            if (!editGetU64(p, "id", id))
                return nl::editor::RpcError{101, "scene.removeEntity: missing field 'id'"};
            if (!editWorld->exists(static_cast<nl::scene::EntityID>(id)))
                return nl::editor::RpcError{100, "scene.removeEntity: unknown entity"};
            pushStructural(id, false);   // M-E12：删除前抓快照（undo=重建数据源）
            editWorld->removeEntity(static_cast<nl::scene::EntityID>(id));
            editWorld->flushEntityCreationAndRemoval();
            nl::editor::msgpack::Map m;
            m["ok"] = (std::int64_t)1;
            m["id"] = static_cast<std::int64_t>(id);
            return nl::editor::RpcValue(std::move(m));
        });

        // ---- M-E10：scene.getProps {id}（显式描述表遍历）----
        bridge.registerHandler("scene.getProps", [this](const nl::editor::RpcValue& p) -> nl::editor::RpcResult {
            if (!editWorld) return editErrNeedsWorld();
            if (!p.isMap()) return editErrMap("scene.getProps");
            std::uint64_t id = 0;
            if (!editGetU64(p, "id", id))
                return nl::editor::RpcError{101, "scene.getProps: missing field 'id'"};
            if (!editWorld->exists(static_cast<nl::scene::EntityID>(id)))
                return nl::editor::RpcError{100, "scene.getProps: unknown entity"};
            nl::editor::msgpack::Array props;
            auto pushV = [](const float* v, int n) {
                nl::editor::msgpack::Array a;
                for (int c = 0; c < n; ++c) a.push_back((double)v[c]);
                return nl::editor::RpcValue(std::move(a));
            };
            auto pushProp = [&](const char* comp, const char* nm, const char* ty,
                                nl::editor::RpcValue val,
                                double mn = 0.0, double mx = 0.0, bool hasRange = false) {
                nl::editor::msgpack::Map m;
                m["component"] = comp;
                m["name"] = nm;
                m["type"] = ty;
                m["value"] = std::move(val);
                if (hasRange) { m["min"] = mn; m["max"] = mx; }
                props.push_back(nl::editor::RpcValue(std::move(m)));
            };
            if (auto* t = editWorld->getComponent<nl::scene::TransformComponent>(
                    static_cast<nl::scene::EntityID>(id))) {
                pushProp("Transform", "position", "vec3", pushV(&t->local.position.x, 3));
                pushProp("Transform", "scale", "vec3", pushV(&t->local.scale.x, 3));
                pushProp("Transform", "rotation", "quat", pushV(&t->local.rotation.x, 4));
            }
            if (auto* mc = editWorld->getComponent<nl::scene::ModelComponent>(
                    static_cast<nl::scene::EntityID>(id))) {
                pushProp("Model", "meshFile", "string", nl::editor::RpcValue(mc->meshFile));
                pushProp("Model", "tint", "color", pushV(&mc->tint.x, 3));
                pushProp("Model", "roughness", "float", (double)mc->roughness, 0.0, 1.0, true);
                pushProp("Model", "metallic", "float", (double)mc->metallic, 0.0, 1.0, true);
            }
            if (auto* lc = editWorld->getComponent<nl::scene::LightComponent>(
                    static_cast<nl::scene::EntityID>(id))) {
                pushProp("Light", "type", "int", (double)lc->type, 0.0, 1.0, true);
                pushProp("Light", "direction", "vec3", pushV(&lc->direction.x, 3));
                pushProp("Light", "color", "color", pushV(&lc->color.x, 3));
                pushProp("Light", "intensity", "float", (double)lc->intensity, 0.0, 20.0, true);
                pushProp("Light", "position", "vec3", pushV(&lc->position.x, 3));
                pushProp("Light", "range", "float", (double)lc->range, 0.1, 100.0, true);
                pushProp("Light", "shadow", "bool", (double)(lc->shadow ? 1 : 0));
            }
            nl::editor::msgpack::Map m;
            m["id"] = static_cast<std::int64_t>(id);
            m["name"] = editWorld->getName(static_cast<nl::scene::EntityID>(id));
            m["props"] = nl::editor::RpcValue(std::move(props));
            return nl::editor::RpcValue(std::move(m));
        });
        // ---- M-E10：scene.setProp {id, component, name, value}（显式分发）----
        bridge.registerHandler("scene.setProp", [this, refreshObjectMatrices, syncLightBuffer](const nl::editor::RpcValue& p) -> nl::editor::RpcResult {
            if (!editWorld) return editErrNeedsWorld();
            if (!p.isMap()) return editErrMap("scene.setProp");
            std::uint64_t id = 0;
            if (!editGetU64(p, "id", id))
                return nl::editor::RpcError{101, "scene.setProp: missing field 'id'"};
            auto itC = p.asMap().find("component");
            auto itN = p.asMap().find("name");
            if (itC == p.asMap().end() || !itC->second.isStr() ||
                itN == p.asMap().end() || !itN->second.isStr())
                return nl::editor::RpcError{101, "scene.setProp: need string fields 'component' and 'name'"};
            if (p.asMap().find("value") == p.asMap().end())
                return nl::editor::RpcError{101, "scene.setProp: missing field 'value'"};
            if (!editWorld->exists(static_cast<nl::scene::EntityID>(id)))
                return nl::editor::RpcError{100, "scene.setProp: unknown entity"};
            const nl::scene::EntityID eid = static_cast<nl::scene::EntityID>(id);
            const std::string comp = itC->second.asStr();
            const std::string name = itN->second.asStr();
            const char* what = "scene.setProp";
            // M-E12：组件字段抓值（写前抓旧 / 写后回读新——含钳制后真值，共用一函数）。
            auto grabProp = [&](const nl::scene::EntityID e, const std::string& cmp,
                                const std::string& nm, float* f4, double* s, bool* b,
                                std::string* str, std::string* vk) -> bool {
                auto cp3 = [](const auto& v, float* d) { d[0]=v.x; d[1]=v.y; d[2]=v.z; };
                if (cmp == "Transform") {
                    auto* t = editWorld->getComponent<nl::scene::TransformComponent>(e);
                    if (!t) return false;
                    if (nm == "position") { cp3(t->local.position, f4); *vk = "vec"; return true; }
                    if (nm == "scale")    { cp3(t->local.scale, f4); *vk = "vec"; return true; }
                    if (nm == "rotation") {
                        f4[0]=t->local.rotation.x; f4[1]=t->local.rotation.y;
                        f4[2]=t->local.rotation.z; f4[3]=t->local.rotation.w;
                        *vk = "vec"; return true;
                    }
                    return false;
                }
                if (cmp == "Model") {
                    auto* mc = editWorld->getComponent<nl::scene::ModelComponent>(e);
                    if (!mc) return false;
                    if (nm == "meshFile")  { *str = mc->meshFile; *vk = "string"; return true; }
                    if (nm == "tint")      { cp3(mc->tint, f4); *vk = "vec"; return true; }
                    if (nm == "roughness") { *s = mc->roughness; *vk = "scalar"; return true; }
                    if (nm == "metallic")  { *s = mc->metallic; *vk = "scalar"; return true; }
                    return false;
                }
                if (cmp == "Light") {
                    auto* lc = editWorld->getComponent<nl::scene::LightComponent>(e);
                    if (!lc) return false;
                    if (nm == "type")      { *s = lc->type; *vk = "scalar"; return true; }
                    if (nm == "direction") { cp3(lc->direction, f4); *vk = "vec"; return true; }
                    if (nm == "color")     { cp3(lc->color, f4); *vk = "vec"; return true; }
                    if (nm == "position")  { cp3(lc->position, f4); *vk = "vec"; return true; }
                    if (nm == "intensity") { *s = lc->intensity; *vk = "scalar"; return true; }
                    if (nm == "range")     { *s = lc->range; *vk = "scalar"; return true; }
                    if (nm == "shadow")    { *b = lc->shadow; *vk = "bool"; return true; }
                    return false;
                }
                return false;
            };
            // 写前抓旧值（分发成功才入栈；undo/redo 写回镜像复用此载荷）。
            EditCmd undoC;
            undoC.kind = EditCmd::Kind::Prop;
            undoC.id = id;
            undoC.comp = comp;
            undoC.propName = name;
            grabProp(eid, comp, name, undoC.fOld, &undoC.sOld, &undoC.bOld,
                     &undoC.strOld, &undoC.propValueKind);
            float v[4] = {};
            double s = 0.0;
            // modelIds 里找到实例行（渲染表直刷落点）。
            auto idxOf = [this](nl::scene::EntityID e) -> long long {
                if (!sceneModelIdsMut) return -1;
                for (std::size_t k = 0; k < sceneModelIdsMut->size(); ++k)
                    if ((*sceneModelIdsMut)[k] == e) return static_cast<long long>(k);
                return -1;
            };
            if (comp == "Transform") {
                auto* t = editWorld->getComponent<nl::scene::TransformComponent>(eid);
                if (!t) return nl::editor::RpcError{100, what + std::string(": entity has no Transform component")};
                if (name == "position" || name == "scale") {
                    if (!editGetVecN(p, "value", v, 3))
                        return nl::editor::RpcError{101, std::string(what) + ": value must be a 3-number array"};
                    if (name == "position") t->local.position = {v[0], v[1], v[2]};
                    else                    t->local.scale = {v[0], v[1], v[2]};
                } else if (name == "rotation") {
                    if (!editGetVecN(p, "value", v, 4))
                        return nl::editor::RpcError{101, std::string(what) + ": rotation value must be a 4-number array (x,y,z,w)"};
                    t->local.rotation = {v[0], v[1], v[2], v[3]};
                } else {
                    return nl::editor::RpcError{100, what + std::string(": unknown Transform prop '") + name + "'"};
                }
                refreshObjectMatrices();
            } else if (comp == "Model") {
                auto* mc = editWorld->getComponent<nl::scene::ModelComponent>(eid);
                if (!mc) return nl::editor::RpcError{100, what + std::string(": entity has no Model component")};
                if (name == "meshFile") {
                    auto itV = p.asMap().find("value");
                    if (!itV->second.isStr())
                        return nl::editor::RpcError{101, std::string(what) + ": meshFile value must be a string"};
                    if (!nl::scene::validGlbAssetName(itV->second.asStr().c_str()))
                        return nl::editor::RpcError{101, std::string(what) + ": meshFile '" +
                                                        itV->second.asStr() + "' rejected by asset whitelist"};
                    if (!editGlbAssetExists(itV->second.asStr()))
                        return nl::editor::RpcError{101, std::string(what) + ": asset '" +
                                                        itV->second.asStr() + "' not found under " + nl::core::paths::assetDir()};
                    mc->meshFile = itV->second.asStr();   // 集合签名变化 → 帧边界重建
                } else if (name == "tint") {
                    if (!editGetVecN(p, "value", v, 3))
                        return nl::editor::RpcError{101, std::string(what) + ": tint value must be a 3-number array"};
                    mc->tint = {std::min(1.0f, std::max(0.0f, v[0])),
                                std::min(1.0f, std::max(0.0f, v[1])),
                                std::min(1.0f, std::max(0.0f, v[2]))};
                } else if (name == "roughness" || name == "metallic") {
                    if (!editGetScalar(p, "value", s))
                        return nl::editor::RpcError{101, std::string(what) + ": value must be a number"};
                    const float f = std::min(1.0f, std::max(0.0f, static_cast<float>(s)));
                    if (name == "roughness") mc->roughness = f; else mc->metallic = f;
                } else {
                    return nl::editor::RpcError{100, what + std::string(": unknown Model prop '") + name + "'"};
                }
                const long long k = idxOf(eid);
                if (k >= 0 && sceneObjects) {
                    auto& d = (*sceneObjects)[static_cast<std::size_t>(k)];
                    d.tint[0] = mc->tint.x; d.tint[1] = mc->tint.y; d.tint[2] = mc->tint.z;
                    d.roughness = mc->roughness;
                    d.metallic = mc->metallic;
                    const auto* t = editWorld->getComponent<nl::scene::TransformComponent>(eid);
                    if (t) {
                        const auto wm = t->getWorldMatrix();
                        std::memcpy(d.world, wm.m, sizeof(d.world));
                    }
                }
            } else if (comp == "Light") {
                auto* lc = editWorld->getComponent<nl::scene::LightComponent>(eid);
                if (!lc) return nl::editor::RpcError{100, what + std::string(": entity has no Light component")};
                if (name == "type") {
                    if (!editGetScalar(p, "value", s) || (s != 0.0 && s != 1.0))
                        return nl::editor::RpcError{101, std::string(what) + ": type must be 0 (directional) or 1 (point)"};
                    // 点光约束先验（写前拒绝，不留半态）。
                    if (static_cast<int>(s) == 1 && lc->shadow)
                        return nl::editor::RpcError{101, std::string(what) + ": point light does not support shadow (directional only)"};
                    lc->type = static_cast<int>(s);
                } else if (name == "direction" || name == "color" || name == "position") {
                    if (!editGetVecN(p, "value", v, 3))
                        return nl::editor::RpcError{101, std::string(what) + ": value must be a 3-number array"};
                    nl::math::Vec3* dst = name == "direction" ? &lc->direction
                                        : name == "color"     ? &lc->color
                                                              : &lc->position;
                    *dst = {v[0], v[1], v[2]};
                } else if (name == "intensity" || name == "range") {
                    if (!editGetScalar(p, "value", s))
                        return nl::editor::RpcError{101, std::string(what) + ": value must be a number"};
                    if (name == "intensity") {
                        if (s < 0.0) return nl::editor::RpcError{101, std::string(what) + ": intensity must be >= 0"};
                        lc->intensity = static_cast<float>(s);
                    } else {
                        if (s <= 0.0) return nl::editor::RpcError{101, std::string(what) + ": range must be > 0"};
                        lc->range = static_cast<float>(s);
                    }
                } else if (name == "shadow") {
                    const auto& val = p.asMap().find("value")->second;
                    if (!val.isBool() && !val.isInt() && !val.isDouble())
                        return nl::editor::RpcError{101, std::string(what) + ": shadow value must be a bool"};
                    const bool b = val.isBool() ? val.asBool() : (val.isInt() ? val.asInt() != 0
                                                               : val.asDouble() != 0.0);
                    // 点光约束先验（写前拒绝，不留半态）。
                    if (b && lc->type == 1)
                        return nl::editor::RpcError{101, std::string(what) + ": point light does not support shadow (directional only)"};
                    lc->shadow = b;
                } else {
                    return nl::editor::RpcError{100, what + std::string(": unknown Light prop '") + name + "'"};
                }
                // 灯缓冲单 upload 同步（集合不变——数量/槽位不动）。
                if (sceneLightIds && sceneLights) {
                    for (std::size_t k = 0; k < sceneLightIds->size(); ++k)
                        if ((*sceneLightIds)[k] == eid) { syncLightBuffer(k); break; }
                }
            } else {
                return nl::editor::RpcError{100, what + std::string(": unknown component '") + comp + "'"};
            }
            // M-E12：写后回读新值（含钳制后真值）入栈——仅成功路径抵达此处。
            grabProp(eid, comp, name, undoC.fNew, &undoC.sNew, &undoC.bNew,
                     &undoC.strNew, &undoC.propValueKind);
            editPushUndo(std::move(undoC));
            nl::editor::msgpack::Map m;
            m["ok"] = (std::int64_t)1;
            m["id"] = static_cast<std::int64_t>(id);
            m["component"] = comp;
            m["name"] = name;
            return nl::editor::RpcValue(std::move(m));
        });
    }

    // ---- M-TOOL1：粒子调参 RPC（编辑器 Particle Tuner 面板通路）。----
    // normal/scene 两模式都 bind（只依赖 editRenderer，不依赖 World）；在
    // renderer 创建后由调用方显式 bindParticles(renderer.get())。
    // NFX1 JSON（nlohmann）↔ msgpack Value 递归桥：RPC 载荷结构化，编辑器
    // 直接吃 Value 无需 JSON 库；序列化/校验单一真源在 Particles::paramsNfxJson
    // /setParamsNfxJson（编辑器与文件加载同一校验面）。
    void bindParticles(nl::renderer::Renderer* renderer) {
        editRenderer = renderer;
        if (!renderer) return;
        auto j2v = [](const nlohmann::json& j, auto&& self) -> nl::editor::RpcValue {
            if (j.is_null()) return nl::editor::RpcValue();
            if (j.is_boolean()) return nl::editor::RpcValue(j.get<bool>());
            if (j.is_number_integer()) return nl::editor::RpcValue((std::int64_t)j.get<std::int64_t>());
            if (j.is_number()) return nl::editor::RpcValue(j.get<double>());
            if (j.is_string()) return nl::editor::RpcValue(j.get<std::string>());
            if (j.is_array()) {
                nl::editor::msgpack::Array a;
                for (const auto& el : j) a.push_back(self(el, self));
                return nl::editor::RpcValue(std::move(a));
            }
            nl::editor::msgpack::Map m;
            for (auto it = j.begin(); it != j.end(); ++it) m[it.key()] = self(it.value(), self);
            return nl::editor::RpcValue(std::move(m));
        };
        auto v2j = [](const nl::editor::RpcValue& v, auto&& self) -> nlohmann::json {
            if (v.isNil()) return nullptr;
            if (v.isBool()) return v.asBool();
            if (v.isInt()) return v.asInt();
            if (v.isDouble()) return v.asDouble();
            if (v.isStr()) return v.asStr();
            if (v.isArray()) {
                nlohmann::json j = nlohmann::json::array();
                for (const auto& el : v.asArray()) j.push_back(self(el, self));
                return j;
            }
            nlohmann::json j = nlohmann::json::object();
            for (const auto& kv : v.asMap()) j[kv.first] = self(kv.second, self);
            return j;
        };

        // getState → {active, name, alive, nfx:{NFX1 doc}}
        bridge.registerHandler("particles.getState",
                               [this, j2v](const nl::editor::RpcValue&) -> nl::editor::RpcResult {
            if (!editRenderer)
                return nl::editor::RpcError{100, "particles.getState: no renderer"};
            std::string json;
            if (!editRenderer->particlesGetStateJson(json))
                return nl::editor::RpcError{102, "particles.getState: serialize failed"};
            nl::editor::msgpack::Map m;
            try {
                const nlohmann::json j = nlohmann::json::parse(json);
                m["active"] = j.value("active", (std::int64_t)0);
                m["name"]   = j.value("name", "");
                m["alive"]  = j.value("alive", (std::int64_t)0);
                if (j.contains("nfx")) m["nfx"] = j2v(j["nfx"], j2v);
            } catch (const std::exception& e) {
                return nl::editor::RpcError{102, std::string("particles.getState: ") + e.what()};
            }
            return nl::editor::RpcValue(std::move(m));
        });

        // setParams {nfx: NFX1 doc} → 即时生效（模拟状态归零重启，同 loadNfx 口径）
        bridge.registerHandler("particles.setParams",
                               [this, v2j](const nl::editor::RpcValue& p) -> nl::editor::RpcResult {
            if (!editRenderer)
                return nl::editor::RpcError{100, "particles.setParams: no renderer"};
            if (!p.isMap())
                return nl::editor::RpcError{101, "particles.setParams: params must be a map"};
            auto it = p.asMap().find("nfx");
            if (it == p.asMap().end() || !it->second.isMap())
                return nl::editor::RpcError{101, "particles.setParams: missing map field 'nfx' (NFX1 doc)"};
            try {
                const std::string text = v2j(it->second, v2j).dump();
                if (!editRenderer->particlesSetParamsJson(text.c_str()))
                    return nl::editor::RpcError{102, editRenderer->lastError()};
            } catch (const std::exception& e) {
                return nl::editor::RpcError{102, std::string("particles.setParams: ") + e.what()};
            }
            nl::editor::msgpack::Map m;
            m["ok"] = std::int64_t(1);
            return nl::editor::RpcValue(std::move(m));
        });

        // saveNfx {path} → 当前参数序列化写盘
        bridge.registerHandler("particles.saveNfx",
                               [this](const nl::editor::RpcValue& p) -> nl::editor::RpcResult {
            if (!editRenderer)
                return nl::editor::RpcError{100, "particles.saveNfx: no renderer"};
            if (!p.isMap())
                return nl::editor::RpcError{101, "particles.saveNfx: params must be a map"};
            auto it = p.asMap().find("path");
            if (it == p.asMap().end() || !it->second.isStr() || it->second.asStr().empty())
                return nl::editor::RpcError{101, "particles.saveNfx: missing string field 'path'"};
            if (!editRenderer->particlesSaveNfx(it->second.asStr().c_str()))
                return nl::editor::RpcError{102, "particles.saveNfx: " + editRenderer->lastError()};
            nl::editor::msgpack::Map m;
            m["ok"] = std::int64_t(1);
            m["path"] = it->second.asStr();
            return nl::editor::RpcValue(std::move(m));
        });

        // loadNfx {path} → 加载 .nfx（编辑器 Load 按钮；同 --nfx 旗标语义）
        bridge.registerHandler("particles.loadNfx",
                               [this](const nl::editor::RpcValue& p) -> nl::editor::RpcResult {
            if (!editRenderer)
                return nl::editor::RpcError{100, "particles.loadNfx: no renderer"};
            if (!p.isMap())
                return nl::editor::RpcError{101, "particles.loadNfx: params must be a map"};
            auto it = p.asMap().find("path");
            if (it == p.asMap().end() || !it->second.isStr() || it->second.asStr().empty())
                return nl::editor::RpcError{101, "particles.loadNfx: missing string field 'path'"};
            // 注意：loadParticlesNfx 走 Renderer::loadParticlesNfx（lastError 通道）。
            if (!editRenderer->loadParticlesNfx(it->second.asStr().c_str()))
                return nl::editor::RpcError{102, "particles.loadNfx: " + editRenderer->lastError()};
            nl::editor::msgpack::Map m;
            m["ok"] = std::int64_t(1);
            m["path"] = it->second.asStr();
            return nl::editor::RpcValue(std::move(m));
        });
    }
};

// ---- M-SP1：--sprite-demo（世界空间 2D 精灵，缺省关 = 零扰动）----
// 消费面：多图集注册（id1 敌人+地形 / id2 道具）+ 逐桶 draw（3 图集 x 多层
// 强制切桶）+ flipbook 式帧选择 + 预乘 alpha 半透明 tint。数据全部帧号纯
// 函数：图集像素 static 生成一次，sprite 阵列每帧由 frame 重建 —— 截图
// 路径下同一帧号双后端逐字节可复现（PNG 基线前提）。
struct SpriteDemoState {
    std::vector<std::uint8_t> enemyPixels;              // id 1: 128x64 (4x2 格 32px)
    std::vector<std::uint8_t> propPixels;               // id 2: 64x64  (4x4 格 16px)
    nl::sprite::SpriteDesc sprites[24] = {};
    nl::renderer::Sprite2DAtlasRequest atlases[2] = {};
    bool built = false;

    // 程序化图集（一次生成）。id1 上排 = 敌人 4 帧（圆形 blob，帧间半径/眼位
    // 变化），下排 = 地形 4 格（草/土/石/水 + 2px 格边，UV 错误可见）。id2 =
    // 16 个道具小格，色相递进、alpha 64/255 起（验证预乘混合边界）。
    void buildAtlases() {
        if (built) return;
        built = true;
        enemyPixels.assign(128u * 64u * 4u, 0u);
        auto put = [&](std::vector<std::uint8_t>& px, std::uint32_t texW,
                       std::uint32_t x, std::uint32_t y,
                       std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
            const std::size_t o = (std::size_t(y) * texW + x) * 4u;
            px[o + 0] = r; px[o + 1] = g; px[o + 2] = b; px[o + 3] = a;
        };
        for (std::uint32_t y = 0; y < 64; ++y) {
            for (std::uint32_t x = 0; x < 128; ++x) {
                const std::uint32_t cell = (y / 32u) * 4u + (x / 32u);
                const bool border = (x % 32u < 2) || (y % 32u < 2);
                if (y < 32u) {
                    // 敌人帧 cell 0..3：以格中心为圆心的 blob，帧序半径收缩。
                    const float cx = float(x % 32u) - 15.5f, cy = float(y % 32u) - 15.5f;
                    const float rad = 13.0f - float(cell) * 1.5f;
                    const float d = std::sqrt(cx * cx + cy * cy);
                    const bool eye = d < 3.0f && cx < -2.0f;   // 单眼偏左
                    const std::uint8_t body = eye ? 20u : std::uint8_t(200u - cell * 25u);
                    if (border)            put(enemyPixels, 128u, x, y, 30, 20, 40, 255);
                    else if (d <= rad)     put(enemyPixels, 128u, x, y, body, 60, 90, 255);
                    else                   put(enemyPixels, 128u, x, y, 0, 0, 0, 0);
                } else {
                    // 地形 tile cell 4..7：草/土/石/水底色 + 确定性棋盘噪点。
                    static const std::uint8_t base[4][3] = {
                        {60, 140, 70}, {140, 100, 60}, {110, 110, 115}, {55, 90, 160}};
                    const std::uint32_t t = cell - 4u;
                    const bool check = ((x / 4u) + (y / 4u)) % 2u == 0u;
                    const std::uint8_t v = check ? 255u : 210u;
                    const std::uint8_t r = std::uint8_t(base[t][0] * v / 255u);
                    const std::uint8_t g = std::uint8_t(base[t][1] * v / 255u);
                    const std::uint8_t b2 = std::uint8_t(base[t][2] * v / 255u);
                    if (border) put(enemyPixels, 128u, x, y, 25, 25, 28, 255);
                    else        put(enemyPixels, 128u, x, y, r, g, b2, 255);
                }
            }
        }
        propPixels.assign(64u * 64u * 4u, 0u);
        for (std::uint32_t y = 0; y < 64; ++y) {
            for (std::uint32_t x = 0; x < 64; ++x) {
                const std::uint32_t cell = (y / 16u) * 4u + (x / 16u);
                const bool border = (x % 16u < 1) || (y % 16u < 1);
                const float hue = float(cell) / 16.0f;
                const std::uint8_t r = std::uint8_t(40.0f + 200.0f * hue);
                const std::uint8_t g = std::uint8_t(40.0f + 200.0f * (1.0f - hue));
                const std::uint8_t b = std::uint8_t(120.0f + 60.0f * hue);
                const std::uint8_t a = std::uint8_t(64u + cell * 12u);   // 64..244
                if (border) put(propPixels, 64u, x, y, 255, 255, 255, 200);
                else        put(propPixels, 64u, x, y, r, g, b, a);
            }
        }
        atlases[0].textureId = 1;
        atlases[0].rgba = enemyPixels.data();
        atlases[0].width = 128; atlases[0].height = 64;
        atlases[1].textureId = 2;
        atlases[1].rgba = propPixels.data();
        atlases[1].width = 64; atlases[1].height = 64;
    }

    // 帧号 -> 确定性 sprite 阵列。格子 UV 手工换算（cell -> [0,1] 子矩形）。
    static nl::sprite::UvRect cellUv(std::uint32_t cx, std::uint32_t cy,
                                     std::uint32_t gx, std::uint32_t gy) {
        nl::sprite::UvRect r;
        r.u0 = float(cx) / float(gx); r.u1 = float(cx + 1) / float(gx);
        r.v0 = float(cy) / float(gy); r.v1 = float(cy + 1) / float(gy);
        return r;
    }
    void buildFrame(std::uint64_t frame) {
        buildAtlases();
        using TextureIdT = nl::sprite::TextureId;
        int n = 0;
        auto add = [&](float x, float y, float w, float h, nl::sprite::UvRect uv,
                       const float* rgba, float rot, TextureIdT id, std::uint32_t layer) {
            nl::sprite::SpriteDesc& s = sprites[n++];
            s.x = x; s.y = y; s.width = w; s.height = h;
            s.rotation = rot; s.originX = 0.5f; s.originY = 0.5f;
            s.uv = uv;
            for (int k = 0; k < 4; ++k) s.color[k] = rgba[k];
            s.textureId = id;
            s.layer = layer;
            s.sequence = 0;   // SpriteBatch::add 重编（提交序即稳定序）
        };
        // 地板：8 块 tile（layer 0，id1 下排草/土交替），沿屏幕底边铺一排。
        // M-SP0 投影语义：world y 正方向 = 屏幕向下、原点经 cameraX/Y 重定位
        //（见下方 camera 换算），因此地板放 y=+3.2、装饰层放负 y（屏幕上方）。
        for (int i = 0; i < 8; ++i) {
            const nl::sprite::UvRect uv = cellUv(std::uint32_t(i) % 4u, 1u, 4u, 2u);
            const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            add(-7.0f + 2.0f * i, 3.2f, 2.0f, 2.0f, uv, white, 0.0f, 1u, 0u);
        }
        // 敌人：id1 上排 4 帧 flipbook（8 帧换一帧），idle 弹跳 + 轻微摇摆。
        {
            const std::uint32_t cell = std::uint32_t(frame / 8u) % 4u;
            const nl::sprite::UvRect uv = cellUv(cell, 0u, 4u, 2u);
            const float hop = std::abs(std::sin(float(frame) * 0.1f)) * 0.3f;
            const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            add(0.0f, hop, 2.4f, 2.4f, uv, white,
                std::sin(float(frame) * 0.05f) * 0.1f, 1u, 1u);
        }
        // 环绕道具：10 个小球（id2，格 i%16），绕敌人均速旋转 —— 多桶同层
        // 强制切桶（同层 id1 与 id2 交错出现 → 两个桶）。
        for (int i = 0; i < 10; ++i) {
            const float ang = float(i) * (6.28318f / 10.0f) + float(frame) * 0.05f;
            const nl::sprite::UvRect uv = cellUv(std::uint32_t(i) % 4u,
                                                 std::uint32_t(i) / 4u, 4u, 4u);
            const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            add(std::cos(ang) * 4.5f, std::sin(ang) * 2.6f,
                0.9f, 0.9f, uv, white, ang, 2u, 1u);
        }
        // 半透明大格：5 个 alpha 0.5 的 tint 格（layer 2，id2）叠在敌群上方，
        // 验证预乘 One/InvSrcAlpha 的半透明叠加正确性。
        for (int i = 0; i < 5; ++i) {
            const nl::sprite::UvRect uv = cellUv(std::uint32_t(i), 3u, 4u, 4u);
            const float tint[4] = {1.0f, 0.6f, 0.3f, 0.5f};
            add(-6.0f + 3.0f * i, -3.6f, 2.5f, 2.5f, uv, tint,
                0.0f, 2u, 2u);
        }
    }
};

struct VehicleCVars {
    nl::core::console::CVar* throttleScale = nullptr;
    nl::core::console::CVar* steerScale    = nullptr;
    nl::core::console::CVar* debug         = nullptr;
};

// ---- 跨 TU 函数（原 main.cpp 匿名 namespace，去 static 化）----
Options parseArgs(int argc, char** argv);
int runSelfTest();
int runNormal(const Options& o, bool cluster = false, bool lodMode = false,
              bool dagTop = false, bool cullMode = false, bool dagMode = false,
              bool skinMode = false, bool hizMode = false,
              bool visbufMode = false, bool pullingMode = false,
              bool inputHudMode = false, bool rtMode = false,
              bool shadowMode = false, bool referenceMode = false,
              bool probeMode = false, bool restirMode = false,
              bool probeAdaptiveMode = false);
int runScene(const Options& o);
int runMode(nl::core::ViewMode mode, const Options& o);
std::function<void()> registerViewerConsole(nl::viewer::ViewerCamera* camera, bool* hudEnabled,
                                            void* parentWindow = nullptr);
bool applyLightCvars(nl::renderer::FrameParams& fp);
void applySunOverride(nl::renderer::FrameParams& fp, float sun);
void applyWaterCvar(nl::renderer::Renderer* renderer, bool startupWater);
void applyRenderCvars(nl::renderer::FrameParams& fp);
void registerRenderCvars();
bool prepareScreenshotDirs(const std::string& path, std::string& outError);
void maybeTriggerRenderDocCapture(std::uint64_t frameOneBased, int wantFrame);
VehicleCVars registerVehicleConsole(bool* driveHudOn);
nl::core::Matrix4 computeMirrorViewProjection(nl::viewer::ViewerCamera& camera,
                                              float yawDeg, float pitchDeg,
                                              float dist, float aspect);
auto resolveViewProjection(nl::viewer::ViewerCamera& camera, nl::physics::DebugScene& scene)
    -> decltype(camera.viewProjection());
void registerGameConsole(nl::core::GameClock* clock);
const char* shadingName(int s);

void propPanelSync(nl::renderer::PropPanel::State& st, std::uint32_t& builtGen,
                   bool scriptLoaded);
} // namespace nl::renderer::detail
