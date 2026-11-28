#pragma once

// M0.2：renderer 是唯一允许出现图形 API / NVRHI 符号的模块。
// 公开接口只暴露 POD 与 std 类型：viewer/ 与 core/ 不接触任何后端类型。
// 后端由顶层 CMake 的 NL_GRAPHICS_BACKEND 在编译期选定，切换后端不需要装任何厂商 SDK。

#include <cstdint>
#include <memory>
#include <string>

#include "nl/renderer/input_debug.hpp"   // P8 M-I2：HudFrame::inputDebug 的 POD 定义
#include "nl/renderer/nav_panel.hpp"     // P8 M-N2：HudFrame::navPanelState 的 POD 定义
#include "nl/renderer/prop_panel.hpp"    // P8 M-SC10：HudFrame::propPanelState 的 POD 定义
#include "nl/sprite/sprite_desc.hpp"     // M-SP0：Sprite2DFrame 只带 core 纯 POD 指针，公开头零图形符号

// M-SP1-d：sprite atlas <-> RmlUi 共享通道需要 ITexture 指针签名。公开头保持
// 零 NVRHI include 纪律——只在全局层前向声明（放 nl::renderer 内会变成嵌套
// namespace nl::renderer::nvrhi，污染子命名空间的 nvrhi:: 查找——r2 构建实证）。
namespace nvrhi { class ITexture; }

namespace nl::renderer {

// M-SP1-d：RmlUi <sprite> element 的 atlas 纹理账本 key 段（sprite textureId
// 直接加在基数上）。0 保留 = RmlUi 「无纹理 → 白像素兜底」约定，sprite key 必非 0。
inline constexpr std::uintptr_t kRmlSpriteTexKeyBase = std::uintptr_t(0x51000000u);

struct Status {
    const char* backend;      // "dx12" / "vulkan"
    const char* stage;        // 当前里程碑
    bool        deviceReady;  // status() 是编译期信息，恒为 false；设备状态看 Renderer::valid()
};

Status status();

// M0.5 HUD 的无 GPU 自检（顶点布局 / 投影矩阵 / POD 尺寸），供 --selftest 调用。
bool hudSelfTest();

// M-RG0 薄图无 GPU 自检：依赖边推断（RAW/WAR/WAW）、稳定拓扑（注册序
// tie-break）、显式 after 拉前、环拒绝、重复名拒绝。供 --selftest 调用。
bool renderGraphSelfTest();

// S0 第三条硬指标的机械证据：核对字节码目录（nl::core::paths::shaderDir()）下
// 每份 .slang 都同时产出了
// SPIR-V（魔数 0x07230203）与 DXIL（魔数 'DXBC'）的 vs/ps 四个文件，共 8 个产物。
// report 里逐项列出文件名与字节数，--selftest 会打印出来。
bool shaderArtifactsSelfTest(std::string& report);

struct Extent {
    std::uint32_t width  = 0;
    std::uint32_t height = 0;
};

struct ClearColor {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 1.0f;
};

// M0.4 每帧参数：与 model.slang 的 SceneConstants cbuffer 逐字节对应（列主序矩阵）。
// 公开头只放 POD，viewer/core 不需要认识任何 NVRHI / 图形 API 类型。
struct FrameParams {
    float mvp[16]     = {};
    float model[16]   = {};
    float lightDir[4] = {0.45f, 0.80f, 0.50f, 0.28f};  // xyz 方向, w = 环境光
    // M-WEA1（Q-WE5 已拍板）：天气链参数，缺省 = M10.1 sky.slangh 常量/白光
    // → trace/cache/gather/refGI 各 CB 改读字段后，--weather 关时 bytes 保形；
    // --weather-seed >=0 开启时 viewer 用 WeatherState 调制值覆写。
    float weatherZenith[3]  = {0.16f, 0.30f, 0.58f};   // 天顶色（终值，CPU 已调制）
    float weatherHorizon[3] = {0.62f, 0.71f, 0.84f};   // 地平线色（终值）
    float weatherSunCol[3]  = {1.0f, 1.0f, 1.0f};      // 太阳 RGB（色温换算）
    float weatherSunIntensity = 1.0f;                  // 0..1 直光能量（×2.5 基准强度）
    // M-NL2 后续（拍板 B）：scene 光栅链 ambient 昼因子。viewer 天气分支写
    // sunIntensity（0..1）；scene.cpp 渲染期把灯缓冲头 [0].y 调制为
    // sceneAmbient_ × scale。缺省 1 = 非天气路径零写入 → 历史 bytes 保形。
    float weatherAmbientScale = 1.0f;
    // M-WEA2（Q-W2-2=C1）：高度雾参数。缺省 0 = 雾关 → T≡1 → 全链 bytes 保形。
    // 雾色不单发：消费端取 weatherHorizon 同源（D22 ②）。
    float weatherFogDensity  = 0.0f;                   // 1/m（0 = 雾关）
    float weatherFogHeight   = 0.0f;                   // m
    // M-WEA3（Q-W3-1=A2 / Q-W3-2=B1）：地面湿度 0..1（湿材质直光侧消费；
    // 缺省 0 = 干 → 湿化恒等式 bytes 保形）+ 帧间天气差 reject（filter 态
    // validHistory 单帧清零，防渐变天气 GI 亮度滞后；缺省 false 保形）。
    float weatherWetness     = 0.0f;                   // 0..1（0 = 干）
    bool  weatherHistoryReject = false;                // filter 态单帧历史拒绝
    // M-NL1（Q-NL3 A 方案）：屏幕空间 God Rays——单光源 = 场景最强点光源
    //（CPU 投影进 CB），缺省关 = applyGodRays 整体跳过 + 复合权重 0 保 bytes。
    bool  godraysEnable      = false;
    float godraysWeight      = 0.4f;                   // 复合权重（tonemap 端）
    // GPF-RENDER M1：GPF deferred 链总闸（docs/GPF-RENDER-PLAN.md）。缺省关 =
    // Scene::drawGpfGBuffer 整体不执行、GBuffer RT 零绑定零状态变化 → 既有链
    // bytes 保形（bloom/godrays/mirror 旗标缺省关先例同口径）。
    bool  gpfEnable          = false;
    // GPF-RENDER M2：ambient pass（SSAO）的相机输入。上游 ambient.frag 静态声明
    // viewMatrix/projectionMatrix/inverseProjectionViewMatrix/cameraClip 四个 uniform，
    // 引擎侧 mvp 是合成矩阵不可分解 → 由调用方（viewer / 游戏仓）分别下发。
    // 缺省全 0：gpfEnable 关时不消费；开而漏填 = 画面全黑（可立即发现，无静默错）。
    float gpfCameraView[16]  = {};   // world→view（右手系 look -Z，列主序）
    float gpfCameraProj[16]  = {};   // view→clip（perspectiveZO，NDC z∈[0,1]）
    // 上游 r3d_messages.cpp:42-43：cameraClip = (f/(f-n), fn/(n-f))
    float gpfCameraClip[2]   = {};   // x=depthParamNear y=depthParamFar
    // 调试呈现选择：3=正式（postprocess 上屏，M3 起缺省）；0=GBuffer albedo
    // 1=已打光 accum 2=SSAO 灰度（后三者是 M2 遗留的中间 RT 直拷通道，M3 起 1 含直光）
    int   gpfViewMode        = 3;
    // M2 验收用：SSAO 开/关对比（上游是 shader 里注释掉 `SSAO = 1;`，本仓做成运行时
    // 开关）。缺省 1 = 开；0 = 强制 SSAO=1（accum 只剩去饱和环境项）。仅 gpfEnable 下有效。
    int   gpfSsaoEnable      = 1;
    // GPF-RENDER M3：lighting pass 的太阳参数。口径照上游 match.cpp:504 /
    // generic.object —— 方向光用「超大位置」表达：
    //   gpfSunPosition = 太阳单位方向 * 10000（**不是**归一化方向；shader 里走
    //     normalize(lightPosition - worldPosition)，靠 1e4 距离把方向近似成常量）
    //   gpfSunRadius   = 1000000（falloff=(1-d/1e6)^2 ≈ 1）
    //   gpfSunColor    = noon/dusk 插值后的颜色（上游乘以 brightness 后下发）
    // 缺省 = 上游 SetRandomSunParams 的 sane default (-1.2,0.4,1.0) 归一化
    // (-0.744,0.248,0.620) 后经 Z-up→Y-up 转换 (x,y,z)→(x,z,-y) 再 *1e4，
    // 颜色取 noon 档 (0.9,0.8,1.0)*1.4 —— viewer 不填也能出正确直光。
    // M5 游戏仓接线时按同一换算下发比赛自己的太阳（match.cpp:496-523 的随机化流程）。
    float gpfSunPosition[3]  = {-7442.1f, 6201.7f, -2480.7f};
    float gpfSunColor[3]     = {1.26f, 1.12f, 1.40f};
    float gpfSunRadius       = 1000000.0f;
    // 上游 cameraPosition = viewMatrix.GetInverse().GetTranslation()（眼睛世界坐标）
    float gpfCameraPosition[3] = {};
    // 上游 r3d_messages.cpp:246：fogScale = 0.8 - NormalizedClamp(fov, 20, 100) * 0.6
    float gpfFogScale        = 0.8f;
    // GPF-RENDER M4：shadow map 开关（上游 per-light `SetShadow(true)`：比赛主光
    // 开阴影、菜单/测试灯关）。缺省 false = 深度 pass 整体不执行、lighting 的
    // has_shadow 恒 0 → 与 M3 逐像素一致（A/B 基线 + bytes 保形）。阴影相机
    // （正交盒 ±75、near -150、far 150、跟随相机 2D 位置 + 70 高度）由引擎内部
    // 按 gpfSunPosition / gpfCameraPosition 推导，不新增下发面（上游同一份数据）。
    bool  gpfShadowEnable    = false;
    // M-NL0：bloom post-chain 辉光（docs/nl/NL-PLAN.md）。缺省关 → psTonemap
    // 复合 +bloom*0 IEEE 恒等 → 历史用例 bytes 保形（M-WEA0 旗标缺省关先例）。
    bool  bloomEnable    = false;
    float bloomThreshold = 0.7f;                       // 亮部软阈值（亮度空间）
    float bloomWeight    = 0.5f;                       // 复合加法权重
    // M-WAT1（water 轨，拍板 A）：水体时间（viewer 固定步进累积 = frameIdx ×
    // GameClock::kStep，禁 wall-clock；缺省 0 = 静止水面，确定性重放逐字节）。
    float waterTime          = 0.0f;
    // M-WAT2（拍板 Q-WA7=A）：--water-noreflect 验收旗标（composite 反射项归零，
    // WATER-PLAN §6.1「关反射水体感几乎不变即不合格」A/B 对比用；缺省 false）。
    bool  waterNoReflect     = false;
    // M-WAT2：--water-norefract 验收旗标（折射路径整体关闭，refract = in-scatter
    // only；WATER-PLAN §6.2 折射 A/B 硬闸用；缺省 false）。
    bool  waterNoRefract     = false;
    // M-WAT3：--water-noshore 验收旗标（岸线软化关闭，fade 归 1；WATER-PLAN
    // §9d 岸线 A/B 硬闸用；缺省 false）。
    bool  waterNoShore       = false;
    // M-GAME-FACADE（2026-11-22 拍板 A）：窗户距离淡出——b2 MatResolveConstants
    // 空槽 .z/.y 传输，shader 侧 baseColor 按 UV 梯度 LOD 混向贴图均值色。
    // [start, end] = LOD 区间；end<=0（缺省）= 关 → mc[2]/mc[3]=0 → 全链 bytes
    // 保形（textured 冻结基线不受影响；gz-drive --facade-fade 打开）。
    float facadeFadeStart    = 0.0f;
    float facadeFadeEnd      = 0.0f;
    // M-RT0（后视镜，2026-11-16 拍板方案②/Q1~Q5 默认）：mirrorEnable 开 = Scene
    // 以 mirrorMvp（后向相机 yaw+180 的 viewProj，viewer 侧算好）再画一遍 sceneBatches_
    // 到半分辨率 RT，present 阶段 quad blit 到屏幕右下角。缺省关 = 整块不执行、
    // mirrorMvp 全零不读 → 既有模式/基线逐字节不变（同 bloom/godrays 旗标先例）。
    bool  mirrorEnable   = false;
    float mirrorMvp[16]  = {};   // 列主序 viewProj（后向相机）；仅 mirrorEnable 时消费
    // M-GAME2（固定机位画中画）：pipEnable 开 = Scene 以 pipMvp（固定机位相机
    // viewProj，game 侧算好）把 sceneBatches_ 再画一遍到独立半分辨率 RT（与
    // mirror 平行的第二槽位，资源/管线各建一套，shader 复用 rt.psmirror），
    // present 阶段 quad blit 到屏幕右上角（避开 mirror 右下）。每 4 帧重画一次
    // RT（固定机位远景 + 确定性截图契约下视觉无损，省 3/4 第二遍场景开销）。
    // 缺省关 = 整块不执行、pipMvp 全零不读 → 既有模式/基线逐字节不变。
    bool  pipEnable      = false;
    float pipMvp[16]     = {};   // 列主序 viewProj（固定机位相机）；仅 pipEnable 时消费
    // M-RD-RENDER（并链）：sceneMode + --nanite-city 混合渲染时，nanite 静态城
    // （roadnet 空间）与 ECS 动态实体（已减 cityCenter 的渲染空间）相差一个
    // 平移。naniteOffset = -cityCenter：Scene::draw 混合段对 nanite 城先平移
    // （M_pull = M_ecs * T(naniteOffset)）再走 visbuf/pulling 链，eye 同步还原
    // 到 roadnet 空间喂雾/高光。缺省全零 = 零平移 = 既有 viewer pulling 路径
    // 逐字节不变（混合段只在 sceneMode_ 分支内被调用）。
    float naniteOffset[3] = {};
    // M-RD-RENDER：eye/雾/高光用的坐标还原与 mesh 平移不是同一个量——mesh
    // 平移 = (recentre 原点 − cityCenter)（mesh-local → ECS），eye 还原 =
    // +cityCenter（ECS → roadnet，纯 ECS↔roadnet 刚体关系，与 mesh 原点无关）。
    // 混用会把雾的 L 多算 recentre 原点到 CBD 的 12km（实测整帧被雾吞）。
    float naniteEyeShift[3] = {};
    float options[4]  = {};
    bool  cullBack    = true;   // false = 关背面剔除，能看到内壁
    // M0.8 调试着色 / 线框：缺省值 = M0.7 行为（textured + solid），历史基线不受影响。
    int   shading     = 0;      // 0 textured / 1 normal / 2 uv / 3 tri-id（传进 g_options.x）
    bool  wireframe   = false;  // 光栅化 fill mode = wireframe（深度测试照常）
    // ---- M5.1：dag 模式遍历参数（其它模式不读，缺省值无副作用）----
    // 屏幕误差公式（bevy/zeux 口径，core/lod_error.hpp）：screenPx =
    //   worldError / max(dist(eye, center)-radius, near) * projYScale * 0.5 * viewportHeight
    float eye[3]             = {0.f, 0.f, 4.2f};  // 相机世界位置（轨道相机 eyePosition()）
    float view[16]           = {};                // M6.1：world→view 矩阵（dag/hiz 遍历的
                                                  //  Mara&Morgan 球投影消费；其它模式不读）
    float projYScale         = 2.4142f;           // 1/tan(fovY/2)，fovY=45° 时 2.4142
    float nearPlane          = 0.1f;              // 近断面（与相机投影一致）
    float viewportHeight     = 720.f;             // 投影用的视口高度（px）
    float cutThresholdPx     = 1.0f;              // 组原子 cut 阈值（px，>0）

    // M-A5：蒙皮动画时间（秒，循环采样由 Scene 侧 wrapTime）。仅 skin 模式消费；
    // 其他模式忽略（确定性截图用 --anim-time 固定，实时模式由 viewer 累加 dt）。
    float animTime    = 0.0f;

    // toon 穿插项：描边壳宽度（世界空间，背面外扩）。仅 Scene::draw 直画路径
    // 消费（init/initSkin/initCluster 传统光栅），>0 时写进 b0 g_options.w 供
    // vsOutline 读；0 = 描边关 = 整段不执行，g_options.w 原样带过（--vsm-rayref
    // 的 fp.options[3] 不受影响），既有用例 bytes 保形。
    float outlineWidth = 0.0f;
    // toon 穿插项「全做」扩充（2026-11-22）：outlineScreen = 描边等屏宽模式
    // （Scene::draw 对 options.w 写负值做符号位编码，shader abs 取宽）；缺省
    // false = 等世界宽（tag `toon` 原语义，基线保形）。toonSoft = 色阶软过渡
    // 半宽 e ∈ [0,0.5)，经 b1 LightConstants.toonParams.x 下发；缺省 0 = 硬
    // 三元阶梯（逐字节保形，shader 走原分支不用 smoothstep(同值) 防除零）。
    bool  outlineScreen = false;
    float toonSoft      = 0.0f;

    // M-ASG0（ASG 轨一期，2026-11-22 拍板）：toon 三小项 + 阴影硬件 PCF。
    // 全部旗标门控：缺省值 = tag toon 旧行为（ramp 关 / tint 恒等 / 描边近黑 /
    // 手工 3×3 PCF）→ 既有用例 bytes 保形。设计见 docs/s0/ASG-PLAN.md。
    bool  toonRamp         = false;                 // --toon-ramp 文件加载成功后 true（b1 g_toonP2.y）
    float toonTint[3]      = {1.0f, 1.0f, 1.0f};    // --toon-tint 暗部偏色 RGB（b1 g_toonP.yzw；白 = 恒等）
    float toonTintStrength = 0.0f;                  // --toon-tint 第 4 段强度 0..1（b1 g_toonP2.x；0 = 恒等）
    float outlineColor[3]  = {0.05f, 0.05f, 0.05f}; // --outline-color 描边色（缺省 = tag toon 写死值）
    bool  shadowHw         = false;                 // --shadow-hw：DX12 硬件比较 PCF（Vulkan 树自动回落手工 3×3）

    // M6.0：Hi-Z 金字塔可视化查看的 mip 层号（hiz 模式消费；0 = mip0 原始深度，
    // 其他模式不读，缺省无副作用）。层级可视化由 GPU 覆盖层绘制，HUD 滑条选层。
    int   hizViewMip  = 0;

    // M6.2：Hi-Z 遮蔽剔除总开关（hiz 模式消费；false = 只做视锥/误差遍历，退化
    // 可验证——S6-PLAN 底线「可整体开关的独立层」，UE r.Nanite.Culling.HZB 同定位）。
    bool  hizEnable   = true;

    // M8.1：TLAS 实例每帧 spin（--tlas-spin）与 RayQuery 探针开关（--tlas-probe）。
    // spin 只改 TLAS 实例 transform，不碰光栅化路径（画面基线不受影响）；
    // probe = 每帧 1 线程 RayQuery 固定射线，hit t 读回日志（transform 下帧生效
    // 的机器可读证据）。缺省全关 → 既有路径零扰动。
    bool  tlasSpin    = false;
    bool  tlasProbe   = false;

    // M15.0（S15）：VSM 虚拟阴影贴图开关（--vsm）。仅 --mode shadow 的 drawShadow
    // 消费：开 = 深度 pass（页池/页表）+ csDirect 阴影因子走 VSM 采样；关 = 射线
    // 路径逐字节不变（s9-shadow 基线零扰动）。其他模式不读，缺省无副作用。
    bool  vsm         = false;

    // M8.2：rt 模式消费——viewProj 矩阵（列主序，camera.viewProjection() 原样
    // 传入；renderer 侧 inverseMat4 求逆做射线生成）与调试可视化档
    // （0 = 命中距离灰度 / 1 = instanceId+triangleId 伪彩）。其它模式不读，
    // 缺省零副作用（全零矩阵仅 rt 模式使用）。
    float viewProj[16] = {};
    int   rtDebugMode  = 0;

    // M9.0：--mode shadow 的空像素必须写与 framebuffer 一致的清屏色（present
    // 全屏覆盖会盖掉 clear，psMatResolve 的 discard 语义由 UAV 自己补）。
    // Renderer::renderFrame 每帧从 ClearColor 填入；其它模式不读，缺省 =
    // viewer kColors[0]，历史基线零扰动。
    float clearColor[4] = {0.05f, 0.08f, 0.15f, 1.0f};

    // M9.2：--mode reference 的总累积帧数（viewer 传 o.frames；drawReference 读它算
    // 进度分母；其它模式不读，缺省 0 = 无进度上报）。
    std::uint32_t refFrames = 0;

    // M10.3（Q14-1）：reference 链分支开关——true = direct.csrefgi 渐进累积
    // GI 参考图（直光真值 + 单弹射蒙特卡洛）；false = M9.2 直光参考，保形。
    bool referenceGI = false;

    // M-PTR0：路径追踪参考实现开关（--pathtrace <spp>；true = direct.csrefpt
    // 渐进累积，多弹射 + 俄罗斯轮盘）。优先级高于 referenceGI；仅影响离线
    // 参考模式，实时链零改动（验收标尺，非实时 GI 变更）。
    bool pathTrace = false;

    // M-P3：物理调试线框叠加层（默认关闭 → S7.0 渲染基线字节不变）。
    // debugLineData 指向调用方（viewer）打包好的线顶点流；每顶点 6 个 float：
    //   px, py, pz, r, g, b（位置 + 顶点色）。debugLineVertexCount 为顶点数，
    // LINE_LIST 语义下每 2 个顶点为一段线。仅当 debugLines==true 且数据非空才绘制。
    // 渲染器只读这块内存、不拥有它；调用方负责其生命周期（每帧重填）。
    bool         debugLines           = false;
    const float* debugLineData        = nullptr;
    std::uint32_t debugLineVertexCount = 0;

    // M7.0：vis buffer 可视化的解码档（仅 visbuf 模式消费，其它模式恒 0 不读）：
    //   0 = clusterId → 颜色，1 = 全局三角 id (clusterId<<8|triId) → 颜色。
    // 走 FrameParams 而不是 SceneConstants：g_options 的槽位已被 cull 遍历占用。
    int   visVizMode  = 0;

    // M-PT0：粒子叠加层总开关（viewer --particles 传入；缺省 false = 既有模式
    // 基线一像素不动）。开启时 renderer 每帧固定步长（1/60s）步进 CPU 模拟并
    // instanced billboard 绘制（主场景后、HUD 前，alpha blend 深度测试开写入关）。
    bool  particles   = false;

    // ---- M10.0：--mode probe-place 探针布点参数（其它模式不读，缺省 = 默认值）。
    // HUD 双向通道同 shading（viewer 持 local，滑条写回后回填）。baseRes 变化会
    // 触发 atlas 纹理按参数 hash 重建（ensureProbeTargets 闸内）。
    int   probeBaseRes      = 16;     // 0 级 cascade 分辨率（4..32；1~3 级逐级减半）
    float probeNormalOffset = 0.10f;  // 法线偏移系数（× 探针世界间距，UE NormalBias 口径）
    float probeDotSize      = 3.0f;   // viz 点半径（px）
    bool  probeVizIrradiance = false; // M10.1：--mode probe-viz（点色 = 八面体辐照度
                                      // 采样；false = probe-place 级别色点，保形）
    bool  probeGather       = false; // M10.2：final gather 态（Q13-3：dotMode=2，
                                      // 全屏 gather 合成 + ambient 替换，无点叠加；
                                      // 与 probeVizIrradiance 互斥，gather 优先）
    // ---- M10.3：probe 完整链路调参（Q14-3 拍板全调参面）+ --sky-bg（Q14-4）----
    float probeLevels[3]    = {3.0f, 5.0f, 7.0f}; // Q13-1 线性深度分段阈值（sceneDepth
                                      // 欧氏距离；HUD 滑条双向，viewer 持 local 回填）
    bool  probeSkyBg        = false;  // --sky-bg：背景从 clearColor 换解析天穹
                                      //（skyGradient 与探针 miss 同函数；默认关保形）
    bool  sceneSkyBg        = false;  // M-NL2-C：--sky-bg 进 scene 链（sceneMode_
                                      // clear 后插全屏解析天穹 pass，sky_bg.slang；
                                      // 默认关 = 既有基线一像素不动）
    bool  cityGi            = false;  // M-CITY-LIT：--gi 城市链探针 GI（sceneMode_
                                      // 分支 place→trace→gather→compose 四连，
                                      // 复用 probe 模式全套资源；缺省关 = 基线零动）

    // ---- S11 M11.0：--mode cache-viz 世界缓存占用伪彩（probe 链之上叠加
    //  fill/decay/viz 三个 compute；其它模式不读，缺省 false 零扰动）。
    bool  cacheViz          = false;
    bool  cacheVizRadiance  = false;   // M11.1：viz 亮度 = 出射辐照度（0=life 模式）
    // ---- S11 M11.2：探针命中查缓存（Q11-2a=A，默认关 = 老 s10-* 卡零漂）----
    bool  probeCacheBounce  = false;   // 命中先查世界缓存，miss 才退回直光近似
    float probeLightScale   = 1.0f;    // 0..1，同步缩放 trace/cache 灯强度+ambient
    bool  probeCacheDiag    = false;   // M11.2 调试：命中查缓存结果按 RGB 伪彩（红=命中/绿=占未中/蓝=空）
                                       //（关灯余晖序列用；1.0 = 老路径基线）
    bool  probeAtlasDump     = false;   // M11.2 验收：把 irradAtlas_[0] 直出画面，绕开 gather 做开关开/关自比
    // M14C1 诊断（213.8 归因）：place atlas level0 全精度回读落盘（RGBA32_FLOAT
    // staging，两帧延迟环形同 pollTlasProbe 纪律）。非空 = 每次成功 map 覆写该
    // 文件（头 2×uint32 w/h + w*h*4 float RGBA）。诊断工具，非验收口径。
    std::string probePlaceReadback;

    // ---- M-WAT0（water 轨）：SSR 屏幕空间反射开关（--ssr，缺省关零扰动）----
    // 仅 pulling（matResolve→hdrSceneColor_）分支消费：march + 合成插在
    // cache-viz 之后、tonemap 之前；关 = 全链 bytes 保形（冻结基线口径）。
    bool  ssr               = false;

    // ---- M-ASG2：GTAO 环境遮蔽（--gtao，缺省关零扰动）----
    // 仅 nanite deferred（pulling/matResolve）链消费：matResolve MRT2 写法线 RT
    // + 半分辨率 horizon AO compute 三段，compose 插 ECS forward 叠画之后、
    // presentTonemap 之前。非 pulling 组合显式报错；关 = 全链 bytes 保形。
    bool  gtao              = false;

    // ---- S12 M12.0：GI 分量独立时域累积（Q12-A 方案 A）----
    // 仅 --mode filter 消费；缺省全关 = 非 filter 路径零扰动（T5 保形硬边界：
    // 非 filter 的 csGatherCompose 绑定与执行顺序一字不动）。
    // 三层独立开关：时间 / 空间层已落地（M12.0 / M12.1），拒绝层留 M12.2。
    bool  filterTemporal      = false;  // 是否插入 csFilterTemporal pass
    bool  temporalEnable      = true;   // 时间层独立开关（关 = 单层当前帧 GI）
    float temporalAlpha       = 0.1f;   // 当前帧 GI 权重下限（0.01..1，越小历史越重）
    int   temporalHistoryMax  = 32;     // 历史长度上限（1..256，自适应 α=1/(len+1)）
    bool  filterSpatial       = false;  // 空间层（M12.1 已实现，--spatial 开启）
    bool  filterReject        = false;  // 拒绝层（M12.2 已实现，--filter-reject 开启）
    float rejectThreshold     = 0.01f; // M12.2：拒绝阈值（写入 g_flags.w，0 = 层关）
    bool  filterGiDump        = false;  // S12 验收：把累积后的 gatherLinear_ 直出（绕开 compose）
    // ---- M14C1（S14-C）：--mode probe-adaptive 探针自适应加密（Q-C1A/C2A/C3B
    // 拍板：均匀网格减半 + 每格位至多 1 个自适应探针写 atlas 预留区）。仅该模式
    // 消费；缺省 false = probe/filter/restir 路径零扰动（s10-*/s12-*/s14b-* 保形）。
    bool  probeAdaptive       = false;
    // M14C2（拍板 A）：spawn 池总开关（--probe-adaptive-nospawn 置 true = g_gAdaptive.z
    // 置 0 跳过 spawn 池）。验收仪表：禁 spawn adaptive ≡ probe base 8 逐位一致 =
    // 冻结路径保形门；缺省 false = spawn 池照常（spacing 门降级生效）。
    bool  probeAdaptiveNoSpawn = false;

    // M14C3（PLAN §11 拍板 A）：spawn 探针级天空质量门反向关旗标（
    // --probe-sky-fixup-off 置 true）。缺省 false = fixup 开（M14C2 miss texel
    // 污染修复生效）；nospawn 模式 spawn 池本身关闭，fixup 自动跳过。
    bool  probeSkyFixupOff = false;

    // ---- M-PERF1：per-pass GPU 计时（Q-P5，--pass-timing 开启；默认关 = 渲染
    // 路径零变化，冻结基线 bytes 不动）。Scene 侧单向锁存（开了不关），query 懒建。
    bool  passTiming          = false;
    // ---- M-ASG2：GTAO 参数（结构尾部追加，前置字段偏移零扰动）----
    float gtaoRadius          = 2.0f;  // AO 世界半径（--gtao-radius，米）。缺省
                                       // 2.0m = 地面视角口径；2600m 航拍需
                                       // 30~100m 级（2m 投影仅 0.5px → 采样点
                                       // 与中心重合 → NaN → 规律条纹，实测）。
    // ---- M-MS0：mesh shader 硬件光栅分支（结构尾部追加，前置字段零扰动）----
    // --mesh-raster 开 = visbuf 光栅段走 NVRHI MeshletPipeline（DX12 DispatchMesh
    // / VK VK_EXT_mesh_shader），与软件光栅同帧同 vis buffer 对拍；缺省 false =
    // 软件光栅路径逐字节保形。特性不支持自动回落软件光栅（vis-mesh 一次报错）。
    bool  meshRaster          = false;
};

// M0.5 HUD：viewer -> HUD 的显示数据 + HUD -> viewer 的控件值，双向 POD。
// 公开头只放 POD，viewer / core 不接触 ImGui 或任何图形 API 类型。
// M-D3 (Q-D3-3 A): drive parameter panel. Separate sibling window with a
// DEFAULT-OFF gate: when show==false it draws nothing, so none of the 35
// existing --hud cases (70 baseline PNGs) moves. ASCII-only lines.
struct DriveDebugUi {
    bool show = false;
    enum { kMaxLines = 6, kLineChars = 96 };
    char lines[kMaxLines][kLineChars] = {};
    int  lineCount = 0;
};

// M-TR0 (P8-TRACY-PLAN K1/K5/K2): standalone profiling stats window.
// SAME DEFAULT-OFF discipline as DriveDebugUi / InputDebugUi: show=false draws
// nothing, so all existing --hud baseline PNGs stay byte-identical (no kStage
// bump, no re-shoot). ASCII-only POD lines; viewer fills them from DeviceInfo.
struct ProfilingDebugUi {
    bool show = false;
    enum { kMaxLines = 6, kLineChars = 96 };
    char lines[kMaxLines][kLineChars] = {};
    int  lineCount = 0;
};

// NET M-NET2: net session status window. SAME DEFAULT-OFF discipline: only
// --net-server / --net-client runs set show=true, so no existing baseline moves.
// ASCII-only POD lines (connection state / RTT / snapshot tick delta per plan).
struct NetStatusUi {
    bool show = false;
    enum { kMaxLines = 6, kLineChars = 96 };
    char lines[kMaxLines][kLineChars] = {};
    int  lineCount = 0;
};

// M15.1（S15）：VSM clipmap 页池占用面板。同款 DEFAULT-OFF：仅 --vsm-panel 且
// --vsm 时 show=true（Scene::pollVsmHud 在 show 时填充 ASCII 行），既有基线零触碰。
struct VsmDebugUi {
    bool show = false;
    enum { kMaxLines = 8, kLineChars = 96 };
    char lines[kMaxLines][kLineChars] = {};
    int  lineCount = 0;
};

struct HudFrame {
    // ---- viewer -> HUD（显示数据）----
    float fps          = 0.0f;
    float frameMs      = 0.0f;
    float frameMsHistory[120] = {};   // CPU 帧间隔曲线样本
    int   frameMsCount = 0;
    // ---- M-C1：开发者控制台输入通道（POD；GLFW->ImGuiKey 映射在 console_ui.cpp）----
    struct ConsoleKeyEvent {
        int  key = 0;        // GLFW key code 原值
        bool down = false;   // PRESS/REPEAT = true，RELEASE = false
        bool ctrl = false, shift = false, alt = false;
    };
    ConsoleKeyEvent keyEvents[16] = {};  // 本帧键盘事件（溢出丢弃最旧）
    int  keyEventCount  = 0;
    unsigned int textChars[32] = {};     // 本帧文本字符（codepoint；` 已被 core 过滤）
    int  textCharCount  = 0;
    bool consoleOpen    = false;         // viewer 持有开关（` 边沿切换）
    bool consoleTab     = false;         // viewer 边沿：本帧按了 Tab = 补全请求
    const char* consolePrefill = "";     // 输入行预填（演示/截图用；空->非空边沿灌一次）
    // ---- M0.6：renderer 侧 NVRHI timer query 写回的真实 GPU 耗时 ----
    float gpuMs = 0.0f;              // 最近一次 resolve 的整帧 GPU 耗时（ms），异步有 1~2 帧延迟
    float gpuMsHistory[120] = {};    // GPU 耗时曲线样本（viewer 维护）
    int   gpuMsCount = 0;
    bool  gpuTimingAvailable = false; // timer query 是否可用 / 已拿到过结果
    bool  deterministic = false;      // 截图回归模式：时序样本固定，画面可复现
    float yawDeg = 0.0f, pitchDeg = 0.0f, distance = 0.0f;
    float displayWidth = 0.0f, displayHeight = 0.0f;
    float deltaSeconds = 1.0f / 60.0f;
    float mouseX = 0.0f, mouseY = 0.0f, mouseWheel = 0.0f;
    bool  mouseLeftDown = false;
    const char* backend    = "";
    const char* adapter    = "";
    const char* debugLayer = "";
    const char* mode       = "";
    const char* stage      = "";
    const char* model      = "";    // M0.7：--model 加载的 .glb 文件名
    int   triangleCount    = 0;     // M0.7：模型三角形数
    // ---- M0.8：双向——viewer 传当前值，HUD 控件写回（与 cull/color 同一条通道）----
    int   shading          = 0;     // 0 textured / 1 normal / 2 uv / 3 tri-id
    bool  wireframe        = false;
    // ---- 双向：viewer 传当前值，HUD 写回控件结果 ----
    bool cullBack          = true;
    int  colorIndex        = 0;
    bool resetCamera       = false;   // HUD 按钮置 true，viewer 消费后清零
    // M-C2：hud.show cvar 只藏面板不藏控制台（ImGui 帧保持活着，控制台窗口照画）。
    // 基线保证：viewer 仅在 hudEnabled||consoleOpen 时才传 HudFrame，缺省 true 不波及历史。
    bool panelShow         = true;
    bool wantCaptureMouse  = false;   // HUD 输出：鼠标在面板上，viewer 别拖相机
    bool wantCaptureKeyboard = false; // M-C1 HUD 输出：控制台输入行在打字，viewer 屏蔽游戏热键
    // M2.3：LOD 层切换（仅 lod 模式；lodCount<=1 时 HUD 不画滑条）----
    // 与 cull/color 同一条双向通道：viewer 每帧填当前层，滑条写回后由 viewer
    // 检测变化并调 Renderer::setLodLevel()——HUD 不直接碰渲染资源。
    int   lodLevel         = 0;       // 当前层号（双向）
    int   lodCount         = 0;       // 可用层数（0/1 = 没有可切的分层资产）
    int   lodTriangles     = 0;       // 当前层三角形数（悬停证据：切层确实换了资产）
    float lodMaxError      = 0.0f;    // 当前层 parent error（世界空间，单调不减）
    // ---- M3.2：DAG 组下钻（仅 dag-top 模式；dagGroupCount<=0 时 HUD 不画滑条）----
    // 与 lod 滑条同一条双向通道：viewer 检测变化后调 Renderer::setDagCut()。
    // -1 = 纯顶层（不下钻）；0..N-1 = 下钻该组（挖掉其父簇、换回组内子簇）。
    int   dagGroup         = -1;      // 当前下钻组（双向；-1 = 无）
    int   dagGroupCount    = 0;       // 可下钻组数（子层 dagGroups.size()）
    float dagGroupError    = 0.0f;    // 当前下钻组的组误差（UE:1593 组统一携带）
    // ---- M4.2：cull pass GPU 计时（第二个 timer 实例只包 compute 剔除段）----
    float cullMs = 0.0f;             // 最近一次 resolve 的剔除 pass GPU 耗时（ms），异步有延迟
    float cullMsHistory[120] = {};   // cull 耗时曲线样本（viewer 维护）
    int   cullMsCount = 0;
    bool  cullTimingAvailable = false; // cull 计时是否可用（仅 cull 模式 + HUD 时置位）
    // ---- M4.1：GPU 视锥剔除统计（只读显示，viewer 从 DeviceInfo 填入）----
    int   visibleClusters  = -1;      // GPU 可见簇数（两帧前结果；-1 = 暂无数据）
    int   totalClusters    = 0;       // 总簇数
    // ---- M5.2：GPU 可见三角数（与 visibleClusters 同一延迟窗口；-1 = 暂无数据）----
    int   visibleTriangles = -1;
    // ---- M8.0（S8.0）：BLAS 预建（Lumen 光追地基，init 一次性构建）----
    // blasTriangleCount>0 = 已建（dag/hiz 模式 + v3 lod0 资产）；0 = 未建不显示。
    // blasMs 为 GPU timer resolve 的构建耗时（恒定值）；deterministic 不写真实值，
    // HUD 只显示 tri 数保截图基线稳定。
    int   blasTriangleCount   = 0;
    float blasMs              = 0.0f;
    bool  blasTimingAvailable = false;
    // ---- M8.1（S8.1）：TLAS 每帧全量 rebuild（UE 口径，D-S8-1 拍板）----
    // tlasInstanceCount>0 = TLAS 已建并每帧 rebuild（跟 BLAS 同模式门控）；
    // tlasMs 为最近一帧 rebuild 的 GPU 耗时（每帧刷新）；deterministic 不写真实
    // 值，HUD 只显示实例数保截图基线稳定。
    int   tlasInstanceCount   = 0;
    float tlasMs              = 0.0f;
    bool  tlasTimingAvailable = false;
    // ---- M13.0（S13）：per-cluster BLAS 预建证据（--cluster-blas 才非零，其它
    // 模式一像素不动）。inputMB = build-input slab 实际字节（几何决定量，确定值）；
    // estMB = AS 上界估算（NVRHI 不暴露真实尺寸，量级参考）；ms 与 BLAS 行同口径
    // deterministic 不写真实值。
    int   clusterBlasCount    = 0;
    int   clusterBlasTriangles = 0;
    double clusterBlasInputMB = 0.0;
    double clusterBlasEstMB   = 0.0;
    float clusterBlasMs       = 0.0f;
    bool  clusterBlasTimingAvailable = false;
    // ---- M-PT0：粒子证据行（仅 particles 模式显示，其它模式一像素不动）。
    bool  particlesEnabled    = false;
    int   particleAlive       = 0;

    // ---- M10.0：探针 cascade 参数面板（仅 probe-place 模式且 HUD 开时画；
    // 双向通道同 hizEnable：viewer 传当前值，滑条写回，viewer 回填 FrameParams）。
    bool  probePanelShow      = false;
    int   probeBaseRes        = 16;     // 双向（4..32）
    float probeNormalOffset   = 0.10f;  // 双向（× 探针世界间距）
    float probeDotSize        = 3.0f;   // 双向（px）
    bool  probeGatherMode     = false;  // M10.2：viz 三态切换（Q13-3：false=点色
                                        // 级别/辐照度采样，true=final gather 全屏
                                        // 合成；双向 checkbox，gather 优先）
    // ---- M10.3：probe 调参（Q14-3 全调参面）+ --sky-bg（Q14-4；双向 checkbox）。
    float probeLevels[3]      = {3.0f, 5.0f, 7.0f}; // cascade 阈值滑条 ×3（双向）
    bool  probeSkyBg          = false;  // 天穹背景切换（双向 checkbox）

    // ---- S12 M12.0：filter 时域面板（默认 false = 既有 --hud 基线零布局变化）。
    // 只在 --mode filter 时 show=true，其余模式一行都不画。
    bool  filterPanelShow     = false;
    bool  temporalEnable      = true;
    float temporalAlpha       = 0.1f;
    int   temporalHistoryMax  = 32;
    // ---- S12 M12.2：三层独立开关 + 拒绝阈值，参数面板定型（默认全关 = 既有卡零漂）。
    bool  filterSpatial       = false;
    bool  filterReject        = false;
    float rejectThreshold     = 0.01f;

    // ---- M-PERF1：per-pass GPU 计时面板（Q-P5；--pass-timing 才 show，默认关 =
    // 既有 --hud 基线零布局变化）。行名固定在 renderer 侧 PassTimers::name(i)
    //（gpu_timer.hpp，15 项），POD 只传数值；槽位序 = PassId 枚举序。
    bool  passTimingShow      = false;
    float passTimingMs[18]    = {};   // M14C3：17→18 槽（kPassAdaptiveSkyFixup）
    bool  passTimingValid[18] = {};   // M14C3：同步扩

    // ---- M5.0（S5.0）：屏幕误差投影数据（世界空间；model 恒为单位阵）----
    float screenErrorPx    = 0.0f;    // viewer 算好的屏幕像素误差（只读显示）
    bool  screenErrorValid = false;   // 球数据可用（dag-top 模式 + .nmesh 有球）
    float cutThresholdPx   = 1.0f;    // cut 阈值 px（双向；M5.1 GPU 遍历消费）
    // ---- M6.0：Hi-Z 金字塔（仅 hiz 模式非零/有效；其它模式不画对应控件）----
    // ---- M6.1：top 语义修正 = 全屏最远表面径向距离（金字塔 max 口径，见
    //      hiz.slang 文件头；字段名 hizTopMin→hizTopFar 同步改名）----
    int   hizMipCount      = 0;       // 金字塔 mip 层数（0 = 非 hiz 模式）
    int   hizViewLevel     = 0;       // 可视化查看的 mip 层（双向，viewer 传 FrameParams）
    float hizTopFar        = -1.0f;   // 最高 mip = 全屏最远表面径向距离（两帧延迟；<0 无数据）
    // ---- M6.2：Hi-Z 开关 + 剔除前/后簇数对照（仅 hiz 模式消费）----
    bool  hizEnable        = true;    // 开关（双向：HUD checkbox 写回，viewer 传 FrameParams）
    int   hizOccluded      = -1;      // 被 Hi-Z 剔除的簇节点数（两帧延迟；-1 无数据）
                                  // 剔除前访问数 = visibleClusters + hizOccluded（整树
                                  // 语义：被遮父簇的子树未访问不计入）
    // ---- T1：材质图编辑器（viewer 创建并持有；null = 不画编辑器窗口，
    // 既有模式基线一像素不动。ImGui/node-editor 符号封在 renderer/src/editor.cpp）----
    class NodeEditor* editor = nullptr;
    // ---- P8 M-N2：NavMesh 调参/五阶段面板（--nav-panel 时 viewer 挂入；
    // null = 不画。POD 状态与画布见 nav_panel.hpp，ImGui 封在 nav_panel.cpp）----
    class NavPanel* navPanel = nullptr;
    NavPanel::State navPanelState;

    // P8 M-SC10：脚本属性面板（additive 独立窗口默认关；null = 不画，基线一像素
    // 不动）。State 是值成员——viewer 帧前整份拷入、帧后整份拷回（M-T5 教训：
    // 只挂指针不拷 State = 面板渲染全零）。
    PropPanel* propPanel = nullptr;
    PropPanel::State propPanelState;
    // ---- P8 M-I2：input-hud 调试面板（--mode input-hud 时 viewer 置 show；
    // false = 零布局，既有基线不动。POD 定义与绘制接口见 input_debug.hpp，
    // ImGui 符号封在 renderer/src/input_debug.cpp）----
    InputDebugUi inputDebug;
    DriveDebugUi driveDebug;
    ProfilingDebugUi profilingDebug;   // M-TR0：默认关的独立性能统计窗口
    NetStatusUi netStatus;             // NET M-NET2：默认关的独立网络状态窗口
    VsmDebugUi vsmDebug;               // M15.1：默认关的 VSM 页池占用窗口（--vsm-panel）
};

// M-UI0：RmlUi demo 输入/开关通道（POD，viewer -> renderer 单向喂）。缺省全零 =
// 非 --rmlui-demo 路径零扰动（backend 不建 context、不碰管线，历史基线一像素不动）。
// 键盘/文本通道与 HudFrame::ConsoleKeyEvent 同形（GLFW 键码原值 + 修饰键），
// viewer 直接复制同一段缓冲喂两路。
struct RmlUiFrame {
    bool  enabled = false;               // viewer --rmlui-demo（仅此为 true 时全链生效）
    float displayWidth = 0.0f, displayHeight = 0.0f;
    float deltaSeconds = 1.0f / 60.0f;
    float mouseX = 0.0f, mouseY = 0.0f, mouseWheel = 0.0f;
    bool  mouseLeftDown = false, mouseRightDown = false;
    struct KeyEvent {
        int  key = 0;                    // GLFW key code 原值
        bool down = false;               // PRESS/REPEAT = true，RELEASE = false
        bool ctrl = false, shift = false, alt = false;
    };
    KeyEvent keyEvents[16] = {};         // 本帧键盘事件（溢出丢弃最旧，同 HudFrame 口径）
    int  keyEventCount  = 0;
    unsigned int textChars[32] = {};     // 本帧文本字符（codepoint）
    int  textCharCount  = 0;
    // M-ABS2 输出字段：backend build() 写入，viewer renderFrame() 后读回，
    // 决定本帧是否把 HWND 的 IME 临时打开（RmlUi 输入框聚焦时 true）。
    bool imeActive = false;
};

// M-SP0：世界空间 2D 精灵帧描述（viewer -> renderer 单向喂，POD + 指针）。
// 缺省 enabled=false = pass 完全不 draw，既有双后端基线一像素不动。
// sprites 指向调用方稳定存储（游戏侧每帧的 SpriteDesc 数组）；renderer 只在
// 本帧 build() 内读取，不持有。displayWidth/Height 为像素，cameraX/Y 与
// pixelsPerUnit 定义正交投影，游戏侧可自由换算。
//
// M-SP1：帧内图集注册/更新。atlases 指向调用方稳定存储；renderer 在本帧
// build 段消费后立即建纹理 + 惰性上传（pending 队列，draw 内帧列表上传），
// 之后每帧只比对 textureId 复用已建资源。textureId 语义与 SpriteDesc 的
// textureId 一致；textureId 0 由内置 4x4 图集兜底（未注册 id 一律落内置图集）。
struct Sprite2DAtlasRequest {
    std::uint32_t textureId = 0;
    const std::uint8_t* rgba = nullptr;  // 直通 RGBA8，sprite pass 内转预乘
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};
struct Sprite2DFrame {
    bool  enabled = false;
    const nl::sprite::SpriteDesc* sprites = nullptr;
    std::uint32_t spriteCount = 0;
    // M-SP1 尾部追加：帧内图集注册/更新（可每帧重推同一 textureId，幂等）。
    const Sprite2DAtlasRequest* atlases = nullptr;
    std::uint32_t atlasCount = 0;
    float displayWidth = 0.0f, displayHeight = 0.0f;
    float cameraX = 0.0f, cameraY = 0.0f;
    float pixelsPerUnit = 32.0f;
};

// M-E1b.0：ECS 场景描述 POD（viewer 从 World 组件收集，renderer 转发 backend）。
// 公开头只放 POD；meshFile 指向调用方稳定存储（viewer 侧字符串数组）。
struct SceneObjectDesc {    float world[16];        // 列主序世界矩阵（TransformComponent::getWorldMatrix()，m[col*4+row]）
    float tint[3];          // ModelComponent::tint
    float roughness = 1.0f; // M-E1b.3：逐实例 PBR 粗糙度（缺省 1=完全粗糙）
    float metallic  = 0.0f; // M-E1b.3：逐实例 PBR 金属度（缺省 0=介电质）
    // P9 V2：场景 JSON 显式写了 roughness/metallic = true（覆盖优先）；否则
    // 实例打包用 batch 级 GLB 因子做缺省（与 [22..27] 的 GLB 权威口径对齐）。
    bool hasPbrOverride = false;
    const char* meshFile;   // assets/ 下的 .glb 文件名（viewer 侧已过白名单校验）
    // G9.4：蒙皮实例——该 batch 建顶点池（instanceCount × vertexCount 动态 VB），
    // 游戏每帧经 updateEcsSkinnedVertices 写蒙皮后顶点（世界坐标），实例矩阵恒
    // identity（vsScene 逐实例 draw 恒读槽 0，引擎保证填 identity）。
    bool skinned = false;
    // G9.5：外观键——batch 分组键从 (meshFile, skinned) 扩为
    // (meshFile, skinned, appearanceKey)。原版每个 HumanoidBase 复制一份
    // GeometryData 再按球员 SetKit / skin0N 换材质（humanoidbase.cpp:116-131、
    // 1057-1080）；本仓用唯一 appearanceKey 让同一份 fullbody.glb 在运行时
    // 生成每球员一份 batch/材质（源资产仍只有一份）。
    // nullptr = 旧行为（按 meshFile 共享 batch）。
    const char* appearanceKey = nullptr;
    // G9.5：per-primitive baseColor 覆盖（路径相对 assetDir，如
    // "../textures/skin02.png"）。nullptr = 用 GLB 内嵌材质。对应上游
    // SetKit / skin0N 的运行时贴图替换；同 batch 内取首实例的路径。
    const char* primAlbedoOverride[8] = {nullptr, nullptr, nullptr, nullptr,
                                         nullptr, nullptr, nullptr, nullptr};
};

// G9.4：蒙皮顶点更新（单 upload 列表聚合写各 batch 顶点池）。
struct EcsSkinnedVertexUpdate {
    std::uint32_t objectIndex = 0;   // loadEcsScene 的 objects 下标
    std::uint32_t primIndex = 0;     // 该对象 meshFile 内 primitive 序号（file×prim 分 batch）
    const float* posNrm = nullptr;   // 6 float/顶点（pos3+nrm3），顶点数 = 该 prim batch 顶点数
};
struct SceneLightDesc {
    float dir[3];           // 归一化后的光照传播方向（世界空间）
    float color[3];
    float intensity;
    // M-E1b.2 尾部追加（POD；viewer 的 `SceneLightDesc l{}` 仍按默认值零初始化）
    int   type        = 0;                    // 0=Directional / 1=Point
    float position[3] = {0.0f, 0.0f, 0.0f}; // 点光世界位置
    float range       = 12.0f;               // 衰减截断半径
    // M-E1b.4：方向灯投阴影（仅 type=0 生效；scene 侧最多取前 kMaxShadowLights 盏）
    bool  shadow      = false;
    // M-ASG1 §2：光照组（0=场景 / 1=角色…；物体经逐实例属性表按组取灯，
    // 缺省 0 = 全场景共用，与旧布局逐字节一致——值不变只挪位置）。
    int   group       = 0;
    // M-LTC0 尾部追加：矩形面光（type=2）专属几何。right/up 为单位轴（forward
    // = right×up 指向被照侧），halfW/halfH 半宽/半高；非矩形光忽略。POD 尾部
    // 追加（M-E1b.2 同款）：既有 `SceneLightDesc l{}` 零初始化不受影响。
    float rectRight[3] = {1.0f, 0.0f, 0.0f};
    float rectUp[3]    = {0.0f, 0.0f, 1.0f};
    float rectHalfW    = 2.0f;
    float rectHalfH    = 2.0f;
};

// 真拆多资产（2026-11-23 用户拍板「不搞中间方案」）：渲染器原生并列注册多条
// 独立烘链（地形 / 水面 / 主城…），不经过任何离线合并。每条链：
//   nmeshFile = assets/meshlets/ 下的 .nmesh（lod stem 的 L0 主文件，
//               仅 ASCII 文件名，白名单校验同单资产路径）；
//   glbFile   = assets/models/ 下的材质源 .glb（与该 nmesh 的 NSUB 段配对，
//               子网格数必须相等，错配显式报错）。
// 约束（visBuffer 既有硬约定，超限显式失败）：
//   - 各链材质槽求和 ≤ kMaxVisMaterials(8)，各链 submesh id 重映射为全局槽；
//   - 全局 cluster 号跨链连续编号，24 位 clusterId 天然唯一。
// 仅 sceneMode+pulling 组合消费（gz-drive nanite 城主路径）；其余模式传 0 忽略。
struct NaniteAssetDesc {
    const char* nmeshFile = nullptr;
    const char* glbFile = nullptr;
};

// 设备能力与当前后端调试层来源，验收时打印出来做机械对照。
struct DeviceInfo {
    std::string adapterName;
    std::string debugLayer;
    bool        debugLayerActive = false;
    bool        rayQuery = false;
    bool        shaderInt64Atomics = false;
    bool        indirectDraw = false;
    // M0.7：--model 加载的模型文件名与三角形数（HUD 截图自证加载了哪个模型）。
    std::string modelName;
    std::uint32_t triangleCount = 0;
    // M2.3：分层资产探测结果（assets/meshlets/<stem>.lodN.nmesh，N 从 0 连续）。
    // 0 = 没有分层文件（cluster / normal 模式恒 0）。
    int   lodLevelCount = 0;
    int   lodLevel = 0;
    float lodMaxError = 0.0f;
    // M3.2：dag-top 状态。dagGroupCount = 可下钻组数（链第二粗层的 dagGroups）。
    int   dagGroupCount = 0;
    int   dagGroup = -1;              // -1 = 纯顶层
    float dagGroupError = 0.0f;
    // M4.1：GPU 视锥剔除统计（两帧前提交的结果，延迟窗口与 GPU timer 同思路）。
    // visibleClusters = -1 表示暂无数据（前两帧 / 非剔除路径 / map 失败）。
    int           visibleClusters = -1;
    std::uint32_t totalClusters = 0;
    // M5.2：GPU 可见三角数（cull / dag compute 原子累加，同帧回读环形高 4 字节）。
    int           visibleTriangles = -1;
    // M5.0（S5.0）：屏幕误差投影的球数据源（世界空间，xyz=center, w=radius）。
    // assetSphere = 当前显示几何的联合包围球；dagGroupSphere = 下钻组记录球
    //（dagGroup>=0 时有效，来自 .nmesh meta 的组 sphere）。纯 normal 模式恒 0。
    float assetSphere[4]     = {0.0f, 0.0f, 0.0f, 0.0f};
    float dagGroupSphere[4]  = {0.0f, 0.0f, 0.0f, 0.0f};

    // M-A5.4：skin 模式 t=0 蒙皮输出半径（最大顶点到中心距离；非 skin 模式 0）。
    // viewer 据此对未显式 --dist 的 skin 模式做资产尺度自适应取景。
    float skinRadius = 0.0f;

    // M6.0：Hi-Z 金字塔状态（仅 hiz 模式非零；DeviceInfo 由 backend 每帧 poll 更新）。
    // M6.1：top 语义 = 全屏最远表面径向距离（金字塔 max 口径）。
    int   hizMipCount = 0;       // 金字塔 mip 层数（0 = 非 hiz 模式）
    float hizTopFar   = -1.0f;   // 最高 mip 全屏最远表面径向距离（两帧延迟；<0 = 暂无数据）
    // M6.2：被 Hi-Z 剔除的簇节点数（两帧延迟；-1 无数据，非 hiz 模式恒 -1）。
    int   hizOccluded = -1;
    // M6.2：最近一次 resolve 的整帧 GPU 时间 ms（真实值，deterministic 模式也
    // 有效——只是不写回 HUD 保基线 MD5；0 = timer 不可用 / 尚无数据）。
    float lastGpuMs = 0.0f;
    // M-E1b.0：ECS 场景实例数（--scene 模式非零；backend 每帧 poll 时从 scene_ 拷）。
    std::uint32_t instanceCount = 0;
    // M-TR0：Scene::draw 主路径本帧提交的图形 draw call 数（含 initCluster 单批
    // 兜底；不含 compute dispatch 与 ImGui UI，口径见 P8-TRACY-PLAN §2.5 K1）。
    std::uint32_t drawCalls = 0;
    // M-PT0：粒子叠加层活粒子数（backend 每帧 poll 时从 scene_ 拷；--particles
    // 关闭时恒 0——viewer 据此给 HUD 喂数与打稳态日志锚点）。
    int particleAlive = 0;
};

class Renderer {
public:
    // nativeWindow：Windows 下是 HWND（core::Window::nativeHandle()）。
    // modelFile：normal 模式下是 assets/models/ 下的 .glb 文件名（--model 传入；
    // 缺省 Suzanne.glb，历史基线不变）；cluster 模式（clusterMode=true）下是
    // assets/meshlets/ 下的 .nmesh 文件名（M1.3）；cull 模式（cullMode=true，M4.0
    // GPU vertex pulling）下同样是 .nmesh 文件名。renderer 侧做白名单校验。
    // 总是返回对象；创建失败时 valid()==false，原因在 lastError()。
    static std::unique_ptr<Renderer> create(void* nativeWindow, Extent extent,
                                            bool enableDebugLayer,
                                            const char* modelFile = "Suzanne.glb",
                                            bool clusterMode = false,
                                            bool cullMode = false,
                                            bool frustumCull = true,
                                            bool dagMode = false,
                                            bool skinMode = false,
                                            bool hizMode = false,
                                            bool sceneMode = false,
                                            // M7.0：visbuf 模式吃 .nmesh，走独立
                                            // 的 u64 vis buffer 三段式 pass。
                                            bool visbufMode = false,
                                            // M7.1：在 visbuf 之上叠加材质反解
                                            // pass（pulling），复用 vis 资源 + PBR 贴图。
                                            bool pullingMode = false,
                                            // M8.2：Ray Query 调试射线闭环
                                            //（--mode rt；走 initDag 资产路径拿
                                            // BLAS/TLAS，渲染只做 compute 射线 + 呈现）。
                                            bool rtMode = false,
                                            // M9.0：--mode shadow（compute 直光对照；
                                            // 走 initVisbuf(pulling) 资产链 + 共用 rtTarget_）。
                                            bool shadowMode = false,
                                            // M9.2：--mode reference（离线参考模式；
                                            // 走 initVisbuf(pulling) 资产链 + 共用 rtTarget_）。
                                            bool referenceMode = false,
                                            // M10.0：--mode probe-place（屏幕探针 cascade
                                            // 布点；走 initVisbuf(pulling) 资产链 +
                                            // velocity prepass + 布点 compute + 点可视化）。
                                            bool probeMode = false,
                                            // M13.0：--cluster-blas（per-cluster BLAS
                                            // 预建；S13-PLAN M13.0，缺省关 = 既有
                                            // 模式零扰动）。
                                            bool clusterBlas = false,
                                            // M-WAT1（water 轨，拍板 A）：--water
                                            // 仅 pulling 链生效（initVisbuf 追加
                                            // 水面伪 cluster + 四管线条件加绑
                                            // WaterConstants）；缺省 false 零扰动。
                                            bool waterEnable = false,
                                            // M14B1（S14-B）：--mode restir（ReSTIR GI
                                            // 两 pass；走 initProbe 资产链 + reservoir
                                            // 时空重用，替换 place/trace/gather）。
                                            bool restirMode = false,
                                            // M14C1（S14-C）：--mode probe-adaptive
                                            //（探针自适应加密；走 initProbe 资产链，
                                            // Mark/Spawn 两 pass + atlas 预留区）。
                                            bool probeAdaptiveMode = false,
                                            // M-UI0：--rmlui-demo（RmlUi UI 层；
                                            // 缺省 false = 不建 context 不碰管线，
                                            // 既有基线零扰动）。
                                            bool rmluiMode = false,
                                            // M-ASG0：--toon-ramp raw LUT 文件路径
                                            //（空/nullptr = 缺省旧三段 ramp 复刻；
                                            // 非法文件在 init 期报错退出）。
                                            const char* toonRampFile = nullptr,
                                            // 真拆多资产（2026-11-23）：并列注册
                                            // 多条独立烘链（见 NaniteAssetDesc）。
                                            // 非空时 sceneMode+pulling 链按列表
                                            // 加载，modelFile 参数被忽略（调用方
                                            // 仍须传第一链 nmesh 名过白名单）。
                                            const NaniteAssetDesc* naniteAssets = nullptr,
                                            std::uint32_t naniteAssetCount = 0);
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;
    Renderer(Renderer&&) noexcept;
    Renderer& operator=(Renderer&&) noexcept;

    bool valid() const;
    const std::string& lastError() const;
    const DeviceInfo& info() const;
    Extent extent() const;

    void resize(Extent extent);

    // 画一帧：清屏 + 模型绘制（MVP / 剔除开关来自 FrameParams）+（可选）ImGui HUD 叠加
    // + 可选同帧回读写 PNG + present。hud 为空时完全不碰 ImGui，历史版本的截图基线保持不变。
    // screenshotPath 非空时用 NVRHI staging texture 真回读 GPU 像素，不是 CPU 画个假图。
    // M-SP0：sprite2d 为新增尾参且带默认值 —— 所有既有 viewer 调用点零改动，
    // 缺省 nullptr = 2D pass 不参与本帧（历史基线不动）。
    bool renderFrame(ClearColor color, const FrameParams& frame,
                     const char* screenshotPath = nullptr, HudFrame* hud = nullptr,
                     RmlUiFrame* rml = nullptr, Sprite2DFrame* sprite2d = nullptr);

    // 把当前后端调试层里积累的消息转成日志并返回新增的设备错误数（验收要求为 0）。
    int drainMessages();

    // ---- M-EFF1：资产热重载（--hot-reload，默认关 = 零监听零扰动）----
    // 结构对齐 slangpy Hot Reload System 双件套分工：Watcher（core/hotwatch，
    // mtime 轮询+去抖，本类持有）+ HotReload 协调器（Scene 侧，重载动作随
    // 里程碑后续步接入）。失败保旧是铁律（w-slang 同款）：重载失败保留旧资源。
    // enableHotReload：注册 shader 字节码（shaderDir 下全部 kArtifacts 产物）与
    // scenePath（空 = 只监听 shader）。重复调用幂等。返回 false = 无可监听路径。
    bool enableHotReload(const char* scenePath);
    // Scene json 变化回调（viewer 侧重载 World 用；cb==nullptr 清除）。
    void setHotReloadSceneChanged(void (*cb)(void* user), void* user);
    // M-EFF1.2：追加纹理监听（enableHotReload 之后调用；watcher 未启用时空操作）。
    void addHotWatchTexture(const char* path);
    // M-EFF1.3：取走场景 json 重载请求（Scene 事件帧边界一次消费）。
    bool consumeHotSceneReload();
    // 每帧调用（viewer 主循环）。nowMs = 单调毫秒时钟（steady_clock）。
    // 未启用时为空操作。
    void hotReloadTick(double nowMs);

    // M2.3：切到第 level 层（0 = 最细原始层）。只对 lod 场景有效：
    // 读 assets/meshlets/<stem>.lod<level>.nmesh，重建 VB/IB 后一次性上传，
    // pipeline / binding set 不动。越界或文件缺失返回 false（lastError() 带可用层数），
    // 失败时保持原层不变（不会把画面留在半加载状态）。
    // 分层文件由 `nanite-tools lod <base>.nmesh -o <dir>/<stem>` 产出。
    bool setLodLevel(int level);
    int  lodLevel() const;      // 当前层；无分层资产时 0
    int  lodLevelCount() const; // 探测到的层数；0 = 无分层资产

    // M3.2：dag-top 组原子下钻（S5 运行时 cut 的离线预演）。group = 链第二粗层的
    // 组号：把顶层（最粗层）中该组生成的父簇挖掉、换回组内子簇，渲染混合集合。
    // group < 0 = 回到纯顶层。组号越界 / 无血缘返回 false 且保持原画面。
    // 父子衔接必须无洞无重叠——机制保证是 M2.2 的组间边界锁点（粗细两版
    // 边界顶点逐位一致）；验收 = dag-top 模式截图肉眼核对。
    bool setDagCut(int group);
    int  dagGroupCount() const; // 可下钻组数；0 = 无 DAG 血缘或层数不足

    // M-E1b.0：ECS 场景加载（--scene 模式；sceneMode=true 的 Renderer 专用）。
    // objects/lights 由 viewer 从 World 组件收集（O(N)），本方法转发 backend 的
    // scene_.initScene：建实例缓冲/灯缓冲/逐 mesh 批次/绑定集，成功后 info() 回拷
    // （modelName=sceneName、triangleCount、instanceCount、assetSphere——照
    // setLodLevel 的回拷写法）。失败返回 false（lastError() 带原因），场景保持空。
    bool loadEcsScene(const SceneObjectDesc* objects, std::uint32_t objectCount,
                      const SceneLightDesc* lights, std::uint32_t lightCount,
                      float ambient, const char* sceneName);

    // M-E1b.5 渲染用例：每帧刷新实例数据（世界矩阵/tint/材质），灯与拓扑不动。
    // objectCount 必须与 loadEcsScene 一致（batch 槽号一一对应）。viewer 在每帧
    // renderFrame 之前调用：World tick（serial/parallel）→ 收集矩阵 → 这里上传。
    bool updateEcsObjects(const SceneObjectDesc* objects, std::uint32_t objectCount);

    // G9.4：蒙皮实例顶点刷新（CPU 蒙皮在调用方，nl::anim::skinning SDK 数学）。
    // 单 upload 列表聚合写入各 skinned batch 顶点池；objectIndex 必须是
    // loadEcsScene 时 skinned=true 的对象。与 updateObjects 同帧序约定
    // （renderFrame 之前调用）。
    bool updateEcsSkinnedVertices(const EcsSkinnedVertexUpdate* updates,
                                  std::uint32_t count);

    // M-E7（Q-E7-1 用户拍板 A）：灯缓冲按需更新（light.* cvar 反射层 → 预览
    // 光照面板实时生效）。与 updateEcsObjects 严格同构的数据缓冲更新：单 upload
    // 命令列表 writeBuffer，不建/不改任何管线、BindingSet、Buffer；lightCount
    // 必须与 loadEcsScene 一致。阴影灯方向变化不重算 shadowViewProj_（阴影调参
    // 不在本接口范围）；灯缓冲 permanent 位扩为 ShaderResource|CopyDest（见
    // initScene 注释），写路径免 barrier。viewer 在 renderFrame 之前调用。
    bool updateEcsLights(const SceneLightDesc* lights, std::uint32_t lightCount,
                         float ambient);

    // M-ASG1 §1：ECS 逐实例属性表上传（uint/实例：bits[7:0]=shadingMode 覆盖
    // 0=跟随全局，bits[15:8]=光照组 0=场景/1=角色）。attrs.size() ≤ 场景实例数
    //（短表尾部补 0）。仅 sceneMode（--scene 链）可用。
    bool setEcsObjectAttrs(const std::vector<std::uint32_t>& attrs);
    // M-ASG1 §1：glTF 逐 prim 着色模式覆盖（下标 = prim 批次序，0 = 跟随全局）。
    // 模型路径（--model）加载后调用。
    void setPrimShadingModes(const std::vector<std::uint32_t>& modes);

    // M-PT1：.nfx v1 加载端（viewer --nfx <path>）。转发 backend 的
    // scene_.loadParticlesNfx：解析 NFX1 JSON → 折进粒子模拟参数面。运行时
    // 零 Effekseer 依赖。失败返回 false（lastError() 带原因），legacy 喷泉不受影响。
    bool loadParticlesNfx(const char* path);

    // M-TOOL1：编辑器粒子调参 RPC 三件套（转发 backend 的 scene_.particles*）。
    // get 返回状态+doc 一体 JSON（{active,name,alive,nfx}），恒成功；set/save
    // 失败返回 false（lastError() 带原因），当前模拟参数不受影响（从严校验）。
    bool particlesSetParamsJson(const char* jsonText);
    bool particlesGetStateJson(std::string& outJson) const;
    bool particlesSaveNfx(const char* path);

    // M10.3：--compare <png> 参考图加载（Q14-2 拍板：画面左半 live 右半参考图同屏）。
    // stb_image 解码 → NVRHI RGBA8 纹理；加载成功后每帧 renderFrame 在右半屏
    // 贴参考图（present 层 quad，HUD 之下）。失败返回 false（lastError() 带原因），
    // 画面保持全 live 不受影响。
    bool loadCompareImage(const char* path);

    // M-RG1：--ktx2 <file> 参考图加载（GPU 原生 BC7 上传，运行时零解码）。
    // KTX2 只认 vkFormat 145/146 BC7、无超压缩的 2D 纹理；失败返回 false
    // （lastError() 带原因），画面保持全 live。与 --compare 共用右半屏通道。
    bool loadKtx2Image(const char* path);

    // M-UI0：UiSink 落点转发（viewer 实现 nl::script::UiSink 时调这五个方法转发到
    // RmlUiBackend；backend 未启用时恒失败码，Bindings 侧返回 rc）。handle 由
    // loadDocument 发放（>0），脚本侧不透明。elementGetText 的 outText 指向
    // backend 静态缓冲（「下次同线程调用前有效」账本，C# 侧立即拷贝）。
    int  rmlLoadDocument(const char* path);
    bool rmlCloseDocument(int handle);
    bool rmlShowDocument(int handle, bool show);
    bool rmlLoadFontFace(const char* path);   // G7：额外字体（Rml::LoadFontFace 透传，assets/ 双层解析）
    bool rmlElementSetText(int handle, const char* elId, const char* text);
    bool rmlElementGetText(int handle, const char* elId, const char** outText);

    // M-SP1-d：sprite atlas 纹理共享进 RmlUi（<sprite> 自定义 element 通道）。
    // key = kRmlSpriteTexKeyBase + textureId（0 保留 = RmlUi 白像素兜底约定）。
    // 幂等：同 key 同指针跳过；指针变化重造 binding set。返回 false = 未初始化。
    bool rmlRegisterExternalTexture(std::uintptr_t key, nvrhi::ITexture* tex);

    // M-SP1-d：取 Sprite2DPass 的 atlas 纹理（未注册 id 落内置 4x4 图集）。
    // 纹理内容为预乘 alpha——与 RmlUi 管线同语义，共享零转换。
    nvrhi::ITexture* spriteAtlasTexture(std::uint32_t textureId);

private:
    Renderer();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nl::renderer
