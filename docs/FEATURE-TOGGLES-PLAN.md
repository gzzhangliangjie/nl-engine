# FEATURE-TOGGLES-PLAN — 渲染特性开关层（M-FT0~FT3，2026-11-28 立项）

> 状态：**FT 线已收官（2026-12-01）**——M-FT0（tag `ft-m0` 注册层）/ M-FT1（tag `ft-m1` pass 级接线 + 清历史）/ M-FT2（tag `ft-m2` r.ibl + r.water 收缩 + r.all）/ M-FT3（固化：SHADER-CONVENTIONS §2.x + REFACTOR-PLAN RF0 补记 + `docs/FT-TOOLS-GUIDE.md`）。后续挂账：weather/skyBg/toon 接线（Q5 暂缓待拍板）、RF0 拆分时 gate 随子系统走（REFACTOR-PLAN 已补记）。
>
> **M-FT1 增补口径（2026-12-01 实测沉淀）**：
> ① **dirty 判据 = CVar::userSet()**（显式 set 过即覆写，值==缺省也覆写）——「值≠注册缺省」代理无法区分「显式关回缺省」，CLI-开 + cvar-关（关值==缺省）的开关全会死；
> ② **挂点纪律逐路径核查**：每条 run 路径的胶水必须挂**该路径** fp 填充块真末尾（runNormal 中段挂点被 filter 族/hizMode 再填覆写，M-FT0 只核了 runScene 同坑复发）；
> ③ **验收仪器对准机制**：性能型开关（hiz 遮挡剔除）像素 differ 是错误仪器（关=被剔簇改走深度测试，像素本应同），用剔除计数 expectLog；效果受场景限制的开关（filterreject 静态机位）用 ON==CLI 同参等价 md5 断言；
> 排期位 = 排期总闸 **M-EFF3 之后、M-RF0 之前**（`docs/REFACTOR-PLAN.md` 排期总闸已同步插入）；
> 前置硬闸（M-IBL0 补收口 + M-EFF3）已于 2026-11-30 双双解除（tag `ibl-done` / `efficiency-m3`）。
> 主线任务：不建 track / 不 claim（MEMORY 口径）；收口按主线口径（annotated tag + MILESTONES 四栏 + 全量总闸 + `server.py --check`）。
> 调研草案存档：`docs/FEATURE-TOGGLES-PLAN-DRAFT.md`（本文件为其转正版，后续更新只在本文件）。
>
> **M-FT0 落码口径（2026-11-30 实测沉淀）**：注册函数 `registerRenderCvars()`（幂等、无窗可复用）+
> 胶水 `applyRenderCvars(fp)`（M-E7 dirty 语义）；**挂点纪律 = 必须挂在各 run 路径 fp 填充块末尾**
>（runScene 的 bloom/godrays 填充在 lightDir/weather 之后，挂早了被覆写——M-FT0 对拍 ON==OFF 实锤，
> 见 MILESTONES M-FT0 踩坑①）。M-FT1 批量接线每个开关时逐个核对该字段在两条 run 路径的最后写入点。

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

## §5 开发计划（M-FT0~FT3）

| 里程碑 | 内容 | 改动面 | 验收判据 |
|---|---|---|---|
| **M-FT0 开关注册层** | renderer/viewer 侧注册 `r.*` CVar 族（Bool 起步，清单见 §6），缺省值 = FrameParams 现缺省；cvar→FrameParams **每帧同步胶水**（复用 M-E7 反射胶水先例 dirty 语义）——FrameParams 仍是唯一权威消费面，**Scene 一行不碰** | viewer 胶水 + 新注册单元；CLI 零新增分支 | 缺省态 `--only` 抽 2~3 卡 bytes 零漂；`--console-exec "cvar.set r.bloom 0"` 运行中实关 bloom 截图 |
| **M-FT1 pass 级开关第一批** | 存量旗标批量接 cvar **14 个**（拍板 Q3 = A）：bloom/godrays/ssr/gtao/froxel/cityGi/filterTemporal/filterSpatial/filterReject/vsm/hiz/mirror/pip/particles；**每个开关定义「关 = 清历史/清中间态」语义**（时域链关掉必须单帧清 history，gi-vol validHistory 先例） | draw() 编排顶部加集中 gate 段（不搬既有代码） | 每开关 ON/OFF pair 用例（展示台对照卡）；关态 = 等价「无此特性」基线 |
| **M-FT2 无开关特性补齐** | `r.ibl`（0 = 环境光退缺省常数，拍板 Q4 = A：**材质扩展维持因子驱动不加每扩展开关**）；water/weather/skyBg/toon 接线；`r.all` 群控命令；场景内容派生标志收拢成 `ShouldRenderXXX` 式集中表（城市 TLAS 不存在就不跑 cityGi 等，部分已有） | model.slang/env.slang 少量分支 + 胶水 | IBL 关 = 环境光常数退化的可见对照；组合冒烟（scene 态 × 特性矩阵抽样） |
| **M-FT3 固化与 RF 衔接** | gate 集中点写进 SHADER-CONVENTIONS；REFACTOR-PLAN 补记「RF0 拆文件时 gate 随子系统走」；TOOLS-GUIDE 归档 | 文档 + cases.json 卡 | 四项收口自查 + 全量总闸一次 |

## §6 r.* 首批清单（M-FT0/FT1 落码口径）

| CVar | 缺省（= FrameParams 现缺省） | 消费面 | 关闭语义 |
|---|---|---|---|
| `r.bloom` | false | `FrameParams.bloomEnable` | psTonemap 复合权重 0（IEEE 恒等，M-NL0 口径） |
| `r.godrays` | false | `FrameParams.godraysEnable` | 整段跳过 + 复合权重 0（M-NL1 口径） |
| `r.ssr` | false | `FrameParams.ssr` | `--ssr` 缺省关同款，一行不执行 |
| `r.gtao` | false | `FrameParams.gtao` | MRT2 变体不选，回退基础反解 |
| `r.froxel` | false | froxel 三 compute + 光柱入口 | dispatch 全跳（密度参数仍走 CLI/cvar 调参） |
| `r.cityGi` | false | `FrameParams.cityGi` | 城市链不 ensure、ambient 置零闸不触发 |
| `r.filterTemporal` / `r.filterSpatial` / `r.filterReject` | false | 对应 FrameParams 字段 | 关时域 = 单帧清 history（gi-vol validHistory 口径） |
| `r.vsm` | false | `FrameParams.vsm` | 经典 shadow 链回退 |
| `r.hiz` | **true** | `FrameParams.hizEnable` | 关 = 两遍剔除退化单遍（S6 既有验收口径） |
| `r.mirror` / `r.pip` | false | `mirrorEnable` / `pipEnable` | RTT pass 整跳 |
| `r.particles` | false | `FrameParams.particles` | instanced 批次不提交 |

命名/纪律：沿用现役 cvar 命名风格（`light.*`/`cam.*`/`hud.show`）；**运行中改值即时生效**（setOnChanged + 每帧同步），`cvar.list` / `cvar.set` / `--console-exec` 全链可用；M-FT2 追加 `r.ibl`（缺省 true = 现状恒接，基线零漂）与 `r.all`。

## §7 拍板记录（2026-11-28，用户「按建议来」）

| # | 问题 | 结论 |
|---|---|---|
| **Q1** | 编号与排期 | **M-FT0~FT3 线；插 M-EFF3 之后、M-RF0 之前**（REFACTOR-PLAN 排期总闸已同步）；前置硬闸 = M-IBL0 补收口 + M-EFF3 完成 |
| **Q2** | 开关通道机制 | **cvar→FrameParams 每帧同步胶水**；FrameParams 仍是唯一权威消费面，Scene 零改动、不耦合 console 单例；回归走 `--console-exec` 同一条路 |
| **Q3** | M-FT1 首批范围 | **存量旗标批量接 14 个**（§6 清单），同一套胶水一次定型 |
| **Q4** | 资产驱动特性 | **IBL 补全局开关（r.ibl），材质扩展维持因子=0 恒等的资产驱动口径，不加每扩展开关** |
| **Q5**（2026-12-01，M-FT2 开工拍板） | water 接线形态 | **方案 A**：只加 `r.water`（OFF=setWaterEnable(false) 整链退缺省；ON 侧需 --water 启动期建 pulling 管线）；waterNo* 三旗标**原样保留**为验收 A/B 旗标不接线；**weather/skyBg/toon 接线暂缓**（toon 是 shading 枚举族，cvar 全局关会跨管线语义——后续单独拍板） |

## §8 回归与交代物策略（沿用既有纪律）

- 缺省 = 现状缺省 → 全部历史基线零漂；`--only` 抽 2~3 卡日常，全量总闸只在收口跑一次（AGENTS §4）。
- ON/OFF 对照卡进展示台（pair 用例），不进总闸；工具交代物按 TOOLS-GUIDE 规范归档。
- 编译期裁剪不碰（RF2 已拍板归属）；kStage 不 bump（穿插项惯例，新卡走 `run.bat verify` + `regression.py --only` 双机械校验）。
