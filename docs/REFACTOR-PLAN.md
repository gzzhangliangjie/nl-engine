# REFACTOR-PLAN — scene.cpp / viewer 拆分与功能裁剪宏（M-RF0~2，2026-11-27 立项挂账）

> 状态：**M-RF0/1/2/3 已全部收官（2026-12-01/02）**——权威收口在文末「排期总闸」与
> `docs/MILESTONES.md` RF 节（tag `rf0`/`rf1`/`rf2-de`/`rf2-gi`/`rf2-rt`/`rf3s1`/`rf3s2`）。
> ⚠ 原文「已拍板待开工」是 2026-11-27 立项快照，**2026-12-04 修正**：状态判断一律以文末排期总闸
> + MILESTONES + git tag 为准，不许引用本段旧描述（2026-12-04 specular 轮因此误判，详 `DEV-PITFALLS.md` §8）。
> 立项背景（保留）：用户 2026-11-27「这必须得做 不然积重难返」+ 排期确认「先记一下」；
> **2026-11-28 二轮拍板**：排期更新 + M-RF3 shader 拆分立项。
> 前置硬闸：**已解除（2026-11-30）**——M-IBL 补收口完成：tag `ibl-done` + MILESTONES
> 三节四栏（M-IBL0 / M-IBL2 / M-CS0）+ 双后端全量总闸绿（685/687 + 并发假失败串行复验全绿）
> + `server.py --check` 退出 0；工作区 mesh_io +56 行在途改动随 `aef30012` 清理轮确认收编。
> 下一步 = **M-EFF3**（`docs/efficiency/EFF3-BUILD-SPEED-PLAN.md`，ninja 1.12.1 已落位）。
> 编号：M-SC0~11 已被 script 轨道占用，本轨用 **M-RF0/1/2/3**；开工时 `wt_pool claim --track refactor`。

---

## 背景（2026-11-27 用户发起）

`renderer/src/scene.cpp` 16367 行 + `scene.hpp` 2142 行，Scene 类被当成所有渲染子系统的
聚合根，历次里程碑只加不还债：~20 个子系统的 init/ensure/draw/shutdown 全家桶糊在一个 TU，
`draw()` 单函数 ~1300 行（M-NL1 点光源投影等 80+ 行内联数学块直接贴在编排里）。
三处参考口径（本轮已实读核对）：bevy_pbr 33 个模块目录（ssao/ssr/meshlet/light_probe 各自独立）、
Carrot render/ 按职责拆文件（GBuffer/ClusterManager/Composer…）、UE Renderer/Private 285 个文件。
结论：上帝对象反模式，按子系统拆文件是正解。

## 现状盘点（wc -l，不含 thirdparty）

| 档 | 文件 | 行数 | 处置 |
|---|---|---|---|
| T0 | renderer/src/scene.cpp | 16367 | **M-RF0 拆分** |
| T0 | renderer/src/scene.cpp | 16367 | **M-FT3 补记（2026-12-01）：拆分时 gate 随子系统走**——`draw()` 头部集中 gate 段（M-FT1）、`shouldXxx` 集中裁决函数（M-FT2 shouldCityGi 先例）与各开关消费点属同一子系统文件，拆分不得把 gate 留在编排文件而消费面散落（FEATURE-TOGGLES-PLAN §5 M-FT3 拍板口径） |
| T0 | viewer/main.cpp | 8143 | **M-RF1 拆分**（runNormal ~2500 行 / runScene ~1800 行 / Options ~250 行 / EditorEmbed / RPC 群全糊一起） |
| T0 | renderer/src/scene.hpp | 2142 | 随 M-RF0 联动（成员块注整理，不硬拆头） |
| T1 | modules/*-tools main.cpp（nanite 4348 / phys 3373 / nav 2515 / city 2447 / script 1801…） | — | **挂账不动**：独立 CLI 单文件是刻意的，无冲突面；长出子命令族再拆 |
| 合理 | renderer/src/ltc_lut_data.hpp 4120（生成数据表）/ core physics 1939 / nav 1664（vendored 薄封装）/ model.slang 1291 | — | 不拆 |

## M-RF0 — scene.cpp 按子系统拆文件

类不拆（scene.hpp 基本不动），纯机械搬移，目标零像素零行为变化：

| 新文件 | 内容（scene.cpp 行号段，当前 HEAD 口径） | 约行数 |
|---|---|---|
| scene_meshlet.cpp | 簇/DAG/Hi-Z/visbuf/nmesh 上传（L820~2830 + 9078~9462 上传段） | ~3200 |
| scene_gi.cpp | probe/cityGi/ReSTir/cache/irradiance/SSR/GTAO（L6015~8970 + 9330 起 GTAO） | ~3400 |
| scene_raytrace.cpp | BLAS/TLAS/RayQuery/drawRt/RT 呈现链（L2836~4960 RT 段） | ~2000 |
| scene_shadow.cpp | shadow/VSM/阴影变换 static 族（L4185 shadow + L10826~11900） | ~1600 |
| scene_postfx.cpp | tonemap/bloom/godRays/呈现（L3698~4180 + bloom/god 段） | ~700 |
| scene_particles.cpp | Particles + DebugLines（独立类，L14583~15650） | ~1100 |
| scene_demo.cpp | reference/compare/mirror/PIP（L4967~6010） | ~1000 |
| scene.cpp（留） | ensureToonRamp/ensureEnv(IBL0)/init/initSkin/initScene/updateObjects/`draw()` 编排/ensurePipelines/热重载/shutdown | ~3000 |

行号段为立项时快照，M-IBL0 合入后以实际内容为准重新核对，机械执行不照抄本表。

**收口后落码归属补记（2026-12-04，specular 轮踩坑）**：
- 收口实测：scene.cpp 18650→~5031 行，七个子系统 TU 已独立；**但「模型材质域」没有独立 TU**——
  `rebuildModelBindingSets` / `initSkin` / 材质 CB 写入（`lc.sheenP` / `lc.ccP` 等）仍留 scene.cpp 编排层。
  这是 RF0 留下的欠账，**不是「可以往 scene.cpp 继续堆材质代码」的许可**。
- **新参数落码规则**：落码前先 `grep -rln <目标函数> renderer/src/*.cpp` 确认函数当前所在 TU，
  禁止按本表立项快照猜落点——本表只记「当时拆到哪里」，不记「现在代码在哪」。
- 2026-12-04 事故：KHR_materials_specular 轮未做此核对，直接往 scene.cpp / mesh_io 加了 ~100 行
  （CB 208→224B / t14/t15 绑定），被用户当场拦下并全量 `git checkout` 回退。教训同步
  `docs/DEV-PITFALLS.md` §8 与 `.workbuddy/memory/MEMORY.md`。

**工程约束**：
- CMake 加源文件（renderer/CMakeLists.txt）；匿名 namespace static 函数随其唯一消费者走，
  跨文件共用的去 static 化（预计：shadowTransform 族归 shadow、mip 族归 scene.cpp 主体）。
- 改 scene.hpp 后必须删受影响 obj 强制重编（SUPPRESS_REGENERATION 树 nmake 头依赖追踪失效，
  M-TOOL0 踩坑④；被杀 cl 留 0 字节 obj 先删，M-TOOL1 踩坑②）。
- `draw()` 编排内联块**本轮只做文件搬移，不顺手提函数**（范围冻结，提取函数另挂 M-RF3 候选）。

**回归口径**：`--only` 抽 2~3 卡双后端 bytes 逐字节零漂（建议 nanite 城 + s8.3 mirror + GI 卡各一）；
全量总闸只在收口 tag 时跑一次；`server.py --check` 退出 0。

## M-RF1 — viewer/main.cpp 拆文件

同思路：`options.cpp`（旗标解析）/ `selftest.cpp` / `mode_normal.cpp`（runNormal）/
`mode_scene.cpp`（runScene）/ `editor_embed.cpp` / `rpc_handlers.cpp`，main.cpp 只留模式分派。
回归口径同 M-RF0。**排在 M-RF0 之后**（验证拆分方法论后再复制到 viewer）。

## M-RF2 — 文件级功能裁剪宏（2026-12-02 DE 刀 ✅：NL_WITH_DEMO 三处参考实读定口径——UE = UBT 注入 WITH_* + 宏间一致性硬闸、bevy = Cargo feature gate、Carrot 无对应物；默认全 ON 测试态零漂）

**DE 刀（演示杂项族）已落地**：`NL_WITH_DEMO`（默认 ON，UE 口径宏恒显式定义 = $<BOOL> genex）——scene_demo.cpp 整 TU 条件源 + `_ENTRIES_RT` 摘 psRefPresent/psCompare/psMirror + `_ENTRIES_DIRECT` 摘 csReference/csReferenceGI/csPathTrace + `_SM66` 同步摘三行 + kArtifacts/kSlangRows 同宏同集合 + 接缝 ifdef（scene.cpp 编排/shutdown、backends×2 init 分支+facade stub+graph 拓扑重接、meshlet 热更纹理账本）；scene.hpp 成员句柄**保留不 gate**（空句柄零成本）。范围勘误（实读）：vs/psRtPresent = T0 主链骨架（scene_postfx initRtPresent + 主光栅 blit/tonemap 共用）**不可裁**——reference present 骨架连带问题以「保留骨架、裁 psRefPresent」落地。验收：ON 双后端 BUILD+selftest 29/29 + s8.3 mirror 卡 2/2 bytes；OFF（-DNL_WITH_DEMO=OFF，经 build-m0.2.bat 新增 NL_CMAKE_EXTRA 透传）BUILD+selftest 绿、产物 224 vs ON 236（Δ12=6 入口×2 精确吻合）、scene_demo 零编译；OFF 下 --mode reference/--compare/--ktx2 显式报错。**GI 刀（NL_WITH_GI）✅ 2026-12-02**（用户拍板 C 折衷拆分）：scene_gi.cpp 4449 行按域二分——候选名单块（probe/城市 GI/ReSTir/世界缓存/filter 三层 ≈3100 行）纯搬移切出 **scene_probe.cpp**（tools/rf2_gi_split.py 锚断言手术）；resolve 工具三件（addResolveLayoutItems/addResolveSetItems/writeWaterConstants）搬 scene_shadow.cpp（主链/参考链消费，不进裁剪面）；SSR/GTAO/froxel 留 scene_gi.cpp（1297 行，游戏③能力保留）。门控同 DE 口径：NL_WITH_GI（默认 ON）+ 八 shader 源整源跳过（probe/probe_trace/probe_gather/restir/world_cache/filter_temporal/filter_spatial/velocity——city_velocity 属 GIV 域不裁）+ SM66 四行条件化 + kArtifacts 五块 #if + 接缝 ifdef（scene.cpp 编排 probe_ 块/runCityGi/ensureCityGi、backends×2 init 三分支显式报错 + poll 两行）。验收：搬移后三卡（s10-place/s11-update/giv-m2b）bytes 零漂；ON 双后端+selftest；OFF 产物 **188/188 vs ON 236/236（Δ48 = GI 域 24 入口×双目标精确吻合）**；OFF 下 probe/restir 模式显式报错。**RT 刀（NL_WITH_RT_DEBUG）✅ 2026-12-02**：零 C++ 接缝刀——rt.cs + tlas_probe.cs 两入口随宏摘除（vs/psRtPresent 主链骨架保留；tlas_probe 整源跳、rt 源摘 csRt 行），OFF 下 --mode rt/--tlas-probe 走既有 blob 读取失败 = 显式报错。OFF 产物 **232/232 vs ON 236/236（Δ4 精确）**，s8-tlas 卡 bytes 零漂。**M-RF2 整轨 ✅ 收官**（DE `rf2-de` + GI `rf2-gi` + RT `rf2-rt` 三刀；三张宏 NL_WITH_DEMO/NL_WITH_GI/NL_WITH_RT_DEBUG 恒显式定义 1/0；测试态恒全开回归零改动；裁剪组合定位游戏③瘦身产物/无 RT 硬件适配）。

前提：M-RF0/1 落地后，每个子系统已聚拢为独立 TU，宏 = 每文件一个 `#ifdef` + CMake 条件源列表，
**不碰任何函数内部**（函数内撒 ifdef 会把大文件搞得更难读，且 t6/t7 槽位、kArtifacts 自检注册、
热更账本 17 stem 是全开假设下的耦合面）。
- **测试态恒全开配置**，回归纪律原封不动（全量 exe × 旗标组合，字节级基线照旧）；
  裁剪组合不进回归总闸，定位是给游戏③出瘦身产物/无 RT 硬件适配。
- 候选裁剪域：GI/ReSTir/cache、RT 调试链、演示杂项（mirror/PIP/reference/compare）。
- 运行时旗标机制本身保留不动（健康，与回归绑死），本里程碑只加编译期裁剪维度。

## M-RF3 — 核心 shader 拆分（2026-11-28 二轮拍板新增，方案 A；**2026-12-01 整轨 ✅ 收官**：stage 1 model.slang 2033→614 行（pbr_shade 952 + scene_shade 478 下沉，双后端 30/30 产物逐字节一致，tag `rf3s1` @ `13126619`）+ stage 2 direct.slang 924→~430 / ssr.slang 672→~270（direct_shade/direct_ref/ssr_march/ssr_water 下沉 + 共享段提取，像素级闸拍板 A，tag `rf3s2` @ `53e84c5a`）——三大巨石全部拆完）

对象：`renderer/shaders/` 三大巨石——model.slang **1623 行/15 入口**、direct.slang **924 行**、
ssr.slang **672 行**。目标 = **可维护性**（编译非瓶颈：slangc 单入口实测 0.4~0.5s，
model 全 30 产物 ≈15 秒，2026-11-28 实测）。

**拍板 = 方案 A（下沉 slangh 函数库）**：入口文件只留 IO struct + 入口函数（目标 <300 行），
函数按域下沉新 slangh 函数库（pbr_shade / outline / visbuf_direct 等）；现有 6 个 slangh
（gbuffer/water/visbuf/sky/vsm/octahedral common）已是该形态雏形。与 bevy pbr_functions
分层（入口 pbr.wesl 仅 114 行）、UE `.ush` 三层（Common → feature 公共层 → pass 私有）同构。
否决：B（Slang `import` 模块化——涉 SHADER-CONVENTIONS 扩条款 + slangc CLI 模块缓存隐雷），
C（按链路拆多 .slang——产物 stem 变化波及面大一个量级）。

**零波及约束**：产物名 `<stem>.<entry>.{spv,dxil}` 一个不变 → CMake 入口表 / scene.cpp
加载点 / EFF1 热更账本 / kArtifacts 自检 / cases.json 基线**全部零改动**。
验收 = 双后端 `--only` 抽卡 bytes 零漂（编译结果不变）。
与 M-RF0 正交（不碰 C++），可穿插排期。原预留 M-RF3「draw() 内联块提函数」候选顺延
**M-RF4**（仍未立项）。

**stage 2 验收闸拍板（2026-12-01，用户拍板 A）**：stage 2（direct/ssr）引入**共享段提取**
（traceShadowRay ×5 / cosineHemiDir ×3 / prologue ×5 等重复段单源化），实证产物级逐字节
一致不可达（14 产物 × 双后端漂移；[ForceInline] 实验排除内联决策因素；纯搬移未触碰的
10 产物始终零漂 → 漂移严格归因提取改 SSA 调度序）。拍板 = **闸改像素级**：以
`regression.py` 基线 PNG bytes 零漂为准（s9-shadow / water-t3 / ptr-m0 / s15-vsm /
ref-m0 / s10-place + 全量总闸）。**stage 1 口径（产物逐字节）只对纯搬移成立；后续
RF3 轮次含提取时一律走像素级闸**。产物二进制漂移双后端模式一致、与语义无关，不挂
UE-DIFFS（非 UE 口径偏离）。

## 排期总闸（2026-11-28 二轮拍板更新；2026-11-30 批 1 执行后进度标记）

M-IBL 补收口 ✅（tag `ibl-done` @ `00afbdf7`，2026-11-30）
→ M-EFF3 编译提速 ✅（tag `efficiency-m3` @ `629b8347`，2026-11-30：Ninja 5.4~5.9×，详 `docs/efficiency/EFF3-BUILD-SPEED-PLAN.md` §6）
→ M-FT0~3 渲染特性开关层 ✅（tag `ft-m0`~`ft-m3`，2026-12-01 收官，详 `docs/FEATURE-TOGGLES-PLAN.md`）
→ M-RF0（scene.cpp）✅（tag `rf0`，2026-12-01：18650→~5000 行七 TU + scene_internal.hpp 共用 helper，详 MILESTONES RF 节）
→ M-RF1（viewer）✅（tag `rf1`，2026-12-01：main.cpp 8614→544 行 + 六 TU + viewer_internal.hpp，工具链 tools/rf1_split.py+rf1_postfix.py，详 MILESTONES RF 节）→
M-RF3（shader 拆分）**✅ 整轨收官 2026-12-01**（stage 1 model.slang 2033→614：pbr_shade 952 + scene_shade 478 下沉，双后端 30/30 产物逐字节一致，tag `rf3s1` @ `13126619`；stage 2 ✅ 2026-12-01：direct 924→~430 direct_shade + direct_ref 下沉、ssr 672→~270 ssr_march + ssr_water 下沉，验收闸经拍板改像素级详 §M-RF3 stage 2 拍板记录，tag `rf3s2` @ `53e84c5a`）→ **EFF1 验收收尾 ✅ 2026-12-01**（tag `efficiency-m1`：总闸散点串行 12/12 全绿 + ctest 192/192×2 + sky_bg 正向热更双后端 + 失败保旧；详 MILESTONES EFF1 验收收尾节）
→ M-RF2（宏）。EFF2 blink spike 暂缓，RF 收官后重评（EFF2 §6 已补拍板记录）。
收口按主线口径：annotated tag + MILESTONES.md 四栏 + 全量总闸 + server --check；
每步收口后在本文件勾销对应节。COLORSPACE 线插入位见 `docs/COLORSPACE-PLAN.md` §6
（M-CS0 已随 ibl-done 落地；M-CS1 排 M-IBL 补收口后=已解锁，与 M-FT 有 model.slang 文件重叠不并行）。
