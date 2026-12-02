# COLORSPACE-PLAN — 色彩空间护栏（M-CS0~3，2026-11-29 起草）

> 状态：**M-CS1 已拍板开工（2026-12-02 用户「按建议全取」）**——Q1=A 主线；Q2=CS0 已落地+CS1 本轮；Q3=**改口「CS2 独立小轮排 CS1 后」**（RF3 已收官窗口失守）；Q4=A 挂账；Q5=A K1 先做 K2 挂账；Q6=两条都取。验收/冻结面照 §5。
> 起因：2026-11-29 用户「shader 代码经常在色彩空间转换流程上出问题，有的多转了有的忘转了，能不能用机制解决」→「先出方案排期」。
> 归属：主线 master，不建 worktree（口径同 M-FT）；对话归属登记按 AGENTS 第 0 步，拿到编号后执行。
> 编号：`M-CS` 前缀 2026-11-29 全仓 grep 未占用（`M-SC0~11` 已被 script 轨占用，勿混）。
> 排期位见 §6。碰 shader 的里程碑一律排在 **M-IBL 补收口之后**（`model.slang` 有在途未提交改动，行号已在漂）。

---

## §1 三处参考实读结论（决策前置铁律，2026-11-29 定向实读）

| 维度 | UE 5.8.4（工业终态，只读不抄） | bevy（同代实证） | Carrot（节奏参照） |
|---|---|---|---|
| **CPU 侧类型** | `FLinearColor` 与 `FColor` 是两个类型。sRGB→线性方向：`FLinearColor(const FColor&)` 隐式构造、查表解码（`Math/Color.h:132-137`、`:838-841`），忘不了。线性→sRGB 方向：反向构造函数 **private 且故意不实现**（`:826-834`，注释原话「We don't want people needlessly and implicitly converting」），只能显式调 `ToFColor(bool bSRGB)`（`:867`） | 每个色彩空间一个类型（`bevy_color/src/lib.rs:27`）。各类型经同一个宏实现加减乘除（`lib.rs:197`，`LinearRgba` 与 `Srgba` 都调用）；跨类型没有运算实现、Rust 无隐式转换，所以**跨空间混算编译失败**，必须 `.into()`（`srgba.rs:380,392`） | 无类型区分 |
| **贴图入口** | 资产级 `SRGB` 位（`Texture.h:1571-1573`）+ 资产级「legacy gamma 2.2」开关（`:1580-1581`）→ `TexCreate_SRGB` → RHI 选 sRGB 格式变体（`D3D12Texture.cpp:1169`）→ 硬件在采样时解码。**曲线选哪条是资产属性，不是 shader 决定** | `ImageLoaderSettings.is_srgb`（默认 true，`image_loader.rs:146-176`）→ `Rgba8UnormSrgb` 格式（`image_texture_conversion.rs:60,71`）→ 硬件解码。数据贴图靠约定显式关掉（`pbr_material.rs:418-419,527`），这一层没有校验 | 贴图 `eR8G8B8A8Unorm`（`Image.cpp:200`），shader 不解码，baseColor 直接进 BRDF（`forward-base.fragment.glsl:79`、`lighting/brdf.glsl:67`） |
| **shader 转换函数** | 单源 `GammaCorrectionCommon.ush`（283 行）+ `ColorSpace.ush`。工作色彩空间是编译期 define（`ShaderCompiler.cpp:4282`），连亮度系数都随 define 切（`Common.ush:735`） | 单源模块 `bevy_render::color_operations`，各 pass `import`（`tonemapping_frag.wesl:10`） | 无 |
| **中间 scene color** | 桌面端不带 sRGB 标记，即线性浮点；只有 Mobile 开 sRGB 才加 `TexCreate_SRGB`（`SceneTexturesConfig.cpp:166`） | 主纹理 HDR 为 `Rgba16Float`（`view/mod.rs:997-1001`）；tonemap 入口是否解码由编译期 define `COMPOSITING_SPACE_SRGB` 决定（`tonemapping_frag.wesl:25-29`） | 无 HDR 链 |
| **出口编码** | tonemap 出口传输函数是 shader permutation `OUTPUT_DEVICE_SRGB`（`PostProcessTonemap.cpp:174`、`PostProcessTonemap.usf:119-126`） | tonemap 出口 `linear_to_srgb`（`tonemapping_frag.wesl:42`） | 交换链优先 sRGB 格式（`Window.cpp:435`）；`blit.slang` 的 `gammaCorrect` 开关两个调用点一 true（`LoadingScreen.cpp:113`）一 false（`VulkanRenderer.cpp:1520`） |

**三处共性**：
1. 解码交给硬件（贴图格式带 sRGB），shader 内部全程线性，「忘转」没有发生的土壤。
2. 转换函数只有一份；「转不转」由编译期条件决定，不由运行期开关、也不由各 pass 自定。
3. 域写进类型，跨域必须显式调转换；UE 更进一步把反向隐式转换堵死。
4. 中间 scene color 是线性的，只在出口编码一次。

Carrot 四条都不做，它就是本项目病灶的同款，色彩管理上没有可抄的。

**本项目取舍**：
- 取「单源函数」（UE / bevy 同构）→ M-CS1。
- 取「域进类型」（UE / bevy 同构，Slang 探针可行，见 §4）→ M-CS2。只拦跨域混算，不限制线性域内运算，与 bevy 的宏一致。
- 取「中间线性、出口编码一次」（UE / bevy 同构）→ M-CS3，代价是全量重拍，单独立项。
- 贴图硬件解码是 UE / bevy 通例，但 t0 受 M0.4 冻结基线硬闸（§2 第 2 条）：旧贴图不动，只对新增 sRGB 语义贴图立约定。

## §2 本项目历史约定（本计划不与之冲突）

1. **`SHADER-CONVENTIONS.md:217`**：「正式色彩管理留到后续阶段」，从 M0.4 挂账至今。本线就是来还这笔账。
2. **`MILESTONES.md:1576`**：t0 改 `RGBA8_UNORM_SRGB` 因 M0.4 冻结基线被否。本线不动 t0 格式。
3. **`rt.slang:157-163`**：「gamma 已在 producer 端烤进 scene color，tonemap 不二次 gamma」。主链的 tone mapping 在 producer 的 shader 内完成（`model.slang:898-934`），`psTonemap` 只做 bloom / god rays 合成与直通。M-CS1 维持不动（零像素），只有 M-CS3 才推翻，且须单独拍板（Q4）。
4. **REFACTOR-PLAN M-RF3**（方案 A 下沉 slangh 函数库，零波及约束 = 产物名不变 + bytes 零漂）：M-CS1 的头文件与 M-CS2 的类型化都挂在这条轨道上，不另起机制。
5. **对齐口径**：Khronos viewer 的 `tonemappingShader` 用 `GAMMA = 2.2`（`build/gt-serve/official/GltfSVApp.js:3455`），Babylon `LinearEncodePowerApprox = 2.2`。2.2 幂曲线是对齐口径的一部分，必须保留为命名函数，不得被「统一成精确 sRGB」。
6. **M-FT 计划的两条约束沿用**：viewer CLI 不新增 `--` 分支（C1061 压线）；缺省态 bytes 保形。
7. UE 只读不抄；bevy / Carrot 抄思路不抄代码。

## §3 现状盘点（2026-11-29 工作区快照）

### 3.1 转换点统计（shader 侧 30 处调用 + 3 份重复定义，分布在 11 个文件）

| 类别 | 处数 | 位置 |
|---|---|---|
| 精确 sRGB 解码的定义 | 3 份 | `model.slang:264`、`direct.slang:153`、`material.slang:123` |
| 精确 sRGB 解码的调用 | 8 | `material.slang:188`；`direct.slang:190,466`；`model.slang:514,886,1353,1545,1747` |
| `pow(…, 2.2f)` 解码 | 6 | `direct.slang:518,625,782`；`model.slang:384`；`restir.slang:407`；`probe_gather.slang:359` |
| `* 2.2f`（mode 0 亮度补偿） | 3 | `model.slang:1001,1053`；`material.slang:272` |
| `pow(saturate(…), 1/2.2)` 编码 | 13 | `model.slang:934,1435,1776`；`material.slang:224`；`direct.slang:215`；`rt.slang:152`；`world_cache.slang:351`；`env.slang:530`；`probe_gather.slang:361`；`restir.slang:409`；`ssr.slang:384`；`probe_viz.slang:184`；`probe_atlas_dump.slang:35` |
| C++ 侧 | 2 套 | `scene.cpp:70-82`（查表）、`scene.cpp:1718-1725`（`encSrgb` / `encLin`） |

`model.slang` 行号为起草时快照，随在途改动会漂。

2026-11-30 M-IBL2 追加：新增 1 处临时解码（`model.slang:870-871`，`transmissionBg_` 采样后 `srgbToLinear`），按本口径调用数 30→31；它是 M-CS3 线性化后**必须删除**的补丁（见 `docs/s5/UE-DIFFS.md` D-IBL-1 末句），不是第 31 个永久转换点。

### 3.2 六个病灶

1. **中间 RT 名不副实（结构性病根）**。`hdrSceneColor_` 是 RGBA32F 浮点「HDR」格式，写入端却先 `saturate` 再 `pow(1/2.2)`。每个读它的 pass 都得先去 gamma、加完光再回 gamma。新写一个 pass，按名字把它当线性就是忘转，顺手补一次编码就是多转。
2. **两条解码曲线并存**。精确分段 sRGB 与 `pow(2.2)` / `* 2.2f`，暗部差约 37%（sRGB 0.1 解出来是 0.0100 对 0.0063）。两条都有出处，谁在哪用全靠注释。
3. **同一函数靠人肉同步的副本**，差别只在末行有没有编码。`direct.slang:445-450` 注释原话：「仅末行去掉 pow(1/2.2)；两者须同步维护，改一改另一」。
4. **色彩语义挂在运行期开关上**。`g_mrF.z` 决定贴图值解不解码（`model.slang:514`、`direct.slang:190,466`、`material.slang:188`）；`g_iblChainP.x` 决定 IBL 采样返回哪个域（`model.slang:384`）。
5. **CPU、shader、硬件三种解码各管一段**。t0 是 UNORM 加 shader 手解；ktx2 路径是 `BC7_UNORM_SRGB` 硬件解（`scene.cpp:6335`）；C++ 另有两套。
6. **探针输出域不统一**。diag 直出是线性，成图是编码域，读数要靠校准锚反推（`.workbuddy/memory/2026-11-29.md:77`）。

注释也在漂：`scene.hpp:687,1786,1805` 与 `scene.cpp:4764-4771` 仍写 R11G11B10 / RGBA16F，实际是 RGBA32F（`scene.cpp:5411`，T0 落码期勘误）。域与格式信息靠注释承载的又一个实例。

### 3.3 近两日事故（日志实证）

| 类型 | 事故 | 出处 |
|---|---|---|
| 多转 | baseColor 1×1 兜底贴图双重 sRGB 解码 | `.workbuddy/memory/2026-11-28.md:248` |
| 漏转 | LUT 资产 CPU 解码漏 `toLinearSpace` | `.workbuddy/memory/2026-11-29.md:87` |
| 多点接线 | RGBD 解码逐个接进 pre / preC / sheen / transmission 四个采样点 | `.workbuddy/memory/2026-11-29.md:65` |
| 漏转（第四案） | 透射副本存 gamma 值、消费端当线性 → 前窗泛绿；临时解码只补了 official 路径一个点，legacy 合成 `model.slang:1034-1038` 仍未解码 | `docs/s5/UE-DIFFS.md` D-IBL-1；提交 `01f6b610` |

同族三日四案，已过台账「第二次即升格」的线，登记与升格列入 M-CS0。第四案额外证明：**一个中间缓冲有 N 个消费点，逐点补解码必然漏**；根治只能靠 M-CS3 的线性存储。

### 3.4 scene color 读写方（M-CS3 的改动面，共 14 处，含只读消费方）

| 读写方 | 绑定处 | 现行域假设 |
|---|---|---|
| 主 pass `psScene` / `psMatResolve`（RT 写） | `hdrSceneFb_` / `gtaoFb_` | 写编码值（`material.slang:224`、`model.slang:1435,1776`） |
| 天空 `sky_bg`（RT 写） | `scene.cpp:11286-11301`（`pipelineSkyBg_` 用场景色 `hdrInfo`） | CPU 侧「显示空间终值」直写（`sky_bg.slang:7`） |
| 清屏 | `scene.cpp:5172` | `params.clearColor` 是编码域，shader 侧再解（`direct.slang:518`） |
| RT 链 `blitRtToHdr` | `scene.cpp:4776-4782` | 已编码后直拷（`rt.slang:152`） |
| `psTonemap` | `scene.cpp:4810-4818` | 直通，不编码（`rt.slang:157-163`） |
| bloom 亮部提取 | `scene.cpp:5762` | 阈值作用在编码域亮度上（`rt.slang:200-210`） |
| god rays | `scene.cpp:4993` | 依赖 hdr 为 SRV |
| probe gather compose | `scene.cpp:7616-7618`（t9 SRV + u1 UAV） | 去 gamma、加 GI、回 gamma（`probe_gather.slang:357-362`） |
| ReSTIR compose | `scene.cpp:8745-8748`（t5 SRV + u2 UAV） | 同上（`restir.slang:407-409`） |
| GTAO compose | `scene.cpp:10819`（u1 RMW） | 编码域上乘（`gtao.slang:298-301`） |
| SSR mip 链 + compose | `scene.cpp:9511-9515`、`9857`（u3） | 编码域 |
| 水体背景副本 + compose | `scene.cpp:9882`（t20）、`9909`（u3） | 编码域 |
| 透射背景副本 | `scene.cpp:15631-15638` | 编码域（RGBA32F 存 gamma 值）；消费点 `model.slang:870-871` 已临时解码、`:1034-1038` 未解码 |
| cache viz / GI·irradiance dump | `scene.cpp:9335`（u6）、`8853`、`9371`（u0） | 自带编码（`world_cache.slang:351`） |

## §4 机制方案对比（代价矩阵）

| # | 机制 | 对应病灶 | 三处先例 | 能拦 | 拦不住 | 像素波及 |
|---|---|---|---|---|---|---|
| 1 | 单源头文件 `colorspace.slangh` + scene color 命名入口对 | 2、3 | UE / bevy 单源 | 抄写不同步、曲线写错、各读写点各自假设域 | 调不调、调几次 | 零（纯搬移） |
| 2 | lint 硬闸（写时拦 + 回归 preflight + pre-commit） | 2、3，以及 1 的复发 | 本仓 `check-bat-encoding.py` / `nl_ops_gate` 同族 | 头文件外手写曲线、绕过入口读写 scene color、重复定义 | 语义标错 | 零 |
| 3 | 类型带域（`LinRGB` / `SrgbRGB`） | 3、4 | UE / bevy 类型层 | 忘转、多转、悄悄退回裸 `float3`，全是编译错误 | 数据本身标错域；故意用 `.v` 绕开 | 预期零，须实测 |
| 4 | scene color 线性化 + 出口编码一次 | 1 | UE / bevy 中间线性 | 往返消失，HDR 恢复 | 无 | 全量重拍 |
| 5 | 新贴图硬件解码约定 | 5 | UE / bevy 通例 | 新增贴图不再手解 | 旧 t0 | 零 |
| 6 | 标定卡（绝对像素值断言） | 抓现行 | 本仓 `validation:"qualitative"` 只做定性，本项补定量 | 多转漏转一旦发生，读数即现 | 未覆盖到的边界 | 零 |

**机制 3 的 Slang 探针（2026-11-29，项目自带 slangc 2026.21）**：给线性色与 sRGB 色各定义一个 struct，只给同类型定义运算符，转换必须显式调用。正例 spirv / dxil 双目标 rc=0 零 warning；三个反例全部编译失败：忘转报 `no overload for '+' applicable to arguments of type (SrgbRGB, LinRGB)`，退回裸 `float3` 与多转各报 `type mismatch in expression`。探针只证明「能拦」，真实 shader 迁移后 bytes 是否零漂、要补多少封装，都没验证。探针文件在 `build/cs-probe/`（已 gitignore）。

**机制 6 的数值**：50% 灰（128/255）经 albedo 直出，正确约 127（现行出口是 2.2 幂编码），漏解一次约 187，多解一次约 58。现有回归只比「变没变」不比「对不对」：`cases.json` 的断言键只有 `expectExit` / `expectLog`，其余靠基线图比对。机制 6 主要补机制 3 拦不住的那一类，即 CPU 烘的数据域与 shader 假设的域不一致（兜底贴图那次就是）。

## §5 开发计划（里程碑拆分）

| 里程碑 | 一句话 | 前置硬闸 | 像素波及 |
|---|---|---|---|
| **M-CS0** 护栏工具层 | lint 报告模式 + `expectPixel` + 案发登记 | 无 | 零（不碰 shader / C++） |
| **M-CS1** 标定 + 单源收口 | 标定卡落基线值 → 30 处收进单源头文件 → 闸转强制 | M-CS0 + M-IBL 补收口 | 零（纯搬移） |
| **M-CS2** 类型化迁移 | 随 M-RF3 逐文件下沉时换 `LinRGB` / `SrgbRGB`（**2026-12-02 改口：RF3 收官窗口失守 → 独立小轮**；机制层 + direct 链样例迁移 + 负向闸已落地 tag `cs2`；**批二 ✅ tag `cs2b`；批三 ✅ 2026-12-02：域锚点类型化（shadePbr baseColor 8 使用点 + shadeScenePBR/shadeToonScene albedo/F0/cDiff/lit，ecs-parallel 8/8）——**CS2 整轨 ✅ 三批齐（`cs2`/`cs2b`/`cs2c`），CS3 前置闸全解锁**；深层表达式全量 .v 化残余 = 后续代码按 §2.24 约定自然迁移**） | M-CS1 + M-RF3 排期位 | 预期零（ptr-m0 2/2 + 批二六卡已实测） |
| **M-CS3** scene color 线性化 | producer 写线性，出口编码一次 | M-CS1 + M-CS2 + 无其它在途像素改动 | 全量重拍 |

**M-CS3 立项记录（2026-12-02，Q4=A 拍板「立项挂账，排 RF 收官之后」——RF 已收官，正式立项挂账）**：范围 = §3.4 读写点 14 处语义改线性 + sceneColorLoad/Store 入口对改恒等 + 出口编码一次 + §5 量纲清单逐项核对（bloom 阈值/god rays/邻域 clamp/天空清屏常量/diag 直出）+ 全量基线重拍 + kStage bump。**前置硬闸**：M-CS2 批二完成（类型化迁移先收口）+ 无其它在途像素改动 + K1/K2 跨重拍不变量在线（已就绪）。开工需再次拍板（重拍面确认）。

**✅ 2026-12-02 落码+重拍收官（用户「开整」拍板）**：tag `cs3` @ f6307c37（MILESTONES M-CS3 节）。全链线性化落地（写方 9 处/读方 4 处/出口 2 处：psTonemap/psRtPresent）+ K1 双链线性直写改口（128 不变量）+ 透射补丁删（plan §3.1 M-IBL2 追加行清偿）+ kStage bump S8.4（s8.4 版本卡 K3 白体线性直写）+ 基线重拍闭环收敛（223 卡 reshoot 446/446 → 复验 1455/1460，散点全绿）。K3 白体常数 env 卡 = 线性化理论判定卡（136 = 0.25^(1/2.2)×255 精确值，跨重拍不变量）。**CS 线全轨 ✅（M-CS0/1/2/3）。**

### M-CS0 — 护栏工具层（零波及）

- **目标**：存量清单机械化；回归框架具备「绝对像素值」断言能力；案发登记补齐。
- **内容**：
  1. `modules/test-framework/check-colorspace.py`（与 `check-bat-encoding.py` 同族），**报告模式**。规则三条：CS1 手写曲线（`pow` 里的 2.2 / 2.4、`* 2.2f`、`0.4545`、`12.92f`、`0.04045f`）；CS2 绕过命名入口直接读写 scene color；CS3 同名转换函数重复定义。输出人读表与 `--json`。
  2. `regression.py` 与 `showcase/server.py` 新增 `expectPixel`（同一套语义）：`x` / `y` / `rgb` / `tol`，缺省容差 ±1/255。
  3. `docs/流程禁手台账.md` 登记 §3.3 三案（「色彩域转换」族），按升格流程给出 AGENTS 禁令候选。
- **验收判据**：工具卡三条（`--help` 退出 0 / 干净样例退出 0 / 违规样例退出 1）；`expectPixel` 在既有基线 PNG 上正向通过、超容差负向拦住；shader 与 C++ 零改动；收口全量总闸 ALL GREEN（工具版本零渲染影响的证明）。
- **交代物**：工具版本卡 `cs-lint`（tag 用名字，不占编号）+ 证据图 `example/cs-lint/`（由 `--json` 真实输出生成的违规分布图，即「收口前」半张）+ `docs/COLORSPACE-TOOLS-GUIDE.md`。
- **冻结面**：`renderer/`、`viewer/`、`core/` 全部。

### M-CS1 — 标定卡 + 单源收口 + 闸转强制（零像素变化）

- **目标**：先给「对不对」一个锚，再把 30 处转换点和 §3.4 的 scene color 读写点各收成一处，最后让闸从报告变成拦截。
- **内容（顺序即依赖，不许倒）**：
  1. **标定卡 K1**：共享着色模式表（`g_options.x`，现 0 / 1 / 2 / 5）新增常驻「albedo 直出」，model 与 material 两条路径同一语义；模式号待 M-IBL 收口清退 TEMP 12~14 后分配。50% 灰 fixture，`example/cs-calib/` 版本卡，`expectPixel` 断言，双后端同值。**必须先于任何搬移落基线值。**
  2. `renderer/shaders/colorspace.slangh`：`srgbToLinear` / `linearToSrgb`（精确分段）、`gamma22Encode` / `gamma22Decode`、`legacyBrighten22`。删 3 份抄写，30 处调用点改走命名函数，运算体逐字符不变。
  3. `sceneColorLoad()` / `sceneColorStore()` 命名入口对，内部就是现在的 `pow(2.2)` / `pow(1/2.2)`；§3.4 的读写点全部改走入口。
  4. CMake：新增 `_COLORSPACE_COMMON`，各 shader 的 `_SHADER_EXTRA_DEPS` 一次改齐（`CMakeLists.txt:898-899` 注释：DEPENDS 列表一变 NMake 全判过期）。
  5. lint 切强制：三条违规即退出 1；接入回归 preflight（`regression.py:388` 同款）、pre-commit、会话 hook（照 AGENTS 并行轨道第 9 条维护铁律四步）。
  6. 固化：SHADER-CONVENTIONS 新增「色彩空间约定」节；`UE-DIFFS.md` 新增一条（t0 不走硬件解码 = 有意简化，升级条件 = M0.4 冻结基线解冻）。
- **验收判据**：K1 像素值搬移前后同值，双后端 bytes；`--only` 抽 4 卡双后端 bytes 零漂（nanite 城 / GI / pbr-direct / IBL 各一）；lint 存量违规 30 → 0；收口全量总闸 ALL GREEN；`server.py --check` 退出 0（kStage 不 bump，只证旧阶段没回归），新卡由 `example/cs-calib/run.bat verify` 与 `--only cs-calib` 双机械校验。
- **交代物**：渲染版本卡 `cs-calib`（基线 PNG 肉眼核验 + run.bat + cases.json）；工具卡 `cs-lint` 更新为强制模式三条 + 前后对比证据图；MILESTONES 四栏；§5 第 6 条的固化文档。
- **冻结面**：像素输出、kStage、t0 格式、全部 RT 格式与绑定布局、CB 布局。

### M-CS2 — 类型化迁移（随 M-RF3 执行）

- **目标**：把「忘转 / 多转」从 review 靠眼睛变成编译错误。
- **内容**：M-RF3 把函数下沉到 slangh 时，颜色变量 / 参数 / 返回值改 `LinRGB` / `SrgbRGB`；转换只经 `toLinear` / `toSrgb`；补 `saturate` / `lerp` / `max` / `min` / `abs` 薄封装；CB 字段保持 `float3` / `float4`，在边界显式构造。粗估约 75 处颜色声明，集中在 `model.slang`（33）、`direct.slang`（13）、`material.slang`（7）。
- **验收判据**：沿用 M-RF3「产物名不变 + bytes 零漂」；新增负向编译用例（仓库放含三种混用的 fixture，ctest 双后端各一条，断言 slangc **必须失败**），证明护栏一直在线。
- **回退**：bytes 漂了就退回 M-CS1 形态，只留 lint。

### M-CS3 — scene color 线性化（结构根治，基线重拍）

- **目标**：§3.2 第 1 条病根整个消失，顺带恢复真 HDR（现在直光在编码域被 `saturate` 裁到 1.0，HDR RT 里存的其实是 LDR 内容）。
- **内容**：producer 写线性；入口对内部改恒等；显示变换只在出口做一次；清屏色与天空常量统一到线性域。
- **RT / 绑定 / 格式**：不新增 RT，`hdrSceneColor_` 保持 RGBA32F（线性化后 FP32 对字节保形仍然必要，T0 口径），绑定布局零变化，改动全在 §3.4 读写点的语义。
- **量纲随域变化的参数**（逐项核对，漏一个就是一次新的忘转）：bloom 阈值、god rays、ReSTIR 与时域滤波的邻域 clamp、天空与清屏常量、diag 探针的线性直出。
- **基线改动面**：所有经过 scene color 的渲染版本卡需重拍并 bump kStage；预期覆盖 T0 之后的全部主线版本与 GI / bloom / god rays / 水体等穿插卡。K1 是跨重拍的不变量。
- **验收判据**：K1 像素值不变；HDR 恢复实证（直光大于 1.0 的场景加间接光后不再裁切，新增 pair 用例）；全量总闸。
- **排期**：待 Q4。

## §6 排期

**现状总闸**（`docs/REFACTOR-PLAN.md:95-101`）：M-IBL0 补收口 → M-EFF3 → M-FT0~3 → M-RF0 → M-RF1 → M-RF3 → EFF1 验收收尾 → M-RF2。

**建议插入**：

M-IBL 补收口 → **M-CS0 → M-CS1** → M-EFF3 → M-FT0~3 → M-RF0 → M-RF1 → **M-RF3（内含 M-CS2）** → EFF1 验收收尾 → M-RF2 → **M-CS3（待 Q4）**

**硬约束**（除这四条外皆可穿插）：
1. 碰 shader 的 M-CS1 / CS2 / CS3 必须在 M-IBL 补收口之后。`model.slang` 有在途未提交改动。
2. M-CS1 必须早于 M-RF3。RF3 搬的是收口后的代码，否则 30 处转换点跟着函数搬完家还要再收一遍。
3. M-CS2 只随 M-RF3。它要的就是「逐文件下沉」这个机会，单做等于把 shader 再翻一遍。
4. M-CS3 必须在 M-CS1（入口对已收口）与 M-CS2（类型化完成）之后，且期间无其它在途像素改动。它要重拍全量基线，与别的像素改动叠在一起会让重拍归因不清。

**可穿插说明**：M-CS0 与 M-EFF3 / M-FT 完全正交（只动 `modules/test-framework` 与 docs），想先推 EFF3 的话两者可并行。M-CS1 与 M-FT 有文件重叠（`model.slang` / `env.slang`），不并行。

**粗估规模**（按改动面估，非承诺）：M-CS0 约 1 天量级；M-CS1 约 2~3 天量级；M-CS2 随 RF3；M-CS3 约 1 周量级，另加全量重拍。

## §7 待拍板项

| # | 问题 | 选项 | 建议 |
|---|---|---|---|
| **Q1** | 编号与归属 | A `M-CS0~3`，主线不建 worktree；B 挂 M-RF 名下作子项；C 独立 `feat/colorspace` worktree | **A**。M-CS1 / CS3 动 shader 与基线，按 VSM / TSR 先例留主 worktree；M-CS0 虽是纯工具，拆出去反而多一次 merge |
| **Q2** | 起步范围 | A M-CS0 + M-CS1 连做；B 只做 M-CS0；C 连 M-CS3 一起立项 | **A** |
| **Q3** | M-CS2 类型化 | A 随 M-RF3 做，bytes 漂则退回；B 不做，只靠 lint | **A** |
| **Q4** | M-CS3 结构根治 | A 立项挂账，排 RF 收官之后；B 暂不立项，只留入口对作垫脚石；C 提前到 M-FT 之前 | **A**。IBL 对齐在途，现在重拍基线会与对齐工作互相干扰 |
| **Q5** | 标定卡形态 | A 只做 K1 albedo 直出；B K1 + K2 常数环境白体（IBL 域）；C 不加常驻模式，只做函数级向量自测 | **A 先做，K2 挂账**，待 IBL 收口后补 |
| **Q6** | 配套约定 | ① CPU 侧单源 `core/colorspace.hpp` + 向量表自测；② 新增 sRGB 语义贴图一律 `_SRGB` 格式，shader 不手解 | **两条都取** |

## §8 验收与交代物策略

- 沿用既有纪律：缺省 = 现状缺省 → 历史基线零漂；日常 `--only` 抽 2~4 卡，全量总闸只在收口跑一次。
- kStage 在 M-CS0 / CS1 / CS2 不 bump（零像素里程碑），新卡走 `run.bat verify` + `--only` 双机械校验；只有 M-CS3 bump。
- 开工闸：每个里程碑开工时重读 §1 对应行的原文，不复用上一里程碑的证据（证据与模块一一对应）。
- 双后端：Slang 探针已过双目标；正式迁移的每个里程碑都要 DX12 与 Vulkan 同时通过，并写明 bytes / near / FAIL 哪一档。

## §9 风险与回退

| 风险 | 应对 |
|---|---|
| M-CS1 纯搬移理论上零像素，但 include 与内联可能扰动指令调度 | 先用 `--only` 单卡试搬一个文件再铺开；漂了定位到具体文件，不改判据 |
| M-CS2 bytes 漂移 | 退回 M-CS1 形态 |
| lint 误报 | 白名单显式登记在脚本头部；逃生口 `NL_CS_ALLOW=1`，与既有 hook 同款 |
| CMake DEPS 一次改动触发全量重编 | 一次改齐，不分散提交 |
| 热更账本（EFF1）按 `.slang` stem 记账，`.slangh` 改动触发哪些 shader 重编未核 | 在 EFF1.6 落地时核对；M-CS1 不承诺头文件热更 |
| M-CS3 量纲随域变化的参数漏核 | §5 M-CS3 清单逐项打勾；K1 / K2 与 lint 的 CS2 规则兜底 |

---

## 附：起草本轮实读清单

- **本项目**：`renderer/shaders/` 全部 `.slang` 的转换点（grep + `material.slang` / `probe_gather.slang` / `model.slang` 关键段原文）；`renderer/src/scene.cpp` / `scene.hpp` 的 scene color 绑定处；`docs/SHADER-CONVENTIONS.md:176-220`；`docs/MILESTONES.md:196-198,1565-1578`；`docs/IBL-ALIGN-POSTMORTEM.md` 全文；`docs/REFACTOR-PLAN.md` 全文；`docs/FEATURE-TOGGLES-PLAN.md` 全文；`docs/ROADMAP.md:28-61,175-181,263-320`；`docs/efficiency/EFF1-HOTRELOAD-PLAN.md:24-56`；`docs/流程禁手台账.md` 头部；`.workbuddy/memory/2026-11-28.md:243-258`、`2026-11-29.md:44-89`；`modules/test-framework/regression.py:150-366`、`check-bat-encoding.py`、`showcase/server.py` 函数表；`CMakeLists.txt:692-725,892-940`。
- **UE**（只读）：`Shaders/Private/` 的 `ColorSpace.ush`、`ColorUtils.ush`、`GammaCorrectionCommon.ush`、`Common.ush:724-746`、`PostProcessTonemap.usf:110-127`；`Core/Public/Math/Color.h`；`Engine/Classes/Engine/Texture.h`；`Engine/Private/SceneTexturesConfig.cpp:160-169`；`PostProcess/PostProcessTonemap.cpp`；`RHI/Public/RHIDefinitions.h`；`D3D12RHI/Private/D3D12Texture.cpp`；`Engine/Private/ShaderCompiler/ShaderCompiler.cpp:4282`。
- **bevy**：`bevy_color/src/lib.rs`（含运算符宏）、`linear_rgba.rs` / `srgba.rs` 的 impl 表；`bevy_render/src/color_operations.wesl`、`view/mod.rs:986-1013`；`bevy_core_pipeline/src/tonemapping/tonemapping_frag.wesl:15-45`、`blit/blit.wesl`；`bevy_image/src/image_loader.rs:140-178`、`image_texture_conversion.rs`；`bevy_pbr/src/pbr_material.rs`。
- **Carrot**：`engine/engine/render/resources/Image.cpp:182-203`、`Window.cpp:428-446`、`LoadingScreen.cpp:108-117`、`VulkanRenderer.cpp:1520`；`engine/resources/shaders/blit.slang`、`forward-base.fragment.glsl`、`includes/materials.glsl`、`lighting/brdf.glsl`。
