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

namespace {
// M-WEA3（Q-W3-2=B1）：帧间天气差 reject 的上帧快照（主循环单线程写读）。
static bool  wPrevValid_ = false;
static float wPrevZenith_[3]  = {0.f, 0.f, 0.f};
static float wPrevHorizon_[3] = {0.f, 0.f, 0.f};
static float wPrevSunInt_ = 0.f;
static float wPrevFogD_   = 0.f;
static float wPrevWet_    = 0.f;

int g_passed = 0;
int g_failed = 0;

void check(bool ok, const char* name) {
    std::cout << (ok ? "  [PASS] " : "  [FAIL] ") << name << '\n';
    if (ok) ++g_passed; else ++g_failed;
}

// NET M-NET2：进程级 ENet 生命周期（netInit/netShutdown 一比一，runNormal 作用域
// RAII——多 return 路径不漏配对；非 net 模式 active=false 零开销）。
struct NetGuard {
    bool active = false;
    ~NetGuard() { if (active) nl::net::netShutdown(); }
};

const nl::renderer::ClearColor kColors[] = {
    {0.05f, 0.08f, 0.15f, 1.0f},  // 深蓝
    {0.95f, 0.35f, 0.10f, 1.0f},  // 橙
    {0.10f, 0.65f, 0.35f, 1.0f},  // 绿
    {0.45f, 0.20f, 0.80f, 1.0f},  // 紫
};
constexpr int kColorCount = static_cast<int>(sizeof(kColors) / sizeof(kColors[0]));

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


// M0.8：调试着色模式（与 model.slang 的 g_options.x / HUD combo 一致）
// M1.3：4 = cluster（只有 cluster 场景提供了 CLUSTERCOLOR 属性；normal 场景选它会
// 读到未绑定属性的未定义值，所以 N 键循环与 HUD 回写时在 normal 模式下钳到 0..3）
// pbr-direct：5 = pbr（只有 psMain 引用 pbr 分支；cluster/cull/dag 场景的管线
// SPIR-V 不含 t1/b1，选了也只落到 mode-0 兜底，N 键在 cluster 场景钳到 0..4）
// toon 穿插项：6 = toon（与 pbr 同款 b1 作用域，只进 psMain；--shading toon，
// 描边宽度走独立的 --outline <宽度>，与着色模式正交）
constexpr int kShadingCount = 11;
const char* shadingName(int s) {
    static const char* kNames[kShadingCount] =
        { "textured", "normal", "uv", "tri-id", "cluster", "pbr", "toon",
          "diag1", "diag2", "diag3",
          "diag4" };   // 7 = d1；8/9 = d2/d3（2026-11-30 停用，输出黑）；10 = diag4（GGX atlas lod 扫描）
    return (s >= 0 && s < kShadingCount) ? kNames[s] : "?";
}

// --screenshot 回归模式下 HUD 的时序样本固定：实时 FPS 每次都不同，写进 PNG
// 就会让基线 MD5 永远对不上。交互窗口里显示的是真实采样。
constexpr int kFixedSampleCount = 8;
const float kFixedSamples[kFixedSampleCount] = {
    16.6f, 16.8f, 16.5f, 16.9f, 16.7f, 16.6f, 17.1f, 16.4f
};

// M0.6：GPU 耗时的固定样本，与 CPU 样本独立——截图回归模式下真实 GPU 计时
// 每次运行都不同，写进 PNG 会毁掉基线 MD5，故固定并在面板标 fixed samples。
const float kFixedGpuSamples[kFixedSampleCount] = {
    0.62f, 0.64f, 0.61f, 0.66f, 0.63f, 0.62f, 0.68f, 0.60f
};

// M4.2：cull pass GPU 耗时的固定样本（同上理由；Suzanne 量级剔除段远小于整帧）。
const float kFixedCullSamples[kFixedSampleCount] = {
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
    // M-RT0：后视镜（--mirror，缺省关 → 整条 mirror pass 不建、基线逐字节不变）。
    bool mirrorEnable = false;     // --mirror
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

// ---- M-TR2：RenderDoc 进程内抓帧（单头 + 零链接，默认关） ----
// renderdoc.dll 在「用 RenderDoc 启动 viewer」时自行注入；这里只被动拾取它的 in-app
// API，不主动链接任何图形 SDK。未注入时 GetModuleHandle 返回空、LoadLibrary 也失败
// → 全程 no-op，行为零差异（与 Tracy 开关正交）。
static RENDERDOC_API_1_6_0* g_rdocApi = nullptr;

static void initRenderDocCapture() {
    HMODULE h = GetModuleHandleA("renderdoc.dll");
    if (!h) h = LoadLibraryW(L"renderdoc.dll");   // 用户把 dll 放 exe 旁的次选路径
    if (!h) return;
    auto getApi = reinterpret_cast<pRENDERDOC_GetAPI>(
        GetProcAddress(h, "RENDERDOC_GetAPI"));
    if (!getApi) return;
    getApi(eRENDERDOC_API_Version_1_6_0, reinterpret_cast<void**>(&g_rdocApi));
}

// 在帧循环里每帧调用一次；到达指定帧时 TriggerCapture（抓该帧 present 后的状态）。
static void maybeTriggerRenderDocCapture(std::uint64_t frameOneBased, int wantFrame) {
    static bool fired = false;
    if (!g_rdocApi || fired || wantFrame <= 0) return;
    if (frameOneBased == static_cast<std::uint64_t>(wantFrame)) {
        g_rdocApi->TriggerCapture();
        fired = true;
        nl::core::log::infoCh("viewer", "RenderDoc capture triggered at frame ", frameOneBased);
    }
}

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

// 无窗口、无 GPU 的机械验收用例：CI 里 ctest 直接跑
// M-FT0 前向声明（定义在 applySunOverride 之后的文件中段；runSelfTest 先用）。
void registerRenderCvars();
static void applyRenderCvars(nl::renderer::FrameParams& fp);
int runSelfTest() {
    std::cout << "nl-engine M0.9 selftest\n";

    nl::core::log::resetCounters();

    std::string captured;
    nl::core::log::setSink([&](nl::core::log::Level, const std::string& m) { captured += m; });
    nl::core::log::infoCh("viewer", "hello ", 42);
    nl::core::log::resetSink();
    check(captured == "hello 42", "log formatting + sink");
    check(nl::core::log::errorCount() == 0, "no errors on clean run");

    nl::core::log::setLevel(nl::core::log::Level::Fatal);
    nl::core::log::deviceError("SELFTEST", "synthetic device error");
    nl::core::log::setLevel(nl::core::log::Level::Debug);
    check(nl::core::log::deviceErrorCount() == 1 && nl::core::log::errorCount() == 1,
          "device error counted separately");
    nl::core::log::resetCounters();

    static bool tripped = false;
    nl::core::setAssertHandler([](const char*, int, const char*, const char*) { tripped = true; });
    volatile int one = 1;
    NL_CHECK(one == 2);
    nl::core::setAssertHandler(nullptr);
    check(tripped, "assert failure captured");

    check(nl::core::windowSelfTest(), "window defaults (resizable)");
    check(nl::core::cameraSelfTest(), "orbit camera matrices, zoom clamps, reset");
    check(nl::core::lodErrorSelfTest(), "M5.0 screen-error projection, hand-computed cases");
    check(nl::core::modeSelfTest(), "view mode dispatcher (normal + cluster + lod + dag-top)");
    check(nl::core::ktx2::selfTest(),
          "M-RG1 KTX2: BC7 header + level index + negative cases");
    check(nl::core::hotwatch::Watcher::selfTest(),
          "M-EFF1 hotwatch: register/poll/debounce/remove lifecycle");

    const auto st = nl::renderer::status();
    std::cout << "  backend: " << st.backend << " (configured, no vendor SDK)\n"
              << "  stage:   " << st.stage << '\n';
    check(st.backend != nullptr && std::strlen(st.backend) > 0 && !st.deviceReady,
          "backend selected");
    // 锚点跟随当前 kStage 前缀；每次 kStage bump 同步改这里（M-N0 修存量债：
    // 原硬编码 "S7.2"，M8.0 bump 后从未重跑 selftest，s8-blas 收口漏网）。
    check(std::strstr(st.stage, "S8.3") != nullptr, "S8.3 stage reported");

    nl::renderer::FrameParams fp;
    check(fp.cullBack && sizeof(fp.mvp) == 64 && fp.lightDir[3] > 0.0f,
          "frame params (MVP/cull/light) POD defaults");
    check(fp.shading == 0 && !fp.wireframe,
          "M0.8 debug shading / wireframe POD defaults (= M0.7 behavior)");
    // M-FT0：r.* 开关层——无窗注册 + dirty 语义（未 set 不覆写 / set 后覆写 / 还原即回退）。
    {
        registerRenderCvars();
        nl::core::console::Console& c = nl::core::console::Console::get();
        check(c.findCVar("r.bloom") && c.findCVar("r.hiz") && c.findCVar("r.particles")
              && c.findCVar("r.filterTemporal") && c.findCVar("r.froxel"),
              "M-FT0 r.* cvars registered (14, idempotent)");
        nl::renderer::FrameParams fp0;
        nl::renderer::FrameParams fp = fp0;
        applyRenderCvars(fp);
        check(!fp.bloomEnable && !fp.ssr && fp.hizEnable && !fp.particles
              && !fp.cityGi && fp.froxeDensity == 0.0f,
              "M-FT0 untouched r.* = zero overwrite (缺省态 bytes 零回归语义)");
        check(c.findCVar("r.bloom")->setFromString("1"), "M-FT0 cvar.set r.bloom 1 accepted");
        fp = fp0;
        applyRenderCvars(fp);
        check(fp.bloomEnable && fp0.bloomEnable == false,
              "M-FT0 set bloom=1 -> FrameParams override, POD default untouched");
        check(c.findCVar("r.hiz")->setFromString("0"), "M-FT0 cvar.set r.hiz 0 accepted");
        fp = fp0;
        applyRenderCvars(fp);
        check(!fp.hizEnable, "M-FT0 hiz off switch (S6 退化口径)");
        check(c.findCVar("r.froxel")->setFromString("1"), "M-FT0 cvar.set r.froxel 1 accepted");
        fp = fp0;
        applyRenderCvars(fp);
        check(fp.froxeDensity > 0.0f, "M-FT0 froxel on -> density floor 0.1");
        check(c.findCVar("r.bloom")->setFromString("false")
              && c.findCVar("r.hiz")->setFromString("true")
              && c.findCVar("r.froxel")->setFromString("false"),
              "M-FT0 restore-to-default accepted");
        fp = fp0;
        applyRenderCvars(fp);
        check(fp.bloomEnable == false && fp.hizEnable == true && fp.froxeDensity == 0.0f,
              "M-FT0 restore-to-default = back to no-overwrite");
    }
    check(nl::renderer::hudSelfTest(), "HUD POD + projection arithmetic");
    check(nl::renderer::renderGraphSelfTest(),
          "M-RG0 render graph: hazards + stable topo + cycle rejection");
    std::string shaderReport;
    check(nl::renderer::shaderArtifactsSelfTest(shaderReport),
          "Slang single-source -> SPIR-V + DXIL (108 artifacts)");
    std::cout << "  shaders:" << shaderReport << '\n';

    // 空窗口句柄必须安全失败，不能崩、不能假装有设备
    const int errBefore = nl::core::log::errorCount();
    auto bad = nl::renderer::Renderer::create(nullptr, {640, 360}, false);
    check(!bad->valid() && !bad->lastError().empty(), "renderer rejects null window safely");

    // 判据 = 不新增 error（上一行会打一条预期的 init 失败 error，写 ==0 恒假）
    check(nl::core::log::errorCount() == errBefore + 1, "selftest ends clean");

    std::cout << (g_failed == 0 ? "SELFTEST PASS (" : "SELFTEST FAIL (")
              << g_passed << '/' << (g_passed + g_failed) << ")\n";
    return g_failed == 0 ? 0 : 1;
}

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
struct VehicleCVars {
    nl::core::console::CVar* throttleScale = nullptr;
    nl::core::console::CVar* steerScale    = nullptr;
    nl::core::console::CVar* debug         = nullptr;
};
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

// Q-D3-4 "folded hook": projection source resolution lives in ONE place.
// M-D3 ships exactly one active source (OrbitCamera). Camera b-segment only
// replaces the Chase return below AFTER M-D3 closes -- no camera glue, no Chase
// baselines, no five-anchor camera acceptance in this milestone.
// M-D3 ships exactly one active source (OrbitCamera). Camera b-segment only
// replaces the Chase return below AFTER M-D3 closes -- no camera glue, no Chase
// baselines, no five-anchor camera acceptance in this milestone.
static auto resolveViewProjection(nl::viewer::ViewerCamera& camera,
                                  nl::physics::DebugScene& scene)
    -> decltype(camera.viewProjection()) {
    (void)scene;   // P8 M-CAM b-segment：chassis 钩子已在主循环每帧 feed（camera.chassis）
    return camera.viewProjection();
}

// M-RT0：后视镜 viewProj——以临时 OrbitCamera 复用现役相机绕同一 pivot 的
// yaw+180 反向视角（Q1 拍板：真后向相机，非主相机 UV 翻转）。fov/aspect/dist
// 与主相机同源，保证镜像画面构图一致；不改现役相机任何状态（无副作用）。
static nl::core::Matrix4 computeMirrorViewProjection(nl::viewer::ViewerCamera& camera,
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
static bool applyLightCvars(nl::renderer::FrameParams& fp) {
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
static void applySunOverride(nl::renderer::FrameParams& fp, float sun) {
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
static void applyWaterCvar(nl::renderer::Renderer* renderer, bool startupWater) {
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
static void applyRenderCvars(nl::renderer::FrameParams& fp) {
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
                                           void* parentWindow = nullptr) {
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

// ---- P8 M-SC10：属性面板同步（runScene/runNormal 共用；prop_panel.hpp 口径）----
// 描述表 gen 变化 → 重建行（初值经 ScriptHost::propGet 拉取）；dirty 行 →
// propSet 写回后清边沿；active/状态行按通道与表态回填。st 为帧外持久 State
//（HudFrame 值成员整份拷入/拷回在调用方——M-T5 教训：只挂指针 = 面板全零）。
static void propPanelSync(nl::renderer::PropPanel::State& st, std::uint32_t& builtGen,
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

int runNormal(const Options& o, bool cluster = false, bool lodMode = false,
              bool dagTop = false, bool cullMode = false, bool dagMode = false,
              bool skinMode = false, bool hizMode = false,
              bool visbufMode = false, bool pullingMode = false,
              bool inputHudMode = false, bool rtMode = false,
              bool shadowMode = false, bool referenceMode = false,
              bool probeMode = false, bool restirMode = false,
              bool probeAdaptiveMode = false) {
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
    renderer->setTonemap(o.toneMapMode < 0 ? 1 : o.toneMapMode, o.exposure);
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
                        " | case: drag=orbit, wheel=zoom, C=culling, V=wire, N=shading, R=reset, SPACE=clear, F12=PNG");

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
        if (o.mirrorEnable) {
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
        // M-NL0：bloom（--bloom 缺省关；两处 fp 填充点同步——ecs 主链同享 post-chain）
        fp.bloomEnable = o.bloomEnable;
        fp.bloomThreshold = static_cast<float>(o.bloomThreshold);
        fp.bloomWeight = static_cast<float>(o.bloomWeight);
        // M-NL1：godrays（--godrays 缺省关；与 ecs 主链填充点同步）
        fp.godraysEnable = o.godraysEnable;
        fp.godraysWeight = static_cast<float>(o.godraysWeight);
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
        fp.ssr = o.ssr || o.water;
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

} // namespace

int main(int argc, char** argv) {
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
