#include "nl/renderer/renderer.hpp"
#include "nl/renderer/render_graph.hpp"  // M-RG0：薄图纯 CPU selftest
#include "nl/core/log.hpp"

#include "nl/scene/AssetName.hpp"  // M-SC7：白名单单源（本文件委托实现）
#include "backend.hpp"
#include "nl/core/profiler.hpp"   // M-TR0：renderer 帧提交 zone（OFF 空转）
#include "nl/core/paths.hpp"  // 发版打包：路径双层解析（B1 拍板 2026-11-15）
#include "nl/core/hotwatch.hpp"  // M-EFF1：资产热重载监听基建（watcher 在 Impl）
#include "nl/core/console.hpp"  // M-EFF1.7：热更失败信息进 console 环形日志
#include "slang_compile_table.h"  // M-EFF1.6：CMake 生成（build/gen/，参数与构建链同源）

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <fstream>
#include <sstream>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#include <windows.h>
#endif

namespace nl::renderer {
namespace {
#if defined(NL_BACKEND_VULKAN)
constexpr const char* kBackend = "vulkan";
#else
constexpr const char* kBackend = "dx12";
#endif
constexpr const char* kStage =
    "S8.4 colorspace linear scene color (M-CS3)";

// M0.7：--model 白名单校验。M-SC7 起实现单源 = nl::scene::validAssetFileName
//（core/src/scene/AssetName.cpp；本文件为原版语义出处，收编后留薄委托——
// validModelFileName/validNMeshFileName 调用点零改动）。语义：assets/ 下安全
// 引用的 ASCII 文件名：无路径分隔符（防目录穿越）、无 ".."、可打印字符、指定后缀。
bool validAssetFileName(const char* name, const char* ext) {
    return nl::scene::validAssetFileName(name, ext);
}
bool validModelFileName(const char* name) {
    return validAssetFileName(name, ".glb");
}
// M1.3：cluster 模式的 .nmesh 白名单（assets/meshlets/）。
bool validNMeshFileName(const char* name) {
    return validAssetFileName(name, ".nmesh");
}
// M-EFF1：kArtifacts 提升到文件级匿名 ns（原为 shaderArtifactsSelfTest 函数内
// 局部 static——enableHotReload 遍历同一清单注册热更监听，双消费点收编、不漂移）。
// 清单语义不变：新增入口必须同步登记，否则产物丢失时 selftest 仍全绿（M8.1 教训）。
struct Artifact { const char* name; bool spv; };
static const Artifact kArtifacts[] = {
    {"model.vs", true}, {"model.vs", false},
    {"model.vscluster", true}, {"model.vscluster", false},
    {"model.vscull", true}, {"model.vscull", false},
    {"model.vsscene", true}, {"model.vsscene", false},
    {"model.ps", true}, {"model.ps", false},
    {"model.pscluster", true}, {"model.pscluster", false},
    {"model.pscull", true}, {"model.pscull", false},
    {"model.pscene", true}, {"model.pscene", false},
    // G8 足球：alpha BLEND 管线专用像素入口 × 双目标 = 2（仅 pipelineSceneBlend_
    // 消费；M8.1 口径同步登记，漏登 = 产物丢失仍全绿）。
    {"model.psceneblend", true}, {"model.psceneblend", false},
    // toon 穿插项：model.slang 描边壳入口对 × 双目标 = 4（M8.1 口径同步登记；
    // 注：vsshadow/psshadow 是 M8.1 纪律固化前的历史漏登，不回改）。
    {"model.vsoutline", true}, {"model.vsoutline", false},
    {"model.psoutline", true}, {"model.psoutline", false},
    // M-ASG1 §0：ECS 路径描边壳入口对 × 双目标 = 4（场景链 t5 逐实例世界矩阵）。
    {"model.vsoutlinescene", true}, {"model.vsoutlinescene", false},
    {"model.psoutlinescene", true}, {"model.psoutlinescene", false},
    {"cull.cs", true}, {"cull.cs", false},
    {"dag.cs", true}, {"dag.cs", false},
    {"hiz.vshizdepth", true}, {"hiz.vshizdepth", false},
    {"hiz.pshizdepth", true}, {"hiz.pshizdepth", false},
    {"hiz.cs", true}, {"hiz.cs", false},
    {"hiz.cstop", true}, {"hiz.cstop", false},
    {"hiz.vshizviz", true}, {"hiz.vshizviz", false},
    {"hiz.pshizviz", true}, {"hiz.pshizviz", false},
    {"hud.vs", true}, {"hud.vs", false},
    {"hud.ps", true}, {"hud.ps", false},
    // M-UI0：rmlui.slang 单对入口（vsMain/psMain）× 双目标 = 4（缺省 --rmlui-demo
    // 关，但产物照常编译进 shaderDir——缺失会让 demo 模式 init 失败）。
    {"rmlui.vs", true}, {"rmlui.vs", false},
    {"rmlui.ps", true}, {"rmlui.ps", false},
    // M-P3：debug_line 单管线（vsMain/psMain），各 × spv/dxil = 4
    {"debug_line.vs", true}, {"debug_line.vs", false},
    {"debug_line.ps", true}, {"debug_line.ps", false},
    // M7.0：visbuf.slang 四入口 × 双目标 = 8。
    {"visbuf.vsvisraster", true}, {"visbuf.vsvisraster", false},
    {"visbuf.psvisraster", true}, {"visbuf.psvisraster", false},
    {"visbuf.vsvisviz", true}, {"visbuf.vsvisviz", false},
    {"visbuf.psvisviz", true}, {"visbuf.psvisviz", false},
    // M-MS0：visbuf_ms.slang 双入口（mesh shader 硬件光栅分支）× 双目标 = 4。
    {"visbuf_ms.msvis", true}, {"visbuf_ms.msvis", false},
    {"visbuf_ms.psvisms", true}, {"visbuf_ms.psvisms", false},
    // M7.1：material.slang 双入口 × 双目标 = 4（M8.1 补登——此前清单漏收，
    // selftest 只查列出项所以一直绿；kStage bump 纪律同理，新入口必须登记）。
    {"material.vsmatresolve", true}, {"material.vsmatresolve", false},
    {"material.psmatresolve", true}, {"material.psmatresolve", false},
    // M-ASG2：material.psmatresolvegtao（--gtao MRT2 变体入口）+ gtao.slang 三
    // compute（AO/降噪/compose）× 双目标 = 8。
    {"material.psmatresolvegtao", true}, {"material.psmatresolvegtao", false},
    {"gtao.csgtao", true}, {"gtao.csgtao", false},
    {"gtao.csgtaodenoise", true}, {"gtao.csgtaodenoise", false},
    {"gtao.csgtaocompose", true}, {"gtao.csgtaocompose", false},
    // M-IBL0+效果对齐（2026-11-28）：env.slang 官方 PMREM 全链 × 双目标 = 14。
    {"env.cspanoramap", true}, {"env.cspanoramap", false},
    {"env.csboxdown", true}, {"env.csboxdown", false},
    {"env.csiblpreggx", true}, {"env.csiblpreggx", false},
    {"env.csibllambert", true}, {"env.csibllambert", false},
    {"env.csiblbrdflut", true}, {"env.csiblbrdflut", false},
    // P0-3：Charlie sheen PMREM + LUT（官方布料绒面）
    {"env.csiblprefiltercharlie", true}, {"env.csiblprefiltercharlie", false},
    {"env.csiblcharlielut", true}, {"env.csiblcharlielut", false},
    {"env.cstxmip", true}, {"env.cstxmip", false},   // M-TM1：透射 resolve box mip
    {"env.cstaa", true}, {"env.cstaa", false},       // M-AA0：主画面 TAA resolve
    {"env.vsenvbg", true}, {"env.vsenvbg", false},
    {"env.psenvbg", true}, {"env.psenvbg", false},
    // M-GIV0：froxel.slang 三 compute 入口（散射注入/Z 积分/resolve）× 双目标 = 6。
    // M-GIV1：+csFroxeFillShadow（阴影注入 fill）× 双目标 = 2。
    {"froxel.csfroxefill", true}, {"froxel.csfroxefill", false},
    {"froxel.csfroxeintegrate", true}, {"froxel.csfroxeintegrate", false},
    {"froxel.csfroxeresolve", true}, {"froxel.csfroxeresolve", false},
    {"froxel.csfroxefillshadow", true}, {"froxel.csfroxefillshadow", false},
#if NL_WITH_RT_DEBUG
    // M8.1：tlas_probe.slang 单 compute 入口（RayQuery 探针）× 双目标 = 2。
    // M-RF2（RT 刀）：rt.cs/tlas_probe.cs 随 NL_WITH_RT_DEBUG 裁剪（--mode rt /
    // --tlas-probe OFF 下走既有 blob 读取失败 = 显式报错，零 C++ 接缝）。
    {"tlas_probe.cs", true}, {"tlas_probe.cs", false},
    // M8.2：rt.slang 三入口（RayQuery 每像素射线 compute + 呈现 vs/ps）× 双目标 = 6。
    {"rt.cs", true}, {"rt.cs", false},
#endif // NL_WITH_RT_DEBUG
    {"rt.vsrtpresent", true}, {"rt.vsrtpresent", false},
    {"rt.psrtpresent", true}, {"rt.psrtpresent", false},
#if NL_WITH_DEMO
    // M9.2：rt.psrefpresent（参考图÷samplesDone 再 gamma 全屏呈现）× 双目标 = 2。
    // M-RF2（DE 刀）：reference/compare/mirror 族产物随 NL_WITH_DEMO 裁剪（与
    // CMake 入口表/kSlangRows 同宏同集合）。
    {"rt.psrefpresent", true}, {"rt.psrefpresent", false},
#endif
    // T0：rt.psblittohdr（rtTarget_→离屏 HDR 直拷）× 双目标 = 2，rt.pstonemap（离屏 HDR→swapchain 直通）× 双目标 = 2。
    {"rt.psblittohdr", true}, {"rt.psblittohdr", false},
    {"rt.pstonemap", true}, {"rt.pstonemap", false},
    // M-NL0：rt.psbloomextract/psbloomblurh/psbloomblurv（bloom 三入口）× 双目标 = 6。
    {"rt.psbloomextract", true}, {"rt.psbloomextract", false},
    {"rt.psbloomblurh", true}, {"rt.psbloomblurh", false},
    {"rt.psbloomblurv", true}, {"rt.psbloomblurv", false},
    // M-NL1：godrays.psgodraysblack/vsgodraysquad/psgodraysquad/vsgodraysfull/
    // psgodraysradial（五入口）× 双目标 = 10。
    {"godrays.psgodraysblack", true}, {"godrays.psgodraysblack", false},
    {"godrays.vsgodraysquad", true}, {"godrays.vsgodraysquad", false},
    {"godrays.psgodraysquad", true}, {"godrays.psgodraysquad", false},
    {"godrays.vsgodraysfull", true}, {"godrays.vsgodraysfull", false},
    {"godrays.psgodraysradial", true}, {"godrays.psgodraysradial", false},
    // M-NL2-C：sky_bg.vsskybg/psskybg（scene 链天穹背景 vs/ps）× 双目标 = 4。
    {"sky_bg.vsskybg", true}, {"sky_bg.vsskybg", false},
    {"sky_bg.psskybg", true}, {"sky_bg.psskybg", false},
    // M-PT0：particles.slang 单管线（vsMain/psMain），各 × spv/dxil = 4。
    {"particles.vs", true}, {"particles.vs", false},
    {"particles.ps", true}, {"particles.ps", false},
    // M9.0：direct.slang 单 compute 入口（compute 直光对照）× 双目标 = 2。
    {"direct.cs", true}, {"direct.cs", false},
#if NL_WITH_DEMO
    // M9.2：direct.csref（离线参考模式 compute，追踪 64 条抖动阴影射线累积）× 双目标 = 2。
    {"direct.csref", true}, {"direct.csref", false},
#endif
    // M10.0：velocity.slang 双入口（velocity prepass，Q10-1 UE 口径）× 双目标 = 4；
    // probe.slang 单 compute 入口（cascade 探针布点）× 双目标 = 2；
    // probe_viz.slang 双入口（探针点可视化）× 双目标 = 4。
#if NL_WITH_GI
    {"velocity.vsvelocity", true}, {"velocity.vsvelocity", false},
    {"velocity.psvelocity", true}, {"velocity.psvelocity", false},
    {"probe.csplace", true}, {"probe.csplace", false},
    {"probe_viz.vsprobedots", true}, {"probe_viz.vsprobedots", false},
    {"probe_viz.psprobedots", true}, {"probe_viz.psprobedots", false},
    // M10.1：probe_trace.slang 单 compute 入口（探针追踪，Q12-1/2 拍板）× 双目标 = 2。
    {"probe_trace.cstrace", true}, {"probe_trace.cstrace", false},
    // M10.2：probe_gather.slang 双 compute 入口（final gather + 合成，Q13-1/2/3
    // 拍板）× 双目标 = 4。
    {"probe_gather.csgather", true}, {"probe_gather.csgather", false},
    {"probe_gather.csgathercompose", true}, {"probe_gather.csgathercompose", false},
#endif // NL_WITH_GI（velocity/probe/gather 域）
#if NL_WITH_DEMO
    // M10.3：direct.csrefgi（Q14-1 GI 参考图 compute）× 双目标 = 2 +
    // rt.pscompare（Q14-2 --compare 右半参考图贴片）× 双目标 = 2。
    {"direct.csrefgi", true}, {"direct.csrefgi", false},
    {"rt.pscompare", true}, {"rt.pscompare", false},
    // M-PTR0：direct.csrefpt（路径追踪参考实现 compute，多弹射 + RR）× 双目标 = 2。
    {"direct.csrefpt", true}, {"direct.csrefpt", false},
    // M-RT0：rt.psmirror（--mirror 后视镜 RT 角落贴片）× 双目标 = 2。
    {"rt.psmirror", true}, {"rt.psmirror", false},
#endif
    // S11 M11.0：world_cache.slang 三 compute 入口（fill/decay/viz，Q11-0 方案 A）
    // × 双目标 = 6。
#if NL_WITH_GI
    {"world_cache.cscachefill", true}, {"world_cache.cscachefill", false},
    {"world_cache.cscachedecay", true}, {"world_cache.cscachedecay", false},
    {"world_cache.cscacheviz", true}, {"world_cache.cscacheviz", false},
    // S11 M11.1：cell 更新（update 需 SM6.6 RayQuery；blend 纯 buffer）×2 = 4。
    {"world_cache.cscacheupdate", true}, {"world_cache.cscacheupdate", false},
    {"world_cache.cscacheblend", true}, {"world_cache.cscacheblend", false},
    // M-GIV2a：active-cell compact + DI/GI 入口分离（DI/GI 需 RayQuery）× 双目标 = 6。
    {"world_cache.cscachecompact", true}, {"world_cache.cscachecompact", false},
    {"world_cache.cscachesampledi", true}, {"world_cache.cscachesampledi", false},
    {"world_cache.cscachesamplegi", true}, {"world_cache.cscachesamplegi", false},
#endif // NL_WITH_GI（world_cache 域）
    // S12 M12.0：filter_temporal.slang 单 compute 入口（Q12-A GI 分量独立时域累积）
    // × 双目标 = 2。
#if NL_WITH_GI
    {"filter_temporal.csfiltertemporal", true}, {"filter_temporal.csfiltertemporal", false},
    // S12 M12.1：filter_spatial.slang 单 compute 入口（Q12-C A）× 双目标 = 2。
    {"filter_spatial.csfilterspatial", true}, {"filter_spatial.csfilterspatial", false},
    // GIV2b（M-GIV2 判定 1=A）：filter_spatial.slang 第二入口——history 并轨 +
    // lumDelta 自适应 × 双目标 = 2（2026-11-28 落码即登记，M15.0 漏登教训前置）。
    {"filter_spatial.csfiltersynchistory", true}, {"filter_spatial.csfiltersynchistory", false},
#endif // NL_WITH_GI（filter 三层）
    // GIV2b 挂账清偿：city_velocity.slang 单 compute 入口——城市链 velocity
    //（compute 深度反投）× 双目标 = 2（落码即登记，M15.0 漏登教训前置）。
    {"city_velocity.cscityvelocity", true}, {"city_velocity.cscityvelocity", false},
    // M-AA1（逐物体 velocity ② ECS）：ecs_velocity.slang 双入口 × 双目标 = 4
    //（实体 velocity raster prepass——updateObjects 写前拷贝的双帧实例矩阵）。
    {"ecs_velocity.vsecvel", true}, {"ecs_velocity.vsecvel", false},
    {"ecs_velocity.psecvel", true}, {"ecs_velocity.psecvel", false},
    // S15 M15.0：vsm.slang 深度 pass 双入口 × 双目标 = 4（M15.1 补登——M15.0 落码
    // 时漏登记，selftest 只查列出项所以一直绿；M8.1/M7.1 同款教训两犯，补上）。
    {"vsm.vs", true}, {"vsm.vs", false},
    {"vsm.ps", true}, {"vsm.ps", false},
    // S15 M15.1：vsm.slang 清页 quad 双入口 × 双目标 = 4 + 标页 compute × 双目标 = 2。
    {"vsm.vsclear", true}, {"vsm.vsclear", false},
    {"vsm.psclear", true}, {"vsm.psclear", false},
    {"vsm.cs", true}, {"vsm.cs", false},
    // S15 M15.2：vsm.slang 剔除 4 compute 入口 × 双目标 = 8（HZB 构建 + 剔除三 dispatch）。
    {"vsm.cshzb", true}, {"vsm.cshzb", false},
    {"vsm.cscullcount", true}, {"vsm.cscullcount", false},
    {"vsm.cscullscan", true}, {"vsm.cscullscan", false},
    {"vsm.cscullfill", true}, {"vsm.cscullfill", false},
    // M-WAT0（water 轨）：ssr.slang 五 compute 入口 × 双目标 = 10（SSR 本体：
    // 深度/金字塔 min 链/场景色均值链/march/合成——M15.0 教训预登记，新入口
    // 必须同步登记否则产物丢失时 selftest 仍绿）。
    {"ssr.csssrdepth", true}, {"ssr.csssrdepth", false},
    {"ssr.csssrdown", true}, {"ssr.csssrdown", false},
    {"ssr.csssrmip", true}, {"ssr.csssrmip", false},
    {"ssr.csssr", true}, {"ssr.csssr", false},
    {"ssr.csssrcompose", true}, {"ssr.csssrcompose", false},
    // M14B1（S14-B）：restir.slang 双 compute 入口（Q-B1~B3 ReSTIR GI）× 双目标 = 4。
#if NL_WITH_GI
    {"restir.cstemporal", true}, {"restir.cstemporal", false},
    {"restir.csspatial", true}, {"restir.csspatial", false},
#endif // NL_WITH_GI（restir 域）
    // M14C1（S14-C）：probe.slang 自适应 Mark/Spawn 双 compute 入口（纯反投影
    // 无 RayQuery → 不入 _SM66 白名单，默认 profile）× 双目标 = 4。
#if NL_WITH_GI
    {"probe.csadaptivemark", true}, {"probe.csadaptivemark", false},
    {"probe.csadaptivespawn", true}, {"probe.csadaptivespawn", false},
    // M14C3（S14-C）：probe.slang csAdaptiveSkyFixup 单 compute 入口（spawn 探针级
    // 天空质量门）× 双目标 = 2（merge 补登——M14C3 漏登，M8.1 教训第四犯）。
    {"probe.csadaptiveskyfixup", true}, {"probe.csadaptiveskyfixup", false},
#endif // NL_WITH_GI（probe adaptive 域）
    // M-SP0：sprite2d.slang 单对入口（vsMain/psMain）× 双目标 = 4。缺省无
    // sprite 帧数据（pass 不 draw），但产物照常编译并纳入 selftest（M8.1 口径）。
    {"sprite2d.vs", true}, {"sprite2d.vs", false},
    {"sprite2d.ps", true}, {"sprite2d.ps", false},
};


} // namespace

Status status() {
    return Status{ kBackend, kStage, false };
}

// M-RG0：薄图纯 CPU 自检（头内 Impl，这里只做转发，避免 viewer 依赖内部头）。
bool renderGraphSelfTest() {
    return nl::renderer::renderGraphSelfTestImpl();
}

bool shaderArtifactsSelfTest(std::string& report) {
// 产物名共 148 个（每项 = 1 个文件，spv/dxil 由 bool 选）：model 16（8 入口）+
// cull.cs/dag.cs 4 + hiz 12 + hud 4（M0.5）+ debug_line 4（M-P3 单管线 vs/ps）+
// visbuf 8（M7.0）+ material 4（M7.1，此前漏登）+ tlas_probe.cs 2（M8.1）+
// rt.cs/vsrtpresent/psrtpresent 6（M8.2）+ psrefpresent/blit/tonemap 8 +
// particles 4（M-PT0）+ direct.cs/csref 4（M9.0/M9.2）+
// velocity/probe/probe_viz 10（M10.0）+ probe_trace.cstrace 2（M10.1）+
// probe adaptive Mark/Spawn 4（M14C1）+
// probe_gather 4（M10.2）+ direct.csrefgi + rt.pscompare 4（M10.3）+
// world_cache 6（S11 M11.0）+ world_cache 4（M11.1 update/blend）+
// vsm 10（S15 M15.0 vs/ps 4 + M15.1 vsclear/psclear 4 + cs 2；M15.1 补登，
// M15.0 漏登是 M7.1/M8.1 同款教训第三犯）+ ssr 10（M-WAT0 五 compute）。
// （M10.2 收口注释误写 78，实测 90——2026-11-11 数表勘误；总数随 S12/S15 增至 118，
// M-WAT0 ssr 五入口 ×2 → 128，M-NL0 bloom 三入口 ×2 → 134，M-NL1 godrays 五入口
// ×2 → 144，M-NL2-C sky_bg 双入口 ×2 增至 148，M14B1 restir 双入口 ×2 → 152，
// M14C1 adaptive Mark/Spawn 双入口 ×2 → 156，M14C3 csAdaptiveSkyFixup 单入口
// ×2 增至 158（merge 补登——M14C3 漏登，M8.1 教训第四犯）。M-UI0 rmlui 单对
// 入口 ×2 增至 162（A 类缺省关，产物仍登记——M8.1 口径：新入口必须同步登记）。
// M-SP0 sprite2d 单对入口 ×2 增至 166（B 类穿插，缺省不 draw，产物照常登记）。
// toon 描边壳 vsOutline/psOutline ×2 登记于 2026-11-22；历史计数注释与实数有
// 出入（实际清单 180 项，以 selftest [180/180 ok] 输出为准）。）
// 清单只查列出项：新增入口必须同步登记，
// 否则产物丢失时 selftest 仍全绿（M8.1 已踩过一次）。
    constexpr int kArtifactCount =
        static_cast<int>(sizeof(kArtifacts) / sizeof(kArtifacts[0]));
    constexpr std::uint32_t kSpirvMagic = 0x07230203u;

    // M-EFF1.6：热更参数表交叉校验——每个 kArtifacts 产物必须能在 CMake 生成的
    // kSlangRows 里找到（= 源直驱 worker 可重编任意登记产物；漏登 = M8.1 教训
    // 的表侧镜像：产物存在但改 .slang 后无法保存即生效）。
    for (const Artifact& a : kArtifacts) {
        bool covered = false;
        for (const auto& row : detail::kSlangRows)
            if (std::string(row.artifact) == a.name) { covered = true; break; }
        if (!covered) {
            report = std::string("slang table missing artifact: ") + a.name;
            return false;
        }
    }

    std::ostringstream os;
    int ok = 0;
    for (const Artifact& a : kArtifacts) {
        const char* target = a.spv ? "spv" : "dxil";
        std::string name = std::string(a.name) + "." + target;
        const std::string path = nl::core::paths::shaderDir() + "/" + name;
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        std::int64_t size = -1;
        if (f) size = static_cast<std::int64_t>(f.tellg());
        std::uint32_t magic = 0;
        if (f && size >= 4) {
            f.seekg(0);
            f.read(reinterpret_cast<char*>(&magic), 4);
        }
        const bool good = f.good() && size >= 4 &&
            (a.spv ? magic == kSpirvMagic : std::memcmp(&magic, "DXBC", 4) == 0);
        if (good) ++ok;
        os << ' ' << name << (good ? "" : "!BAD") << '(' << size << "B)";
    }
    report = os.str() + "  [" + std::to_string(ok) + "/" + std::to_string(kArtifactCount) +
             " ok]";
    return ok == kArtifactCount;
}

// ============================================================================
// M-EFF1.6：源直驱 slangc 编译 worker（保存即生效单步化，计划增补拍板 2026-11-29）。
// 原两步 = 保存 → 手动 slangc/增量构建 → 字节码 watcher 拾取热更；本步 = 源文件
// 变化事件直接入队 worker，worker 线程按 CMake 生成参数表（构建链逐字同源）直调
// 便携 slangc 重编 blob，主线程下一 tick 消费结果调 hotReloadShader。反面教材 =
// Carrot system() 同步重编卡帧——本实现重编全在 worker 线程，NVRHI 调用全在主线程。
// ============================================================================
namespace {

struct SlangCompileJob {
    std::string sourceStem;   // <stem>.slang（kSlangRows.sourceStem 同款）
    std::string sourcePath;   // 注册路径原样（log 用）
    bool        ok = false;
    std::string err;          // 失败时 slangc stderr 尾部（EFF1.7 报错文本）
};

inline std::string quoteArg(const std::string& s) { return "\"" + s + "\""; }

// slangc 路径：开发树 = shaderDir 两级向上到仓根 + thirdparty 便携副本；
// NL_SLANGC_PATH 环境变量覆写（负向验收口 + 非标准布局逃生口）。
std::string slangcPath() {
    if (const char* env = std::getenv("NL_SLANGC_PATH"); env && *env) return env;
    return nl::core::paths::shaderDir() + "/../../../thirdparty/slang/dist/bin/slangc.exe";
}

std::optional<std::int64_t> fileMtimeRep(const std::string& path) {
    std::error_code ec;
    const auto t = std::filesystem::last_write_time(path, ec);
    if (ec) return std::nullopt;
    return static_cast<std::int64_t>(t.time_since_epoch().count());
}

// 隐窗进程直调（CREATE_NO_WINDOW，stderr 落临时文件失败读回尾部）。
bool runProcessHidden(const std::string& cmd, std::string& errTail) {
#ifdef _WIN32
    const std::string errFile =
        (std::filesystem::temp_directory_path() / "nl_slangc_err.txt").string();
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE ef = CreateFileA(errFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nullptr;
    si.hStdOutput = ef;
    si.hStdError = ef;
    PROCESS_INFORMATION pi{};
    std::vector<char> buf(cmd.begin(), cmd.end());
    buf.push_back('\0');
    const BOOL spawned = CreateProcessA(nullptr, buf.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (ef) CloseHandle(ef);
    if (!spawned) {
        errTail = "CreateProcess failed (path/权限自查)";
        return false;
    }
    WaitForSingleObject(pi.hProcess, 60000);   // slangc 单入口 0.4~0.5s 实测，60s 兜底
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    std::ifstream f(errFile, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    errTail = ss.str();
    if (errTail.size() > 800) errTail = errTail.substr(errTail.size() - 800);
    return code == 0;
#else
    (void)cmd;
    errTail = "platform unsupported";
    return false;
#endif
}

// 重编一行（kSlangRows）的 spv 或 dxil blob。产物新鲜度闸（2026-11-30 实锤坑：
// slangc 异常退出码不报错外观——mtime 不前进 = 失败，绝不静默吞）。
bool compileSlangRow(const detail::SlangCompileRow& row, bool spv,
                     const std::string& slangc, std::string& err) {
    const std::string src =
        nl::core::paths::shaderDir() + "/../../../renderer/shaders/" + row.sourceStem + ".slang";
    const std::string out =
        nl::core::paths::shaderDir() + "/" + row.artifact + (spv ? ".spv" : ".dxil");
    const auto before = fileMtimeRep(out);
    std::string cmd = quoteArg(slangc) + " " + quoteArg(src);
    if (spv) {
        cmd += " -target spirv -entry " + std::string(row.entry) + " -stage " + row.stage +
               " -fvk-b-shift 256 0 -fvk-t-shift 0 0 -fvk-s-shift 128 0 -fvk-u-shift 384 0";
    } else {
        cmd += " -dxc-path " + quoteArg(detail::kSlangDxcDir) +
               " -target dxil -entry " + std::string(row.entry) + " -stage " + row.stage;
        if (row.dxilExtra[0]) cmd += " " + std::string(row.dxilExtra);
    }
    cmd += " -o " + quoteArg(out);
    std::string tail;
    if (!runProcessHidden(cmd, tail)) {
        err = "slangc rc!=0" + (tail.empty() ? std::string() : ": " + tail);
        return false;
    }
    const auto after = fileMtimeRep(out);
    if (!after.has_value() || before == after) {
        err = "blob mtime unchanged (stale output guard)";
        return false;
    }
    return true;
}

// 单线程串行 worker（重编 ~0.5s/入口，队列天然去抖；主线程只入队/drain）。
class SlangWorker {
public:
    void start() {
        std::lock_guard lk(m_);
        if (thread_.joinable()) return;
        quit_ = false;
        thread_ = std::thread([this] { loop(); });
    }
    void stop() {
        {
            std::lock_guard lk(m_);
            quit_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
    void enqueue(const std::string& srcPath) {
        std::lock_guard lk(m_);
        for (const auto& p : queue_)
            if (p == srcPath) return;   // 同路径在队 = 去重（编辑器连写由 quiet 去抖兜一层）
        queue_.push_back(srcPath);
        cv_.notify_one();
    }
    void drain(std::vector<SlangCompileJob>& out) {
        std::lock_guard lk(m_);
        out.swap(done_);
    }
    ~SlangWorker() { stop(); }

private:
    void loop() {
        for (;;) {
            std::string path;
            {
                std::unique_lock lk(m_);
                cv_.wait(lk, [this] { return quit_ || !queue_.empty(); });
                if (quit_ && queue_.empty()) return;
                path = std::move(queue_.front());
                queue_.pop_front();
            }
            SlangCompileJob j;
            j.sourcePath = path;
            j.sourceStem = std::filesystem::path(path).stem().string();
            j.ok = true;
            const std::string slangc = slangcPath();
            for (const auto& row : detail::kSlangRows) {
                if (j.sourceStem != row.sourceStem) continue;
                for (int spv = 0; spv < 2 && j.ok; ++spv)
                    j.ok = compileSlangRow(row, spv != 0, slangc, j.err);
                if (!j.ok) break;
            }
            std::lock_guard lk(m_);
            done_.push_back(std::move(j));
        }
    }
    std::thread thread_;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    std::vector<SlangCompileJob> done_;
    bool quit_ = false;
};

} // namespace

struct Renderer::Impl {
    std::unique_ptr<detail::Backend> backend;
    std::string error;
    DeviceInfo  info;

    // M-EFF1：资产热重载（--hot-reload 默认关；enableHotReload 后才有实例）。
    std::unique_ptr<nl::core::hotwatch::Watcher> hotWatcher;
    bool hotSceneDirty = false;   // M-EFF1.3：Scene 事件 → viewer 帧边界消费
    // M-EFF1.6：源直驱编译 worker + 字节码通道抑制窗（双通道去重：源驱动成功后
    // 同产物 blob 事件 2.5s 内跳过——验收实测双 reload 无害，抑制只为省日志噪音）。
    SlangWorker slangWorker;
    std::unordered_map<std::string, double> hotSuppressUntilMs;
    void (*hotSceneCb)(void* user) = nullptr;
    void* hotSceneUser = nullptr;
};

// ---- M-EFF1：资产热重载 wire（watcher 注册 + tick 分发；重载动作随里程碑
// 后续步接入 Scene）。Shader 字节码变化只 log（Scene::reloadShader 后续步）；
// Scene 事件经回调转发 viewer（World 重载在 viewer 层）。----
bool Renderer::enableHotReload(const char* scenePath) {
    if (!impl_->backend) return false;
    if (impl_->hotWatcher) return true;   // 幂等
    auto w = std::make_unique<nl::core::hotwatch::Watcher>();
    // 注册全部 kArtifacts 字节码产物（本后端目标）。缺一个不阻塞热更——
    // 存在的照常监听（shaderArtifactsSelfTest 才做全量存在性闸）。
    for (const Artifact& a : kArtifacts) {
        const std::string name = std::string(a.name) + (a.spv ? ".spv" : ".dxil");
        const std::string path = nl::core::paths::shaderDir() + "/" + name;
        (void)w->add(path.c_str(), nl::core::hotwatch::Kind::Shader, 0);
    }
    if (scenePath != nullptr && scenePath[0] != '\0') {
        (void)w->add(scenePath, nl::core::hotwatch::Kind::Scene, 0);
    }
    // M-EFF1.2：注册粒子贴图目录全部 png（loadNfx 运行期可换 basename，目录级
    // 监听免去动态追加；scene 侧按当前 basename 匹配，miss 即「未登记」提示）。
    {
        const std::string efxDir = nl::core::paths::assetDir() + "/../efx/textures";
        std::error_code ec;
        for (std::filesystem::directory_iterator it(efxDir, ec), end; !ec && it != end;
             it.increment(ec)) {
            if (it->is_regular_file() && it->path().extension() == ".png") {
                (void)w->add(it->path().string().c_str(), nl::core::hotwatch::Kind::Texture, 0);
            }
        }
    }
    if (w->size() == 0) return false;
    // M-EFF1.6：扩听 .slang 源文件（开发树 shaderDir 两级向上到仓根）+ 启动编译
    // worker。源目录不存在（发版包布局）不阻塞——热更回落纯字节码通道。
    {
        const std::string srcDir =
            nl::core::paths::shaderDir() + "/../../../renderer/shaders";
        std::error_code ec;
        std::size_t srcCount = 0;
        for (std::filesystem::directory_iterator it(srcDir, ec), end; !ec && it != end;
             it.increment(ec)) {
            if (it->is_regular_file() && it->path().extension() == ".slang") {
                (void)w->add(it->path().string().c_str(),
                             nl::core::hotwatch::Kind::ShaderSource, 0);
                ++srcCount;
            }
        }
        if (srcCount > 0) impl_->slangWorker.start();
    }
    impl_->hotWatcher = std::move(w);
    nl::core::log::infoCh("renderer", "hot reload enabled: watching ",
                          impl_->hotWatcher->size(), " file(s)");
    return true;
}

bool Renderer::consumeHotSceneReload() {
    // M-EFF1.3：取走场景重载请求（帧边界一次消费；未 enableHotReload 恒 false）。
    if (!impl_->hotSceneDirty) return false;
    impl_->hotSceneDirty = false;
    return true;
}

void Renderer::addHotWatchTexture(const char* path) {
    // M-EFF1.2：追加纹理监听（--ktx2 参考图等 enableHotReload 时未知路径的注册口）。
    if (impl_->hotWatcher && path && *path) {
        (void)impl_->hotWatcher->add(path, nl::core::hotwatch::Kind::Texture, 0);
    }
}

void Renderer::setHotReloadSceneChanged(void (*cb)(void* user), void* user) {
    impl_->hotSceneCb = cb;
    impl_->hotSceneUser = user;
}

void Renderer::hotReloadTick(double nowMs) {
    if (!impl_->hotWatcher) return;
    std::vector<nl::core::hotwatch::Event> events;
    impl_->hotWatcher->tick(events, nowMs);
    for (const nl::core::hotwatch::Event& ev : events) {
        switch (ev.kind) {
        case nl::core::hotwatch::Kind::Shader: {
            const std::string stem = std::filesystem::path(ev.path).stem().string();
            // M-EFF1.6：双通道去重——源直驱成功后 2.5s 内同产物 blob 事件跳过。
            auto it = impl_->hotSuppressUntilMs.find(stem);
            if (it != impl_->hotSuppressUntilMs.end() && nowMs < it->second) break;
            // M-EFF1：转发 Scene::hotReloadShader（失败保旧——旧 PSO/画面停在旧态）。
            std::string err;
            if (!impl_->backend->hotReloadShader(stem.c_str(), err)) {
                nl::core::log::errorCh("renderer", "hot reload failed: ", err);
                nl::core::console::Console::get().pushLog(
                    nl::core::console::Severity::Error,
                    "[hot] reload failed: " + err);   // M-EFF1.7
            }
            break;
        }
        case nl::core::hotwatch::Kind::ShaderSource: {
            // M-EFF1.6：源文件变化 → 入队 worker（保存即生效单步；编译完成下一
            // tick drain 消费）。
            impl_->slangWorker.enqueue(ev.path);
            break;
        }
        case nl::core::hotwatch::Kind::Scene:
            impl_->hotSceneDirty = true;   // M-EFF1.3：viewer 帧边界消费（consumeHotSceneReload）
            if (impl_->hotSceneCb) impl_->hotSceneCb(impl_->hotSceneUser);
            break;
        case nl::core::hotwatch::Kind::Texture: {
            // M-EFF1.2：png/ktx2 纹理热重载（粒子贴图 / compare 参考图；未登记提示）。
            std::string err;
            if (!impl_->backend->hotReloadTexture(ev.path.c_str(), err)) {
                nl::core::log::errorCh("renderer", "hot reload failed: ", err);
                nl::core::console::Console::get().pushLog(
                    nl::core::console::Severity::Error,
                    "[hot] reload failed: " + err);   // M-EFF1.7
            }
            break;
        }
        default:
            nl::core::log::infoCh("renderer", "hot reload: ", ev.path);
            break;
        }
    }

    // M-EFF1.6：消费 worker 编译结果（编译在 worker 线程，本消费全在主线程——
    // hotReloadShader 内部 NVRHI 调用不能跨线程）。
    std::vector<SlangCompileJob> jobs;
    impl_->slangWorker.drain(jobs);
    for (const SlangCompileJob& j : jobs) {
        if (j.ok) {
            nl::core::log::infoCh("renderer", "hot compile ok: ", j.sourceStem);
            for (const auto& row : detail::kSlangRows) {
                if (std::string(row.sourceStem) != j.sourceStem) continue;
                impl_->hotSuppressUntilMs[row.artifact] = nowMs + 2500.0;
                std::string err;
                if (impl_->backend->hotReloadShader(row.artifact, err)) {
                    nl::core::log::infoCh("renderer", "hot reload: ", row.artifact);
                } else {
                    nl::core::log::errorCh("renderer", "hot reload failed: ", err);
                    nl::core::console::Console::get().pushLog(
                        nl::core::console::Severity::Error,
                        "[hot] reload failed: " + err);   // M-EFF1.7
                }
            }
        } else {
            // 计划负面语义：失败显式报错（stderr 尾部带行号/错误码），保旧不变。
            nl::core::log::errorCh("renderer", "hot compile failed: ", j.sourceStem,
                                   " | ", j.err);
            nl::core::console::Console::get().pushLog(
                nl::core::console::Severity::Error,
                "[hot] compile failed: " + j.sourceStem + ": " + j.err);   // M-EFF1.7
        }
    }
}

Renderer::Renderer() : impl_(std::make_unique<Impl>()) {}
Renderer::~Renderer() = default;
Renderer::Renderer(Renderer&&) noexcept = default;
Renderer& Renderer::operator=(Renderer&&) noexcept = default;

std::unique_ptr<Renderer> Renderer::create(void* nativeWindow, Extent extent,
                                           bool enableDebugLayer,
                                           const char* modelFile, bool clusterMode,
                                           bool cullMode, bool frustumCull,
                                           bool dagMode, bool skinMode,
                                           bool hizMode, bool sceneMode, bool visbufMode,
                                           bool pullingMode, bool rtMode, bool shadowMode, bool referenceMode,
                                           bool probeMode,
                                           // M13.0：--cluster-blas（per-cluster BLAS
                                           // 预建；dag/hiz/rt 链消费，缺省关）。
                                           bool clusterBlas,
                                           // M-WAT1：--water（仅 pulling 链消费）。
                                           bool waterEnable,
                                           // M14B1：--mode restir / M14C1：
                                           // --mode probe-adaptive（S14 轨）。
                                           bool restirMode, bool probeAdaptiveMode,
                                           // M-UI0：--rmlui-demo（RmlUi UI 层，缺省关）。
                                           bool rmluiMode,
                                           // M-ASG0：--toon-ramp raw LUT 路径（缺省空）。
                                           const char* toonRampFile,
                                           // 真拆多资产（2026-11-23）：并列注册
                                           // 多条独立烘链，非空时 sceneMode+pulling
                                           // 链按列表加载（modelFile 仅过白名单）。
                                           const NaniteAssetDesc* naniteAssets,
                                           std::uint32_t naniteAssetCount,
                                           // M-IBL0：--env HDR 环境光（见 renderer.hpp）。
                                           const char* envFile) {
    std::unique_ptr<Renderer> r(new Renderer());
    // cull 模式（M4.0 GPU vertex pulling）、dag 模式（M5.1 多层遍历）与 hiz 模式
    // （M6.0 = dag + Hi-Z 金字塔）资产同样是 assets/meshlets/ 下的 .nmesh。
    // M7.0：visbuf 模式同样吃 .nmesh（复用 M4 的簇数据）。
    // M8.2：rt 模式走 initDag 资产路径（BLAS/TLAS 挂在 initDag 链上），同样吃 .nmesh。
    // M9.0：shadow 同样吃 .nmesh（复用 initVisbuf(pulling) 资产链）。
    // M10.0：probe-place 同样吃 .nmesh（复用 initVisbuf(pulling) 资产链）。
    const bool isNMesh = clusterMode || cullMode || dagMode || hizMode || visbufMode ||
                         rtMode || shadowMode || referenceMode || probeMode || restirMode ||
                         probeAdaptiveMode;
    // M-E1b.0：sceneMode 不加载任何白名单资产（modelFile 可为 null）——几何与
    // 灯数据全部来自 loadEcsScene 的场景描述，白名单在 viewer 侧按 meshFile 校验。
    // M-RD-RENDER（并链）：sceneMode+pulling 组合 = 混合渲染，modelFile 是
    // nanite 静态城（assets/meshlets/*.nmesh），按 nmesh 白名单校验。
    bool nameOk = false;
    if (sceneMode) {
        nameOk = (!pullingMode || validNMeshFileName(modelFile));
    } else if (skinMode) {
        // M-A5：skin 模式吃 assets/models/ 下的 .glb（含 rigged/ 子目录——
        // 标准演示资产在 assets/models/rigged/；仍禁 ".." 与其他路径分隔符）。
        const std::string prefix = "rigged/";
        if (modelFile && std::string(modelFile).rfind(prefix, 0) == 0)
            nameOk = validModelFileName(modelFile + prefix.size());
        else
            nameOk = validModelFileName(modelFile);
    } else {
        nameOk = isNMesh ? validNMeshFileName(modelFile) : validModelFileName(modelFile);
    }
    if (!nameOk) {
        nl::core::log::errorCh("renderer", "invalid --model file name: '",
                               modelFile ? modelFile : "<null>", "'");
        r->impl_->error = std::string("invalid --model file name: '") +
                          (modelFile ? modelFile : "<null>") +
                          (isNMesh
                               ? "' (expected an ASCII *.nmesh file name in assets/meshlets/)"
                               : "' (expected an ASCII *.glb file name in assets/models/)");
        return r;
    }
    { std::fprintf(stderr, "[renderer-create] nameOk -> creating backend\n"); fflush(stderr); }
    r->impl_->backend = detail::createBackend();
    { std::fprintf(stderr, "[renderer-create] backend created\n"); fflush(stderr); }
    if (!r->impl_->backend) {
        r->impl_->error = "no backend compiled in";
        return r;
    }
    // M-ASG0：toon ramp LUT 路径在 init 之前存进 Scene（init/initSkin 建
    // 绑定面时已含 t5 纹理；非法文件在 init 期 outError 报错）。
    if (toonRampFile && *toonRampFile)
        r->impl_->backend->setToonRampFile(toonRampFile);
    // 真拆多资产（2026-11-23）：列表在 init 之前存进 Scene，initCull/initVisbuf/
    // initDag 按列表并列注册；非法资产名在 init 期 outError 报错。
    if (naniteAssets && naniteAssetCount > 0)
        r->impl_->backend->setNaniteAssets(naniteAssets, naniteAssetCount);
    { std::fprintf(stderr, "[renderer-create] calling backend->init sceneMode=%d pulling=%d model=%s\n", (int)sceneMode, (int)pullingMode, modelFile ? modelFile : "<null>"); fflush(stderr); }
    if (!r->impl_->backend->init(nativeWindow, extent, enableDebugLayer, modelFile,
                                 clusterMode, cullMode, frustumCull, dagMode, skinMode,
                                 hizMode, sceneMode, visbufMode, pullingMode, rtMode,
                                 shadowMode, referenceMode, probeMode, clusterBlas,
                                 waterEnable, restirMode, probeAdaptiveMode, rmluiMode,
                                 r->impl_->error)) {
        { nl::core::log::errorCh("renderer", "backend->init failed: ", r->impl_->error); std::fprintf(stderr, "[renderer-create] backend->init FAILED\n"); fflush(stderr); }
        r->impl_->backend.reset();
        if (r->impl_->error.empty()) r->impl_->error = "backend init failed";
        return r;
    }
    { std::fprintf(stderr, "[renderer-create] backend->init OK\n"); fflush(stderr); }
    // M-IBL0：--env 环境光链（scene init 成功后灌；失败仅日志降级直光路径）。
    if (envFile && *envFile)
        r->impl_->backend->setEnvFile(envFile);
    r->impl_->info = r->impl_->backend->info();
    return r;
}

bool Renderer::valid() const { return impl_ && impl_->backend != nullptr; }
void Renderer::dumpEnvDebug() { if (impl_ && impl_->backend) impl_->backend->dumpEnvDebug(); }
void Renderer::setTonemap(int mode, float exposure) { if (impl_ && impl_->backend) impl_->backend->setTonemap(mode, exposure); }
void Renderer::setEnvBackgroundVisible(bool visible) { if (impl_ && impl_->backend) impl_->backend->setEnvBackgroundVisible(visible); }
void Renderer::setWaterEnable(bool on) { if (impl_ && impl_->backend) impl_->backend->setWaterEnable(on); }
void Renderer::setEnvRotation(float degrees) { if (impl_ && impl_->backend) impl_->backend->setEnvRotation(degrees); }
const std::string& Renderer::lastError() const { return impl_->error; }
const DeviceInfo& Renderer::info() const { return impl_->info; }
Extent Renderer::extent() const {
    return impl_->backend ? impl_->backend->extent() : Extent{};
}

void Renderer::resize(Extent extent) {
    if (impl_->backend) impl_->backend->resize(extent);
}

bool Renderer::renderFrame(ClearColor color, const FrameParams& frame,
                           const char* screenshotPath, HudFrame* hud, RmlUiFrame* rml,
                           Sprite2DFrame* sprite2d) {
    if (!impl_->backend) return false;
    // M9.0：把当帧清屏色带给 Scene（--mode shadow 的空像素写进 rtTarget_，
    // 与 psMatResolve 的 discard 等价）。只做一次 POD 浅拷贝，绝不整块 memcpy
    // 进 cbuffer（§2.15）；debugLineData 指针仍归调用方所有。
    FrameParams resolved = frame;
    resolved.clearColor[0] = color.r;
    resolved.clearColor[1] = color.g;
    resolved.clearColor[2] = color.b;
    resolved.clearColor[3] = color.a;
    bool ok = false;
    {
        NL_PROFILE_ZONE("backend.renderFrame");   // M-TR0：renderer 帧提交关键段
        ok = impl_->backend->renderFrame(color, resolved, screenshotPath, hud, rml,
                                         sprite2d, impl_->error);
    }
    // M4.1：剔除统计（visibleClusters）由 backend 每帧 poll 后更新，回拷进
    // Renderer 缓存的 DeviceInfo，viewer 的 const 引用才能看到最新值。
    if (ok) impl_->info = impl_->backend->info();
    return ok;
}

int Renderer::drainMessages() {
    return impl_->backend ? impl_->backend->drainMessages() : 0;
}

// ---- M-UI0：UiSink 落点转发（backend 未启用/未注入时恒失败码，Bindings 回 rc）----

int Renderer::rmlLoadDocument(const char* path) {
    return impl_->backend ? impl_->backend->rmlLoadDocument(path) : 0;
}
bool Renderer::rmlCloseDocument(int handle) {
    return impl_->backend && impl_->backend->rmlCloseDocument(handle);
}
bool Renderer::rmlShowDocument(int handle, bool show) {
    return impl_->backend && impl_->backend->rmlShowDocument(handle, show);
}
bool Renderer::rmlLoadFontFace(const char* path) {
    return impl_->backend && impl_->backend->rmlLoadFontFace(path);
}
bool Renderer::rmlElementSetText(int handle, const char* elId, const char* text) {
    return impl_->backend && impl_->backend->rmlElementSetText(handle, elId, text);
}
bool Renderer::rmlElementGetText(int handle, const char* elId, const char** outText) {
    return impl_->backend && impl_->backend->rmlElementGetText(handle, elId, outText);
}

// ---- M-SP1-d：sprite atlas <-> RmlUi 共享通道（backend 转发；未启用恒失败）----

bool Renderer::rmlRegisterExternalTexture(std::uintptr_t key, nvrhi::ITexture* tex) {
    return impl_->backend && impl_->backend->rmlRegisterExternalTexture(key, tex);
}
nvrhi::ITexture* Renderer::spriteAtlasTexture(std::uint32_t textureId) {
    return impl_->backend ? impl_->backend->spriteAtlasTexture(textureId) : nullptr;
}

bool Renderer::setLodLevel(int level) {
    if (!impl_->backend) return false;
    if (!impl_->backend->setLodLevel(level, impl_->error)) return false;
    impl_->info = impl_->backend->info();   // 三角形数 / 层号 / maxError 随层更新
    return true;
}

int Renderer::lodLevel() const { return impl_->info.lodLevel; }
int Renderer::lodLevelCount() const { return impl_->info.lodLevelCount; }

// M3.2：dag-top 组原子下钻。组数可下钻范围与状态同步都收在 backend 里。
bool Renderer::setDagCut(int group) {
    if (!impl_->backend) return false;
    if (!impl_->backend->setDagCut(group, impl_->error)) return false;
    impl_->info = impl_->backend->info();   // 三角形数 / 下钻状态随 cut 更新
    return true;
}

int Renderer::dagGroupCount() const { return impl_->info.dagGroupCount; }

// M-E1b.0：ECS 场景加载。转发 backend 的 loadEcsScene（scene_.initScene），
// 成功后 info() 回拷——modelName/triangleCount/instanceCount/assetSphere 随场景更新
//（照 setLodLevel 的写法），viewer 的 const 引用才能看到最新值。
bool Renderer::loadEcsScene(const SceneObjectDesc* objects, std::uint32_t objectCount,
                            const SceneLightDesc* lights, std::uint32_t lightCount,
                            float ambient, const char* sceneName) {
    if (!impl_->backend) return false;
    if (!impl_->backend->loadEcsScene(objects, objectCount, lights, lightCount,
                                      ambient, sceneName, impl_->error)) return false;
    impl_->info = impl_->backend->info();
    return true;
}

// M-E1b.5 渲染用例：转发 backend 的 updateEcsObjects（每帧实例数据刷新）。
bool Renderer::updateEcsObjects(const SceneObjectDesc* objects, std::uint32_t objectCount) {
    if (!impl_->backend) return false;
    std::string err;
    if (!impl_->backend->updateEcsObjects(objects, objectCount, err)) {
        impl_->error = err;
        return false;
    }
    return true;
}

// M-E7（Q-E7-1 拍板 A）：转发 backend 的 updateEcsLights（灯缓冲按需更新）。
bool Renderer::updateEcsLights(const SceneLightDesc* lights, std::uint32_t lightCount,
                               float ambient) {
    if (!impl_->backend) return false;
    std::string err;
    if (!impl_->backend->updateEcsLights(lights, lightCount, ambient, err)) {
        impl_->error = err;
        return false;
    }
    return true;
}

// M-ASG1 §1：ECS 逐实例属性表上传（per-object shading mode / 光照组）。
bool Renderer::setEcsObjectAttrs(const std::vector<std::uint32_t>& attrs) {
    if (!impl_->backend) return false;
    std::string err;
    if (!impl_->backend->setEcsObjectAttrs(attrs, err)) {
        impl_->error = err;
        return false;
    }
    return true;
}

// M-ASG1 §1：glTF 逐 prim 着色模式覆盖（下标 = prim 批次序，0 = 跟随全局）。
void Renderer::setPrimShadingModes(const std::vector<std::uint32_t>& modes) {
    if (!impl_->backend) return;
    impl_->backend->setPrimShadingModes(modes);
}

// M-PT1：.nfx v1 加载端。转发 backend 的 scene_.loadParticlesNfx（NFX1 JSON →
// 粒子模拟参数面，运行时零 Effekseer 依赖）。失败原因进 lastError()。
bool Renderer::loadParticlesNfx(const char* path) {
    if (!impl_->backend) return false;
    std::string err;
    if (!impl_->backend->loadParticlesNfx(path, err)) {
        impl_->error = err;
        return false;
    }
    impl_->info = impl_->backend->info();
    return true;
}

// M-TOOL1：编辑器粒子调参 RPC 三件套（转发 backend；失败原因进 lastError()）。
bool Renderer::particlesSetParamsJson(const char* jsonText) {
    if (!impl_->backend) return false;
    std::string err;
    if (!impl_->backend->particlesSetParamsJson(jsonText, err)) {
        impl_->error = err;
        return false;
    }
    return true;
}

bool Renderer::particlesGetStateJson(std::string& outJson) const {
    if (!impl_->backend) return false;
    std::string err;
    return impl_->backend->particlesGetStateJson(outJson, err);
}

bool Renderer::particlesSaveNfx(const char* path) {
    if (!impl_->backend) return false;
    std::string err;
    if (!impl_->backend->particlesSaveNfx(path, err)) {
        impl_->error = err;
        return false;
    }
    return true;
}

// M10.3：--compare 参考图加载端（Q14-2）。转发 backend 的 scene_.loadCompareImage；
// 失败原因进 lastError()，画面保持全 live。
bool Renderer::loadCompareImage(const char* path) {
    if (!impl_->backend) return false;
    std::string err;
    if (!impl_->backend->loadCompareImage(path, err)) {
        impl_->error = err;
        return false;
    }
    return true;
}

// M-RG1：--ktx2 加载端。转发 backend 的 scene_.loadKtx2Image；
// KTX2 解析失败 / BC7 纹理创建失败都进 lastError()，画面保持全 live。
bool Renderer::loadKtx2Image(const char* path) {
    if (!impl_->backend) return false;
    std::string err;
    if (!impl_->backend->loadKtx2Image(path, err)) {
        impl_->error = err;
        return false;
    }
    return true;
}

} // namespace nl::renderer
