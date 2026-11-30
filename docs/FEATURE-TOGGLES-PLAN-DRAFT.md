# FEATURE-TOGGLES-PLAN-DRAFT — 渲染特性开关化（草案，2026-11-28 调研立项）

> 状态：**草案待拍板**。来源 = 用户 2026-11-28 指令「review 当前已有的渲染特性，看下能不能做到逻辑隔离，通过开关控制开启关闭，先制定开发计划」。
> **已转正（2026-11-28 用户拍板「按建议来」，Q1~Q4 全清）→ 正式计划 `docs/FEATURE-TOGGLES-PLAN.md`；本文件保留作调研存档，后续更新只在正式计划。**
> 本轮**纯调研零落码**：未碰在途 M-IBL2 工作区、未动 kStage（S8.3）、未提交、未 tag。
> **待拍板 Q1~Q4 见 §7**；拍板后本文件转正为正式 PLAN（编号按拍板定），并登记 MILESTONES 台账与 ROADMAP 穿插项表。

---

## §1 三处参考实读结论（决策前置铁律，2026-11-28 定向实读）

| 引擎 | 机制（关键文件） | 本项目取舍 |
|---|---|---|
| **Carrot**（节奏参照） | 无 cvar 系统；开关三层 = 启动 `Configuration.h` + 硬件 `Capabilities` + **`Pass::setCondition` 每帧求值、CPU 侧整 pass 跳过**（`render/RenderPass.h:214-218`，唯一用例 `VisibilityBuffer.cpp:147` 调试图）；shader 变体 = 「一对源文件 + define + include 公共代码」（`forward-raytracing/noraytracing.fragment.glsl`）+ CPU 按名选管线（`LightingPasses.cpp:356-366`） | pass 级整跳是通例 ✓；变体文件对不取——Slang 双后端产物矩阵（30 入口 × spv/dxil）会翻倍爆炸 |
| **bevy**（同代实证） | 组件 → extract/prepare → **ViewKey 位 → shader defs 条件编译特化**（`bevy_pbr/src/ssr/mod.rs`、`render/mesh.rs:3674-3743`、`mesh_view_bindings.rs`）；四层短路（extract 不产组件 → prepare 不特化/不绑 → ViewQuery 不匹配整系统跳过 → pipeline 未就绪兜底）；**经验法则：「存在性影响绑定布局→特化；开着时的调参→uniform 运行时分支」**（`ssr/raymarch.wesl:216`） | uniform 分支与我们 tcb/g_options 槽位做法同构，印证 ✓；排列组合特化矩阵不取 |
| **UE5**（工业终态） | `r.*` cvar + **`ShouldRenderXXX` 纯函数**（聚合 cvar + ShowFlags + 场景内容派生标志 `Num()>0` + View 位域 `bHasSingleLayerWaterMaterial`）→ **帧首 `CommitFinalPipelineState`/`CommitIndirectLightingState` 一次裁决成 `FPerViewPipelineState` 枚举，整帧只读不重查**（`DeferredShadingRenderer.cpp:1393-1401`）→ 编排处 `if` 跳过；shader permutation 与 CPU skip 判据同源（`FogRendering.cpp:588`）；**未开启时 uniform 字段清零保字节**（`VolumetricFog.cpp:1465-1472`） | **全套取思路**：cvar + ShouldRender 集中裁决 + 场景派生标志 + uniform 清零保形——与本项目「缺省关 = bytes 保形」既定模式同构 |

**三处共性规律**（逻辑隔离的定义式）：
1. 开关决策集中在**帧编排层 CPU 侧一次求值**，pass 级 = 整跳，不散布在子系统内部；
2. 「用户开关」与「场景内容派生标志」（场景里没有水/雾/GI 输入就根本不开）分离，用 `ShouldRenderXXX` 式纯函数聚合；
3. shader 级细分：调参 → GPU uniform 分支；影响代码形态/绑定 → 编译期（归 M-RF2，本线不碰）。

## §2 本项目历史约定（本计划不与之冲突）

1. **ROADMAP 验收心法原文**：「每一阶段都要能单独关掉这一层并看到画面退化；没法关掉验证 = 耦合太深」——本线把这条验收哲学升级为系统能力。
2. **REFACTOR-PLAN M-RF2 已拍板**：「运行时旗标机制本身保留不动（健康，与回归绑死），本里程碑只加编译期裁剪维度」→ **本线只做运行时层；编译期裁剪仍归 RF2，测试恒全开纪律不变**。
3. **FrameParams 唯一消费面** + 「缺省关 = bytes 保形」历次先例（M-NL0 bloom×0 IEEE 恒等 / M-NL1 / M-WEA2 雾关 T≡1 / M-WAT waterNo* 旗标）。
4. **console CVar 内核已 merge**（M-C0~C3，`core/include/nl/core/console.hpp`）：Bool/Int/Float/String + setOnChanged + cvar.list/cvar.set/installBuiltins；viewer 侧 `light.*` 反射胶水先例（`viewer/main.cpp:1342` 起，cvar→FrameParams dirty 覆写）+ `--console-exec` 启动按序执行（`main.cpp:515/1080`）。
5. **viewer parseArgs C1061 压线**（137 个 `--`旗标分支、链深 184 即挂，MEMORY.md 2026-11-28 实证）：**新开关禁进 CLI 链**，一律走 `--console-exec "r.xxx 0"` 前置执行。
6. **架构不变量**：图形符号只在 renderer/；console 在 core/ 且零图形符号——renderer 侧注册 `r.*` cvar 不越界（core 是公共底座）。

## §3 现有渲染特性盘点（开关现状）

| 域 | 特性 | 现开关 | 隔离定性 |
|---|---|---|---|
| 几何/Nanite | Hi-Z 遮挡 / DAG 遍历 / 剔除链 / mesh shader 分支 / fallback | `hizEnable`（缺省 true）/ `--mode` / `cutThresholdPx` / `cullBack` | 模式级互斥；Hi-Z 是验收心法唯一已落实点 |
| 着色 | shading 枚举 / toon / 描边 / 蒙皮 | `--shading`（含 diag1..3 诊断通道）/ toon 参数族 | shader 分支开关先例健康（diag 通道是样板） |
| 阴影 | 经典 shadow map / 硬件 PCF / VSM | `vsm`（缺省关）/ `shadowHw` | pass 级可跳，旗标已通 FrameParams |
| 材质扩展 | clearcoat/sheen/transmission/volume/iridescence/anisotropy | **无全局开关**（资产因子驱动，因子=0 恒等） | 纠缠最浅：因子恒等天然可关 |
| **IBL** | PMREM cube atlas 全链（GGX/lambert/BRDF LUT） | **无任何开关，资源就绪即恒接** | ⚠ 需补（M-IBL0~2 后的最大无开关项） |
| GI 族 | 城市 GI / 时空滤波×3 / 世界缓存 / ReSTIR / SSR / GTAO / froxel 体积雾+光柱 | CLI 缺省关全套 | pass 级可跳；**接线点散布**（froxel 五接线点、`if (probe_ && (cacheViz||bounce||restir))` 复合 gate） |
| RT | rt 调试链 / TLAS probe / path tracer / reference | `--mode rt` / `pathTrace` / `refFrames` | 模式级互斥，干净 |
| 后处理 | bloom / god rays / tonemap / mirror(RTT) / PIP | `bloomEnable` / `godraysEnable`（均缺省关）/ `setTonemap` / `mirrorEnable` / `pipEnable` | pass 级可跳，旗标齐 |
| 场景元素 | 水体 / 天气 / 粒子 / sky-bg / facade fade | `waterNo*` 三验收旗标 / `--weather-seed` / `particles` | waterNo* 是「验收用反向旗标」，语义需对齐成正开关 |
| 调试 | visbuf 调试图 / debugLines / HUD / compare / dump-env / pass-timing | 各自旗标 | 已开关化 |

**结论：可以做到，大半已到 70%**。FrameParams 唯一消费面 + console CVar 内核 + bytes 保形先例 + diag/shading 分支样板全部现成。缺的是三件事：① 渲染特性没有统一注册的开关层（console 里 0 个 `r.*`，全靠 137 个 CLI 旗标且链压极限）；② 无开关特性补齐（IBL 最典型）；③ gate 散布在 `Scene::draw()`（~1300 行单函数，godrays 光源挑选等特性块内联）——这正是 M-RF0 要拆的，与开关化正交。

## §4 三层开关模型（与三处参考对齐）

| 层 | 机制 | 覆盖 | 归属 |
|---|---|---|---|
| **L1 pass 级** | CPU 整 pass 跳过（UE `if (ShouldRenderXXX)` / Carrot `setCondition` 同款） | bloom/godrays/ssr/gtao/froxel/cityGi/filter×3/vsm/shadow/mirror/pip/particles… | 本线 M-FT1 |
| **L2 shader 内部** | GPU uniform 分支（tcb/g_options 槽位），关闭 = 字段清零保形（UE VolumetricFog 先例） | IBL 强度、材质扩展因子、toon 参数、天气参数（大多已存在） | 本线 M-FT2 |
| **L3 编译期** | 文件级 `#ifdef` + CMake 条件源列表 | 瘦身产物/无 RT 适配 | **M-RF2（已拍板，本线不碰）** |

## §5 开发计划草案（编号与排期按 §7 Q1 拍板）

| 里程碑 | 内容 | 改动面 | 验收判据 |
|---|---|---|---|
| **M-FT0 开关注册层** | renderer 侧注册 `r.*` CVar 族（Bool 起步），缺省值 = FrameParams 现缺省；cvar→FrameParams **每帧同步胶水**（复用 M-E7 反射胶水先例 dirty 语义）——FrameParams 仍是唯一权威消费面，**Scene 一行不碰** | viewer 胶水 + 新注册单元；CLI 零新增分支 | 缺省态 `--only` 抽 2~3 卡 bytes 零漂；`--console-exec "cvar.set r.bloom 0"` 运行中实关 bloom 截图 |
| **M-FT1 pass 级开关第一批** | 存量旗标接 cvar（bloom/godrays/ssr/gtao/froxel×4/cityGi/filter×3/vsm/hiz/mirror/pip/particles，范围按 §7 Q3 拍板）；**每个开关定义「关 = 清历史/清中间态」语义**（时域链关掉必须单帧清 history，gi-vol validHistory 先例） | draw() 编排顶部加集中 gate 段（不搬既有代码） | 每开关 ON/OFF pair 用例（展示台对照卡）；关态 = 等价「无此特性」基线 |
| **M-FT2 无开关特性补齐** | `r.ibl`（0 = 环境光退缺省常数，取舍按 §7 Q4）、water/weather/skyBg/toon 接线；`r.all` 群控命令；场景内容派生标志收拢成 `ShouldRenderXXX` 式集中表（城市 TLAS 不存在就不跑 cityGi 等，部分已有） | model.slang/env.slang 少量分支 + 胶水 | IBL 关 = 环境光常数退化的可见对照；组合冒烟（scene 态 × 特性矩阵抽样） |
| **M-FT3 固化与 RF 衔接** | gate 集中点写进 SHADER-CONVENTIONS；REFACTOR-PLAN 补记「RF0 拆文件时 gate 随子系统走」；TOOLS-GUIDE 归档 | 文档 + cases.json 卡 | 四项收口自查 + 全量总闸一次 |

## §6 回归与交代物策略（沿用既有纪律，无新增拍板）

- 缺省 = 现状缺省 → 全部历史基线零漂；`--only` 抽 2~3 卡日常，全量总闸只在收口跑一次（AGENTS §4）。
- ON/OFF 对照卡进展示台（pair 用例），不进总闸；工具交代物按 TOOLS-GUIDE 规范归档。
- 编译期裁剪不碰（RF2 已拍板归属）；kStage 不 bump（穿插项惯例，新卡走 `run.bat verify` + `regression.py --only` 双机械校验）。

## §7 待拍板项（2026-11-28，未拍板不落码）

| # | 问题 | 选项 | 建议 |
|---|---|---|---|
| **Q1** | 编号与排期插哪 | A. M-FT0~3 线，EFF3 后 RF0 前；B. RF0 拆分后；C. M-IBL0 补收口后即刻穿插 | **A**：加法改动不与拆分冲突，开关能力先就位，RF0 拆文件时 gate 机械搬走 |
| **Q2** | 开关通道机制 | A. cvar→FrameParams 每帧同步胶水（FrameParams 仍唯一消费面）；B. Scene 直读 console 单例；C. 只固化盘点文档不加机制 | **A**：renderer 不耦合全局单例，无头工具/selftest 路径零风险，回归走 `--console-exec` 同一条路（UE 帧首裁决口径） |
| **Q3** | M-FT1 首批范围 | A. 存量旗标批量接 ≈14 个；B. 最小试点 3 个（bloom/ssr/gtao）；C. 全量一次到位 | **A**：同一套胶水一次定型 |
| **Q4** | 资产驱动特性（IBL/材质扩展） | A. IBL 补全局开关、材质扩展维持因子驱动；B. IBL + 各扩展全补；C. 都不补 | **A**：可单独验证 IBL 贡献（验收心法缺口），扩展因子恒等天然可关 |
