# 参数债务普查：冗余参数、模式扩展、停在旧路径的缺省（2026-11-29）

> 归属：M-IBL2 对话产出的**纯文档轮**，零代码改动。
> 起因：ToyCar 对齐三轮，所有主图对拍都在缺省 `textured` 模式下比，PBR/IBL 链从没进过被验收的那张图，用户三个验收目标全部落空（用户实锤）。
> 用户定性（2026-11-29）：①「参数一多都多一分出错的可能；那几个参数需要一起设置，正说明有参数冗余」；② 同一件事三套实现，违背 11-29 拍板的「参数扩展而不是模式扩展」。
> 状态：**普查完成并逐项核实（§7），方案待拍板**（§6）。与 `FEATURE-TOGGLES-PLAN.md` §3/§8、`REFACTOR-PLAN.md` M-RF2 的既有结论有冲突点，见 §5.4。
> 作废提案：本轮曾提「带 `--env` 必须显式写 `--shading` + 配置戳」的硬闸，用户否决——那是给冗余参数加警察，不是删冗余。不要再提。
> 行号口径：对应 2026-11-29 16:40 的工作树（在途未提交）。`renderer/shaders/model.slang` 有并行会话在改，976 行以后的行号在本次对话中整体漂了 14 行；该文件以引号里的代码为准。

---

## §0 结论

1. **事故开关不是孤例。** viewer 解析 155 个 CLI 旗标，其中 35 个在全仓脚本和配置里零使用；同一件事多套实现、一个参数兼多职、缺省停在最早的旧路径，在渲染侧是成建制的（§2）。
2. **根因是缺省被冻结。** 渲染侧 152 行「保形」逐行读完：87 行是「缺省关 = 恒等」说明，37 行点名了具体保护对象，28 行只泛指「既有/历史/旧行为」。每一行「缺省关」都对应一个缺省值被冻结的特性。IBL 整条链的注册用例是 0 条，被「保形」保护的东西并不存在（§3）。
3. **参考实现的做法一致：删和并，而不是加闸。** bevy 和 Carrot 的真实路径就是唯一路径，诊断是另挂的组件或模块；bevy 连「光栅 / 路径追踪」的差别都只是组件指向哪张 cubemap；UE 在 5.8 把一个诊断模式废弃，要求改用 `VMI_Lit` + show flags（§4）。
4. **解决方向：** 缺省改成真实路径，用显式钉旧用例换取零重拍；一个概念一个参数；保形必须举证；新参数必须带注册用例。机械面只保留一件「只报不拦」的审计（§5）。
5. **需要用户拍板 7 项**（§6）。拍板前不动代码。
6. **核实后改掉的三个说法**（详见 §7）：C1 影响面比初稿大一个量级（209 条用例 + 356 行 `run.bat`，不是 79 条 / 22 个）；「21 条 pbr 用例全是直射光时代」不成立；「参考缺省隐藏环境背景」与参考源码相反，参考缺省是显示。

---

## §1 事故经过（压缩）

| 时间 | 事实 | 出处 |
|---|---|---|
| 11-27 | IBL 计划的验收命令里已经写了 `--shading pbr` | `docs/IBL-PLAN.md:58` |
| 11-28 晚 | 查出「绒布抹布 + 车体纯色」假象的根因 = 拍图缺 `--shading pbr`；A/B 实证 env 加载与否输出字节级相同 | `.workbuddy/memory/2026-11-28.md:245`、`docs/IBL-ALIGN-POSTMORTEM.md:162` |
| 11-29 | 固化截图流水线文档；对拍配对表只给分量图配了命令，主图没有配对行 | `docs/TOYCAR-SCREENSHOT-PIPELINE.md:29,53-61` |
| 11-29 14:55 | 段三验收主图仍是缺省模式，同一根因被重新发现一遍 | `.workbuddy/memory/2026-11-29.md:92,100,103` |

缺省模式的代码事实：`viewer/main.cpp:316`（`shading = 0`）、`:4306`（普通模型场景不给旗标就是 0）、`renderer/shaders/model.slang` 的 `shade()` 尾段（「mode 0: textured path from M0.4」，当前在 `:1111-1126`：`albedo×2.2` 单灯）、`psMain` 的 `if (mode == 5u) return shadePbr(...)`（当前 `:1137`）、`viewer/main.cpp:4618`（N 键只循环 0..3）。

探针和交付图是两条代码路径：mode 7~15 全都直通 `shadePbr`（当前 `model.slang:1139-1151`），所以每个修复在探针图上都「生效了」，而交付图走 mode 0，一个修复都进不去。

---

## §2 同类问题清单

### K1 必须一起设置的冗余参数

对齐渲染一张图，除 `--env` 本身还要同时记对：

| 旗标 | 实际在控制什么 | 定性 | 证据 |
|---|---|---|---|
| `--env X` | 用哪张环境图 | 真参数 | `viewer/main.cpp:596` |
| `--shading pbr` | 不写就走 M0.4 的 textured 路径 | 冗余：环境图只有 PBR 路径消费 | `model.slang:124`、`:1137` |
| `--tonemap none` | 输出变换；同时是「官方 IBL 合成」开关、环境旋转 90°/0° 开关 | 一个参数兼三职；参考的输出变换确实是线性（`toneMap: LINEAR`） | `renderer/src/scene.hpp:484-485`、`build/gt-serve/official/GltfSVApp.js.orig:2625` |
| `--sun 0` | 关掉天气系统的太阳，否则与环境图重复打光 | 冗余。参考实现只在「资产没有灯 **且 IBL 关闭**」时才生成主光和补光，而且这个行为缺省关 | `viewer/main.cpp:379`、`:1415-1417`、`:5149`；`GltfSVApp.js.orig:2637-2638`、`:3849-3854` |
| `--no-env-bg` | 环境图不当背景（缺省可见） | 真实开关，缺省值待定。参考缺省是**显示**模糊后的环境图，见 K8 | `viewer/main.cpp:630`、`:3443-3444`；`GltfSVApp.js.orig:2620-2623` |

另一个方向的不一致：ECS 场景路径（`psScene`）的 mode 0 本来就是 PBR（`model.slang:1603` 起），只有模型路径（`psMain`）的 mode 0 是 textured。同一个「0」在两个入口含义相反。

### K2 兼职的参数与槽位

| 载体 | 兼职情况 | 后果 | 证据（已对当前代码复核） |
|---|---|---|---|
| `--tonemap` | 输出变换 + IBL 合成选择 + 环境旋转 | 漏写就落到 legacy 合成 | `scene.hpp:484-485` |
| `g_options.y` | 两个写入方：`memcpy(cb.options + 1, params.options, …)` 把 pbr-naive 开关写进 `options[1]`，视锥剔除开启时又写入 clusterCount | 已出过事故：ambient 被误清零，全量回归 648/650 FAIL 2 | `scene.cpp:15110-15112`、`:15444`；`cull.slang:66`；`model.slang:1121-1125`；`docs/MILESTONES.md:2807` |
| `tonemapP.z` / `.w` | tonemap 槽里放 officialIbl 开关和环境旋转角 | 槽名与内容无关 | `scene.cpp:15532-15537` |
| `g_toonP2.w` | toon 槽里放逐 prim 着色模式覆盖 | 同上 | `model.slang:1134-1136`、`scene.cpp:15512-15513` |
| `g_mrF.w` | 金属度/粗糙度槽里放透射因子 | 同上 | `model.slang:890` |
| `g_emissiveP.a` / `g_envP.w` | emissive 槽放 AO 强度；env 槽放 clearcoat 遮罩存在位 | 同上 | `model.slang:626`、`:907` |
| `posRng.w` | 灯位置槽的 w 复用为 shadowSlot+1 | 同上 | `model.slang:1709-1710` |
| `iblChainP.w` / `lightDirW.w` | 两个空槽塞 `projScale`（折射投影尺度），shader 侧零读取；2026-11-30 已删字段与写入 | 死数据已清；槽位含义只增不减的教训入 G9 | 原写 `scene.cpp:15632-15636`、`viewer/main.cpp:4958-4959`；当前 `git grep projScale` 仅余历史记录 |

### K3 模式扩展：同一件事多套实现

- **IBL 合成三套**：legacy（`model.slang:867-929`，62 行）、官方 glTF、官方 Babylon。后两者在同一个 `if (officialIbl)` 块里再按 `g_iblChainP.x` 分叉，6 处（`:650,730,764,798,805,853`）。这是「引擎只有一条管线，新对齐目标 = 新参数集」的反例。
- **中间态没有清退**（已核实）：`iblChainP.x` 家族 1（Babylon 公式 × 自烘数据）已被家族 2（native `.env` 直传）取代。`assets/env/` 里 Babylon 家族的 HDR 只有 `babylon_studio.hdr` 一张，它带 native `.env`，走家族 2。**家族 1 当前 0 个资产消费者**，唯一入口是 native `.env` 头解析或解码失败后的回退：打一条 info 日志「fallback bake」就落回去（`scene.cpp:574-585`），而这套配置正是 11-29 被定为「白车顶根源」的那一套（`.workbuddy/memory/2026-11-29.md:62`）。
- **模式号被反复重定义**：`--shading` 的 12/13/14 三个号在五处有五种含义描述。
  - 名字表注释：F0 / pre / metallic,rough,NdotV（`viewer/main.cpp:257-260`）
  - `psMain` 注释：raw texel / baseColorFactor / sheenP（`model.slang:1147`）
  - `shadePbr` 分发：法线 / baseColorFactor / raw texel（`model.slang:990-992`）
  - 流水线文档：法线 / baseColorFactor 直出 / raw texel 直出（`docs/TOYCAR-SCREENSHOT-PIPELINE.md:59-61`）
  - 当日日志：d2 fDiff / d3 fSpec（`.workbuddy/memory/2026-11-29.md:57`）

  名字表里曾留着 `diag6f0 / diag7pre / diag8mr / diag9bg` 这类临时名（2026-11-30 已清）；流水线文档自己记了「探针注释撒谎」（`:76`）。
  - 2026-11-30 清理结果：名字表只到 10（0~10），流水线文档的 8~14 已改写；`mode==11` 死分支已删除；d2/d3 保留号位但标记停用（无赋值，输出黑）。
- **流水线层面的模式**：`ViewMode` 在 `viewer/main.cpp` 有 23 个分发分支（`:7961-8057`），`runNormal` 用 15 个以上的位置布尔参数区分（`:3325` 起）。这一层是分阶段验收手段（ROADMAP 验收心法），不在本文收敛范围，只记录它是「模式扩展」习惯的来源。

### K4 缺省停在旧路径，「保形」没有保护对象

| 现象 | 证据 |
|---|---|
| 模型场景缺省 = M0.4 的 textured 路径；PBR 要显式 opt-in；N 键循环到不了 pbr | `viewer/main.cpp:316,4618` |
| 环境背景缺省可见，注释写「缺省 true 保形」。同一行注释里「官方样例缺省不显示环境背景」的说法与参考源码不符（见 K8） | `viewer/main.cpp:3443-3444` |
| legacy IBL 合成的保留理由是「既有用例逐字节保形」 | `scene.cpp:411`、`model.slang:869` |
| `--tonemap` 与 officialIbl 的耦合保留理由是「历史截图基线逐字节保形」 | `scene.hpp:483` |
| **注册用例里带 `--env` 的：0 条**；`example/` 脚本里也没有命令行形式的使用。上面几条被保护的对象不存在 | `modules/test-framework/cases.json` 全文无 `--env` |
| 渲染侧含「保形」的行 152 处 / 15 个文件（`scene.cpp` 61、`viewer/main.cpp` 23、`model.slang` 22）。逐行分类见下 | 口径见 §7 |
| 既有的开关层计划把缺省策略定为「缺省 = 现状缺省 → 全部历史基线零漂」 | `docs/FEATURE-TOGGLES-PLAN.md:96` |

152 行「保形」的逐行分类：

| 类别 | 行数 | 含义 |
|---|---|---|
| 「缺省关 / 缺省恒等」说明 | 87 | 某个槽位或旗标的缺省值取「不生效」，以保证旧基线不变。例如 `viewer/main.cpp:382`「bloom 缺省关 → tonemap 复合恒等」、`scene.cpp:15502`「透射因子 0=关保形」 |
| 点名了具体保护对象 | 37 | 写出了里程碑或阶段编号的基线、用例族、验收闸门。例如 `scene.cpp:3791`「Suzanne-materials 等 s12 基线」、`:5948`「Q-WE5 闸门」、`material.slang:335`「保形由 S7 / pbr-direct / s8.2 spot 回归实测」 |
| 只泛指「既有 / 历史 / 旧行为」 | 28 | 没有可核对的对象。例如 `scene.cpp:411`、`scene.hpp:483`、`model.slang:915` |

87 行「缺省关」不等于 87 个 bug：bloom、雾、水体这类可选效果缺省关是合理的产品缺省，也是验收心法需要的开关。问题在于决策从来只看「保不保形」，不看「这个缺省对不对」。

### K5 静默回退：错了也出一张看起来合理的图

| 回退 | 行为 | 证据（已对当前代码复核） |
|---|---|---|
| 不给 `--shading pbr` | 走 textured 路径，正常出图（本次事故） | `viewer/main.cpp:4306` |
| 环境图加载失败 | 记一条日志，降级直光路径继续渲染，不阻塞 viewer。退出码也不变：`deviceErrorCount()` 在 `viewer/main.cpp` 里只出现在两处日志打印中，不进返回值 | `renderer/src/backend_dx12.cpp:291-298`、`backend_vulkan.cpp:237`、`scene.hpp:472-473`；症状见 `IBL-ALIGN-POSTMORTEM.md` §11 |
| native `.env` 解析或解码失败 | 打一条 info 日志，回退到自烘链（家族 1） | `scene.cpp:574-585` |
| 漏 `--tonemap none` | 落到 legacy IBL 合成，正常出图 | `scene.hpp:484` |
| cluster/lod/dag-top 场景下选 `--shading pbr` | 落到 textured。`psCluster` 和 `psCull` 都只调用 `shade()`，而 `shade()` 没有 mode 5 分支 | `model.slang` 的 `shade()` / `psCluster` / `psCull`（行号随拆分漂移，按符号查） |
| cluster/cull 场景下 `--shading pbr` | 曾被静默吞成簇色（M-NG0 已修 cluster/cull） | `viewer/main.cpp:4301-4305` |
| 手工编译 shader 失败 | 构建路径有闸：`add_custom_command` 失败即构建失败，旧产物留在盘上；`regression.py` 的 exe 新鲜度闸在「源码比 exe 新」时拒跑。**没有闸的是临时通道**：手工用 slangc 替换 dxil、或走热更（`hotReloadShader` 只监听字节码文件，编译发生在引擎外），编译失败时旧产物继续生效 | `CMakeLists.txt:930-943`、`modules/test-framework/regression.py:108-148`、`scene.cpp:10999-11024`；案发记录 `.workbuddy/memory/2026-11-28.md:30` |
| 临时探针硬编码 | `[TEMP-PROBE] envAng = 0.0f` 在本次对话期间被并行会话还原为 `envAng = g_tonemapP.w`（`model.slang:624`）。其余临时探针（mode 10~15、`d1..d6`）仍在 | `model.slang:990-998`、`:1144-1151` |

### K6 回归盲区与证据不自描述

- 155 个旗标里 35 个在全仓 `.bat/.py/.json/.ps1/.sh` 中零使用；把 CMake、C++、JS 源码也算进去是 27 个，差的 8 个只出现在源码注释和术语字典的说明文字里。对齐工作流的 9 个旗标没有任何命令行形式的测试消费：`--env --env-rot --exposure --sun --no-env-bg --dump-env --cam-direct --cam-official --pivot-y`。
- 走 `--shading pbr` 的注册用例 21 条，分布在 12 个版本（pbr-direct、s7.2、s9-gbuffer、s9-shadow、asg-m1、asg-m2、s15-clipmap、s15-vsm、water-t0~t3）。**没有一条带 `--env`**。「全量回归全绿」对 IBL 链没有任何约束力。
- 截图本身不带配置；启动日志有 `shading: <名>`（`viewer/main.cpp:4359`），但没有任何用例断言它。
- **新增（2026-11-30 M-IBL2）**：参考基准图本身不可追溯——官方图曾被 CSS 978×549/dpr1.5 重采样、3 张「基准」实为 loading logo、env-rot 缺省 +90° 与官方 0 混用；截图不带 args/commit/shader hash，错了只能靠人眼发现。修法见 `docs/ALIGNMENT-PLAYBOOK.md` 段零与底层加固 G8。
- **新增（2026-11-30）**：对齐验收图没有进 `cases.json`——带 `--env` 的用例 0 条，M-IBL2 的 `--tonemap none + --env + --sun 0 + --cam-direct` 口径无版本卡；现有 `toycar` / `transmissionroughnesstest` 是 `validation: qualitative` 无基线，后者的 note 仍写「transmission 未实现，退化为不透明」。回归对 IBL 链与透射链都没有约束力。
- 流水线文档的配对表没有主图行（`TOYCAR-SCREENSHOT-PIPELINE.md` §3）。
- 开关层计划把 `--shading` 诊断通道评为「shader 分支开关先例健康」（`FEATURE-TOGGLES-PLAN.md:38`），评审维度里没有「缺省是不是真实路径」和「保留的旧路径有没有消费者」。

### K7 参数面只增不减

- 155 个旗标。11-15 主解析链已贴 MSVC C1061 嵌套上限，之后的做法是另开预扫环：现在是 3 个预扫环（`viewer/main.cpp:587/643/807`）加主链（141 行，自 `--shading` 起拆成两条，`:1072`）。
- 没有退役记录：零使用旗标仍在解析、仍在 usage 文本里。

### K8 项目注释里的「参考缺省」没有回参考源码核实

`viewer/main.cpp:3443` 写「官方样例缺省不显示环境背景（HDR 只供 IBL）」。参考源码（本地未改动副本 `build/gt-serve/official/GltfSVApp.js.orig`）的缺省是：

| 项 | 参考缺省 | 出处 |
|---|---|---|
| `toneMap` | `LINEAR` | `:2625` |
| `exposure` / `iblIntensity` | 1.0 / 1.0 | `:2613`、`:2619` |
| `useIBL` / `usePunctual` | true / true（后者指资产自带的 KHR_lights_punctual） | `:2615-2617` |
| `renderEnvironmentMap` / `blurEnvironmentMap` | **true / true**（显示模糊后的环境图） | `:2620-2623` |
| `environmentRotation` | 90.0 | `:2636` |
| `useDirectionalLightsWithDisabledIBL` | false | `:2637-2638` |
| `clearColor` | `[58, 64, 74, 255]` | `:2611` |

viewer 自己生成主光和补光的条件是「资产没有灯，且 IBL 关闭，且上述旗标为真」（`:3849-3854`）。也就是说参考实现里「给了环境图，环境图就是光源」是写死的依赖关系，而环境背景缺省是显示。这份表是对齐口径的唯一事实来源，应随 M2 登记进文档。

---

## §3 根因

1. **缺省冻结。** 每个里程碑的交付纪律都要求旧基线逐字节不变——这是回归闸的根基，本身没错。落到实现上却变成「缺省值一个不许动，新能力只能做成 opt-in 旗标」。渲染侧 87 行「缺省关 = 恒等」说明就是这个过程的沉积。缺省从 M0.4 起没动过，引擎的缺省永远是它最早、最粗的那条路径。
2. **「保形」不需要举证。** 152 行里只有 37 行写出了被保护的是哪条基线。IBL 链注册用例 0 条，照样写了几处「保形」。
3. **模式号是共享的可变枚举。** `--shading` 的数值同时承担调试视图、诊断通道和临时探针，谁都可以再占一个号、再改一次含义。
4. **参数没有准入，也没有退役。** 加旗标不需要带用例；解析链撞了编译器上限就再开一条。零使用旗标里没有任何一个进过退役清单。
5. **评审口径偏了。** 既有两处评审（开关层计划、拆分计划）评的是「开关机制能不能隔离特性」，没有评「缺省是不是真实路径」「旧路径有没有消费者」「一个参数是不是只管一件事」。所以 `--shading` 被评为健康先例。
6. **「参考是这么做的」可以不核对就写进注释和方案。** K8 的背景缺省就是一例，本次初稿也照抄了。

---

## §4 三处参考对照

本轮为定向实读，全部引用已对当前检出的源码核对。`FEATURE-TOGGLES-PLAN.md` §1 是 11-28 对「开关裁决机制」的实读记录，本轮复核了其中三条（Carrot `setCondition`、UE `CommitFinalPipelineState`、UE 关闭时清零 uniform），行号已更新；它引的 bevy 经验法则注释没找到，见下。UE 代码只读不抄。

| 问题 | bevy | Carrot | UE 5.8.4 |
|---|---|---|---|
| 诊断视图怎么给 | 另挂的插件和组件：`WireframePlugin`（`crates/bevy_pbr/src/wireframe.rs:77,89`）、`NoWireframe`（`:884`）、`WireframeConfig`（`:907`）；`bevy_pbr/src/meshlet` 里没有 shading-mode 枚举 | 独立模块 `DebugRenderer`、`DebugBufferObject.h` 的 `DebugRenderType`；render 头文件里没有 ShadingMode 枚举 | 游戏视口缺省 `ViewModeIndex = VMI_Lit`（`Runtime/Engine/Private/GameViewportClient.cpp:306`）。5.8 把诊断模式 `VMI_Lit_Wireframe` 标为 `UE_DEPRECATED(5.8, "… Use VMI_Lit and FEngineShowFlags::SetMeshEdges")` 并隐藏（`Runtime/Engine/Classes/Engine/EngineBaseTypes.h:1084`）：诊断从「模式」收编成「真实模式 + 开关」 |
| IBL 怎么表达 | 视图上的一个组件 `EnvironmentMapLight`（`crates/bevy_light/src/probe.rs:114-116`）；光栅与路径追踪的差别只是组件指向哪张 cubemap（`:104-109`）——差异用数据表达 | 没有 split-sum IBL。间接光走 hash-grid 表面缓存 GI（`engine/engine/render/lighting/LightingPasses.cpp:578-590`）；天空盒是 `None/Forest/Meadow/Clouds` 枚举（`render/Skybox.hpp:11-16`），其 cubemap 作为纹理绑进 GBuffer pass 和 forward 管线（`render/GBuffer.cpp:181-185`、`render/VulkanRenderer.cpp:1627-1631`）。是否参与光照没读着色器，不下结论 | 未读 |
| tonemap 管什么 | 相机上的 `Tonemapping` 枚举（`crates/bevy_render/src/view/mod.rs:291`），纯输出变换，缺省 `TonyMcMapface`（`:332-333`） | `GraphicsSettings::ToneMappingOption{type, whitePoint}`，缺省 Aces（`engine/engine/Settings.h:10-21`） | `PostProcess/PostProcessTonemap.h` 只有 `FTonemapInputs`，没有任何光照/IBL 参数 |
| 参数怎么组织 | 组件和资源，存在即生效 | 按关注点分结构体：`Configuration`（启动，`Configuration.h:30`）、`Settings`（运行期，`Settings.h:24`）、`Capabilities`（硬件派生）。RT 与非 RT 着色器变体按硬件能力选：`GetCapabilities().supportsRaytracing`（`render/lighting/LightingPasses.cpp:356-365`），不是用户模式 | 每个概念一个静态 cvar 对象（`TAutoConsoleVariable<float> CVarTonemapperSharpen` 等，`PostProcess/PostProcessTonemap.cpp:34-62`）；仅 `Renderer/Private` 就有 2701 处注册 |
| 开关在哪裁决 | 以管线特化键开关：SSR 的 `ScreenSpaceReflectionsPipelineKey` 与 `impl SpecializedRenderPipeline`（`crates/bevy_pbr/src/ssr/mod.rs:188,473-474`）；网格管线 `MeshPipelineKey`（`render/mesh.rs:3100`）。开关层计划引的经验法则注释（`ssr/raymarch.wesl:216`）按文本没找到，未复核 | `Pass::setCondition` 每帧求值，整 pass 跳过（`render/RenderPass.h:234`）；全仓只有 1 处调用（`VisibilityBuffer.cpp:147`，调试图） | 帧首一次 `CommitFinalPipelineState`（`DeferredShadingRenderer.cpp:1393`，调用点 `:1928`）；`ShouldRender*` 在该文件 48 处；关闭时把对应 uniform 清零（`VolumetricFog.cpp:1462-1473`） |
| 旧开关怎么退役 | `bevy_pbr`、`bevy_render`、`bevy_light` 三个 crate 里 `#[deprecated]` 0 处、`legacy` 0 个文件，没找到并行的旧路径 | `[[deprecated]]` 4 处（如 `render/Sprite.h:50`、`CarrotGame.h:35`） | `FAutoConsoleVariableDeprecated(旧名, 新名, 版本)`（`ClusteredDeferredShadingPass.cpp:36`）；退役候选直接写进名字 `r.UseClusteredDeferredShading_ToBeRemoved`（`:41`）；帮助文本写 `Deprecated 5.3`（`GPUScene.cpp:130`）；废弃的 view mode 带 `UE_DEPRECATED(5.8, …)` 并标 Hidden |
| 灯怎么表达 | 组件 | 数据：`GPULight{type, intensity, flags(Enabled)}`（`render/lighting/Lights.h:18-40`） | 未读 |

**对照结论**

- UE 一个渲染模块就有 2701 处 cvar 注册，「多」本身不是病。病在三件事：兼职、没有退役、缺省停在旧路径。
- UE 5.8 废弃 `VMI_Lit_Wireframe`、要求改用 `VMI_Lit` + show flag，是「参数扩展而不是模式扩展」在工业实现里的直接例子。bevy 把「换渲染器」做成数据差异，是另一个。
- Carrot 和 UE 的 tonemap 都只管输出；我们的 `--tonemap` 管了三件事。
- 三处都没有「真实路径要显式 opt-in」的做法。

---

## §5 解决方案

### 5.1 原则（建议入 AGENTS.md / SHADER-CONVENTIONS，措辞待拍板）

| 编号 | 原则 | 判据 |
|---|---|---|
| S1 | 真实路径即缺省 | 不带任何旗标启动模型场景，出的图必须走引擎当前的真实着色管线；调试视图一律 opt-in |
| S2 | 一个概念一个参数，参数不兼职 | 一个旗标只改一件事；一个 uniform 槽位只放一个含义。两个以上参数总是要一起设置 = 冗余信号：要么由资产/场景推导，要么合并 |
| S3 | 保形必须举证 | 写「保形」必须同句点名受保护的注册用例 id 或 example 卡；查无 → 不保，删旧路径 |
| S4 | 新对齐目标 = 新参数集 | 同一功能内按「对齐目标/家族」分叉超过一处，即按模式扩展处理：先出参数化方案再落码（AGENTS 对齐纪律第 2 条的可判定版） |
| S5 | 参数有准入有退役 | 新旗标/cvar 合入时必须带至少一条注册用例（交互专用旗标登记进白名单）；连续两个里程碑零使用的进退役清单；退役 = 改缺省或删旗标 + 显式钉旧用例，不留并行路径 |
| S6 | 模式号不复用 | 诊断通道有稳定名字；临时探针不进名字表和 CLI 数值表；含义表唯一来源是代码，文档不手抄 |
| S7 | 「参考是这么做的」必须引参考源码行 | 注释、计划、方案里写参考缺省或参考行为时，同句给出参考源码文件与行号；没有的视为未核实 |

### 5.2 收敛项

| 编号 | 内容 | 影响面（已核实） | 代价 | 验证 | 建议归属 |
|---|---|---|---|---|---|
| C1 | 模型场景缺省 shading：textured → pbr；`textured` 降为显式调试视图；N 键和 HUD 循环补上 pbr | 注册用例 **209 条**（其中 121 条带 PNG 基线、43 条带 HUD，横跨 95 个版本）；`example/` 的 `run.bat` **356 行命令、98 个文件** | 两条路。① 显式钉 `--shading textured`：零重拍，但要同步改每条用例的 `args` 与 `command`，以及 bat 行（CRLF 与编码门禁），必须脚本化并做 JSON 往返字节校验。② 重拍 121 组基线（× 2 后端） | 受影响子集回归 bytes | 里程碑级，单列（D1） |
| C2 | `--env` 语义收敛。太阳：给了环境图，天气太阳缺省关（`--sun <v>` 才加灯）——参考源码支持。背景：参考缺省是显示，「缺省不当背景」只是产品选择 | 注册用例 0 条 | 无 | 新缺省与旧旗标全写法逐字节相同 | M-IBL2 收口前；背景一半待 D7 |
| C3 | `--tonemap` 去兼职：删 `officialIbl_` 与 tonemap 的耦合；环境旋转缺省由资产家族给（glTF 家族 90°，参考 `environmentRotation: 90.0`），`--env-rot` 覆盖；删 legacy 合成分支 | 注册用例 0 条 | glTF 家族的环境旋转不再随 tonemap 变化（在途的临时截图会变） | 双后端编译 + 对齐渲染 A/B | M-IBL2 收口前 |
| C4 | IBL 合成合一：一套实现，glTF / Babylon 只是两组参数 | 注册用例 0 条；全部环境图渲染的像素会变 | 架构改动，需要段一差异表和参数化方案（CB 槽、资产头字段） | 四段式，自己的验收 | 待拍板 D2 |
| C5 | 家族 1 清退。0 个资产消费者，唯一入口是失败回退；C8 把回退改成拒跑后可以直接删 | 0 | 小 | 编译 + 对齐渲染 A/B | 随 C8 |
| C6 | 模式号治理：临时探针（mode 10~15、`d1..d6`）收口必删；名字表去临时名；含义表唯一来源是代码 | 注册用例 0 条 | 无 | 收口自查 | M-IBL2 收口 |
| C7 | 槽位去兼职：`g_options.y`、`tonemapP.z/w`、`g_toonP2.w`、`g_mrF.w`、`g_emissiveP.a`、`g_envP.w`、`posRng.w` 逐个改专槽 | 常量缓冲布局，全路径 | 布局改动，混合 obj 有崩溃风险（见构建纪律） | 全量回归 | M-RF3（shader 拆分） |
| C8 | 拒跑替代降级：环境图加载失败、native `.env` 解析或解码失败 → 非零退出 | 注册用例 0 条 | 无 | 负向用例 `expectExit` | 待拍板 D5 |
| C9 | 零覆盖旗标处置：35 个逐个判定「补用例 / 登记交互专用白名单 / 退役」 | 文档 + cases.json | 小 | 审计脚本输出归零 | 待拍板 D6 |
| C10 | 流水线文档补主图配对行；主图命令必须等于缺省命令；§2 K8 的参考缺省表随 M2 登记 | 文档 | 无 | — | 随 C2/C3 |

### 5.3 机械面（最小）

- **M1 审计脚本（只报不拦）**：输出旗标总数、零覆盖旗标清单、含「保形」但未点名用例的行、名字表与文档的含义差异、同一功能内的家族分叉数。本文 §2 的数字是它的手工版。建议随 M-FT0 落地。
- **M2 IBL 回归用例**：M-IBL2 收口时登记版本卡，`expectLog` 断言 `shading: pbr` 与 `deviceErrors=0`。这是 0 → N。
- **M3 文档主图行**：见 C10。
- **M4 段三前置：A/B 在环证明**（流程规则，建议进 AGENTS 对齐纪律）：验收任何渲染改动之前，拿掉本次改动（或 `--env`，或 `r.ibl 0`）重拍一张；两张逐字节相同 = 改动不在这张图的路径上，停止判图，先查路径。

### 5.4 与既有拍板的关系

| 既有结论 | 出处 | 关系 | 建议 |
|---|---|---|---|
| 开关层计划把 `--shading` 诊断通道评为「先例健康」 | `FEATURE-TOGGLES-PLAN.md:38` | 与事故矛盾 | 改写：数值表已混入临时探针，按 S6 治理后再作样板 |
| 开关层计划「缺省 = 现状缺省 → 基线零漂」 | `FEATURE-TOGGLES-PLAN.md:96` | 对「缺省关」的特性成立；对「缺省停在旧路径」的不成立 | 改为「缺省 = 真实路径；零漂靠显式钉旧用例」 |
| `r.ibl` 全局开关 | `FEATURE-TOGGLES-PLAN.md:92` | 不冲突，正好是 M4 的工具 | 保留 |
| 「新开关禁进 CLI 链」 | `FEATURE-TOGGLES-PLAN.md:30` | 不冲突 | 不变；新 cvar 同受 S2、S5 约束 |
| 开关层计划 §1 引的 bevy 经验法则（`ssr/raymarch.wesl:216`） | `FEATURE-TOGGLES-PLAN.md:16` | 当前检出的 bevy 里按文本找不到这条注释 | 补一次定位或删掉该引用 |
| 「运行时旗标机制本身保留不动（健康）」 | `REFACTOR-PLAN.md:72` | 机制保留不冲突；「健康」的判定标准要补 | 范围不变，补两条标准：无兼职、有退役 |
| 验收心法「每一层都能单独关掉」 | `FEATURE-TOGGLES-PLAN.md:26` 引 | 不冲突：关的能力用于验证 | 明确「缺省态必须是真实路径」 |
| `viewer/main.cpp:3443` 注释「官方样例缺省不显示环境背景」 | `viewer/main.cpp:3443` | 与参考源码不符 | 随 C2 改写（D7 定缺省后） |

### 5.5 排期建议

1. **M-IBL2 收口前**：C2（太阳一半）、C3、C6、C8、C10、M2、M4。注册用例影响都是 0。
2. **C1 单列一步**：影响面是里程碑级（209 条用例 + 356 行 bat）。建议放在 M-FT0 第一步，先做脚本原型和 JSON 往返字节校验。
3. **M-FT0 内**：C9、M1，以及开关层计划 §3/§8 的修订。
4. **C4**：先出段一差异表和参数化方案 → 拍板 → 段二到段四。单独立项。
5. **C7** 随 M-RF3。

---

## §6 待拍板

| 编号 | 问题 | 建议 |
|---|---|---|
| D1 | C1（全局缺省翻转）落在哪、走哪条路 | 单列一步，放 M-FT0 第一步；走显式钉（零重拍），先出脚本原型。影响面核实后是 209 条用例 + 356 行 bat，不适合在当前压着 M-IBL2 在途改动的工作树里做 |
| D2 | C4（IBL 合成合一）的归属 | 单独立项：它改变全部环境图渲染的像素，需要自己的验收；M-IBL2 先按现状收口 |
| D3 | 开关层计划 §3 着色行、§8 缺省策略是否修订 | 修订（见 §5.4） |
| D4 | S1~S7 是否写入 AGENTS.md / SHADER-CONVENTIONS；本次事故是否按流程禁手台账「第二次即升格」写成禁令 | 写入；事故升格候选措辞：**禁在未证明被改代码在该图路径上的截图上做验收** |
| D5 | C8 两处降级是否改为拒跑 | 改；0 条用例受影响 |
| D6 | 审计脚本 M1 是否随 M-FT0 落地，定位「只报不拦」 | 落地 |
| D7 | 给了 `--env` 时环境背景缺省显示还是隐藏。你之前选的「环境图 = 光源」里写了「缺省不当背景」，依据是我初稿里「参考是隐藏」的说法，而该说法与参考源码相反，所以这一半需要你重新定 | 两个缺省都站得住：跟参考 = 显示；只比模型像素 = 隐藏。无论选哪个，`--no-env-bg` 都应换成正向旗标 |

---

## §7 核实记录与口径

### 7.1 逐项核实结果

| 项 | 初稿说法 | 核实结果 |
|---|---|---|
| C1 影响面 | 「至多 79 条用例、22 个 `run.bat`」 | **错**。初稿只数了参数里带 `.glb`/`--model` 的用例。按「走模型渲染路径、不在 cluster/cull/lod/dag-top 场景、不带 `--shading` 和 `--selftest`」的精确口径：注册用例 209 条（121 条带 PNG 基线、43 条带 HUD、95 个版本），`run.bat` 356 行、98 个文件 |
| pbr 用例 | 「21 条，全部是直射光时代的」 | **错**。分布在 12 个版本（见 K6）。成立的是没有一条带 `--env` |
| 参考背景缺省 | 「参考是隐藏，缺省反了」 | **错**。参考缺省 `renderEnvironmentMap: true`、`blurEnvironmentMap: true`（`GltfSVApp.js.orig:2620-2623`），启动无覆盖。初稿照抄了 `viewer/main.cpp:3443` 的注释 |
| 参考灯缺省 | 「官方缺省无直射灯」 | 成立，且更具体：只在「资产无灯 且 IBL 关闭 且 `useDirectionalLightsWithDisabledIBL`（缺省 false）」时生成（`GltfSVApp.js.orig:3849-3854`） |
| 参考其余缺省 | 未列 | `toneMap: LINEAR`、`exposure: 1.0`、`iblIntensity: 1.0`、`environmentRotation: 90.0`、`clearColor: [58,64,74,255]`（`:2610-2641`） |
| 家族 1 消费者 | 未核实 | 0 个资产消费者；唯一入口是 native 解码失败的 info 级回退（`scene.cpp:574-585`） |
| slangc 失败保留旧产物 | 未核实 | 构建路径与 `regression.py` 有闸；手工替换 dxil 与热更通道没有闸（见 K5） |
| UE view mode 缺省 | 未定位 | `GameViewportClient.cpp:306` `ViewModeIndex = VMI_Lit`（在 `Runtime/Engine/Private`，点名目录之外）；`VMI_Lit_Wireframe` 在 5.8 被废弃 |
| Carrot 有无 IBL | 只按关键词搜了 render 目录 | 没有 split-sum IBL；天空盒 cubemap 作为纹理绑定，GI 走 hash-grid。是否参与光照未读着色器 |
| bevy 开关裁决 | 未读 | SSR 以 `ScreenSpaceReflectionsPipelineKey` 特化；开关层计划引的注释没找到 |
| bevy / Carrot 退役 | 未查 | bevy 三个 crate `#[deprecated]` 0 处、`legacy` 0 个文件；Carrot `[[deprecated]]` 4 处 |
| 「保形」27/152 | 关键词粗筛 | 逐行分类：87 缺省关说明 / 37 点名对象 / 28 泛指 |
| 零使用旗标 35 | 只扫脚本和配置 | 加上 CMake、C++、JS 源码后为 27；差的 8 个只出现在注释和术语字典文字里，不是测试消费。K6 采用「35 个零使用 + 9 个对齐旗标零命令行消费」的写法 |
| `g_options.y` 双占用 | 引自注释 | 当前代码仍成立（`scene.cpp:15110-15112`） |
| lod/dag 下 pbr 兜底 | 引自注释 | 行为属实：`psCluster`、`psCull` 只调 `shade()` |
| 环境图失败退出码 | 未核实 | 退出码不随 `deviceErrors` 变 |
| `envAng = 0.0f` 探针 | 首次读取时存在 | 并行会话在本次对话期间已还原；其余临时探针仍在 |
| 解析链段数 | 「至少四段」 | 3 个预扫环 + 主链（拆两条） |
| 行号 | 首次读取时记下 | `model.slang` 976 行以后整体 +14；`main.cpp` 名字表与分发段各差 1~3 行。全文已按当前工作树更新 |

### 7.2 口径

- **旗标总数 155**：`viewer/main.cpp` 里以 `a == "--…"` 或 `strcmp(argv[i], "--…")` 解析的字符串字面量，去掉注释里的占位 `--xxx`。
- **零使用**：旗标名作为独立 token 在全仓 `.bat/.py/.json/.ps1/.sh/.txt/.cmake/.cpp/.hpp/.h/.js` 中出现 0 次（排除 docs、thirdparty、build、assets、.workbuddy）。
- **C1 影响面**：从 `viewer/main.cpp` 的 `ViewMode` 分发表解析每个模式的位置布尔参数；不带 `--shading`、`--selftest`，且 `cluster/cullMode/lodMode/dagTop` 全为假的 viewer 调用即受影响。`run.bat` 一侧按续行符拼接后逐行判定，含不比对图像的纯运行行，所以是上界。
- **「保形」152 行**：行内含该词即计，按语义人工分三类，边界上的行（如引用先前里程碑作「保形路线」先例）归入泛指类。
- **未读、未下结论的**：UE 的 IBL 与灯表达；Carrot 天空盒是否参与光照；bevy 的灯表达与退役政策（只验证了当前源码里没有并行旧路径）。
