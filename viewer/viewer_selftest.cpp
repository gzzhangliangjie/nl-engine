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



int g_passed = 0;
int g_failed = 0;

void check(bool ok, const char* name) {
    std::cout << (ok ? "  [PASS] " : "  [FAIL] ") << name << '\n';
    if (ok) ++g_passed; else ++g_failed;
}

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
    // 原硬编码 "S7.2"，M8.0 bump 后从未重跑 selftest，s8-blas 收口漏网；
    // S8.3 → S8.4 随 M-CS3 kStage bump，2026-12-02）。
    check(std::strstr(st.stage, "S8.4") != nullptr, "S8.4 stage reported");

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
          "Slang single-source -> SPIR-V + DXIL (114 artifacts)");   // M-AA1：+ecs_velocity 4 artifacts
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

} // namespace nl::renderer::detail
