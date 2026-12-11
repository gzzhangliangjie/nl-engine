# 能力吸收计划：Carrot / bevy 优点收敛（规划稿）

> 状态：**台账（2026-11-26 起草，同日 P0 已落码收口）**。P0 = M-ABS0/1/2/4 四项已实现；KTX2 后排 P1 首位，P1~P3 仍待拍板。本文只把「哪些值得吸收、按什么顺序、哪些不吸收」摊在桌面上，每一项被吸收时才单独立项。
> 定位：跨轨道的**能力吸收台账**，不是里程碑轨；**不建 track、不 claim、不占 wt_pool**。落码时按各里程碑常规口径走。
> 依据：2026-11-25~26 对 Carrot（MIT，596 源文件）、bevy（`0.20.0-dev`，65 crates）与本源仓的定向实读（证据索引见 §9）。
> 硬约束：`AGENTS.md` 三处参考「抄思路不抄代码」（Carrot / bevy 即使 MIT 也不搬代码）；新引入第三方库必须过选型硬闸（宽松许可 + 零构建期依赖 + `VENDOR.md` 溯源）；UE 代码只读不抄。

---

## 0. 结论先行

1. **可增量吸收，但「全部吸收」不成立**——有三类必须排除（§1），其中 lightmap 与「烘焙只烘 BaseColor/Emissive + 实时 GI」的既定路线直接冲突。
2. **维护费是真约束**：单人维护 + 每项特性要跑双后端基线，P1 阶段**一次只推一项**，不并行开三个。
3. **全表只有一条硬依赖**：RenderGraph 必须先于后续「加 pass」类吸收项（否则每个新 pass 都要改一遍命令链）。**2026-11-26 开工闸勘误**：原文「手写屏障」不成立——本仓 barrier 由 NVRHI 状态跟踪 + 绑定 `require` 自动插（`scene.cpp :3383/:4450/:4711/:6941/:10954`）；RenderGraph 的真实收益是声明式编排让加 pass 便宜 + 调试可读，不是省屏障。

---

## 1. 排除项（不吸收）

| 类型 | 具体项 | 理由 |
|---|---|---|
| **架构互斥** | Rust 重写、wgpu 迁移、Vulkan 直写、Mono 脚本、`bevy_ecs` 整体替换 | 与已定的 C++17 + NVRHI 双后端 + dotnet hosting + 自研 ECS 二选一，混用只会双份维护 |
| **路线冲突** | **lightmap**（bevy `bevy_pbr/src/lightmap`） | 2026-11-18 已钉死「烘焙只烘 BaseColor/Emissive，光照实时算」；加 lightmap = 并行维护两套光照管线，负收益 |
| **与已拍板冲突** | **C++ 反射层（bevy_reflect 移植）** | M-SC10（2026-11-14 拍板）已定「C++ 侧零新反射层」：C# `[Prop]` 由 .NET 反射枚举 → POD 描述表 → ImGui 通用面板。侧栏再引入一套 C++ 反射 = 重复建设，且违反「显式优先于隐晦」内核 |
| **重复 / 极低收益** | wgpu 平台广度（Metal/WebGPU/WASM）、VR/OpenXR、教学 samples、parallax、transmission | 本项目 Windows-only；三款游戏（科目二 / Brotato 类 / 广州驾驶）均不碰 VR；后两项对城市驾驶无可感收益 |

---

## 2. P0 · 已承诺，先清（约 4~5 天）

> 2026-11-26 用户拍板：**本轮做 ①②③④（HUD/console 中文 M-ABS4 中途追加提 P0）**（KTX2/BC7 后排到 P1 首位，见 Q5）。参数决定见 §8 已拍板表。轨道 `absorb`（`E:/UE_STUDY_2026/nl-engine-absorb`，`feat/absorb`），里程碑 `M-ABS0`~`M-ABS2` + `M-ABS4`。

| 序 | 项 | 来源 | 收益 | 成本 | 状态 |
|---|---|---|---|---|---|
| 1 | 文件/文件夹对话框（nativefiledialog-extended **v1.4.1**） | 上游 tag `65b2f07`（zlib） | 编辑器/工具链有原生入口 | 0.5d | **M-ABS0 DONE**（DX12 构建 PASS / ctest 189/189 / `help` 实测三命令已注册） |
| 2 | 手柄震动（**仅 XInput**） | 无库，系统 API；结构参考 imgui_impl_win32（MIT） | 驾驶手感/碰撞反馈 | 0.5d | **M-ABS1 DONE**（`pad.rumble/pad.stop` 实测执行；无手柄时按预期返回失败） |
| 3 | 中文 IME（**方案 A 最小接线**：按输入焦点开关 HWND IME + GLFW `WM_CHAR` 提交串；官方 Win32 后端源码已 vendor 备查但不接整套 SystemInterface） | RmlUi 6.3 `Backends/`（MIT，已 vendor 未接线）+ Win32 `ImmAssociateContext` | RmlUi 输入框与 console 都能输中文 | 1d | **M-ABS2 DONE**（DX12/VULKAN 构建 PASS / ctest 189/189 / `--console-exec` 正向路径 rc=0；组合串与候选窗不做） |
| 4 | KTX2 / BC7 纹理压缩 | Khronos KTX2 规范（只读解析）+ Carrot 参考实现；**不 vendor 完整 KTX-Software**（225M 对零运行时解码路线是负收益） | 13km 城贴图显存/采样带宽直接受益 | 1d | **M-RG1 DONE**（2026-11-26）：`nl/core/ktx2` 只读解析 BC7 145/146 + `viewer --ktx2` 右半屏 GPU 原生上传；双后端 BUILD/SELFTEST 18/18、ctest 189/189、保形 12 张 PNG bytes、端到端两后端出图一致；超压缩/cubemap 明确拒绝留后续 |
| 5 | **HUD / console 中文显示**（M-ABS4，用户 2026-11-26 中途追加提 P0） | 自研：ImGui `MergeMode` 把 CJK 合进 Font0（最终方案） | console 日志/输入行、HUD 中文可见 | 0.5~1d | **M-ABS4 DONE**（Font0 ASCII 像素不变；`pbr-direct` 双后端 10/10 bytes 通过，HUD 基线未重拍） |

> **方案收敛记录**：初版设想接 RmlUi 官方整套 `SystemInterface_Win32`，实读发现与本仓 `Impl : RenderInterface + SystemInterface + FileInterface` 多继承冲突、且 `demo.rml` 原本无输入框。用户拍板走 **A 最小接线**：GLFW 3.5 本就把 `WM_CHAR`（含 IME 提交串）转成 `textChars`，只需按焦点开关 IME；组合串/候选窗跟随暂不做。HUD/console 中文与 IME 共用同一开关（`window.setImeEnabled`）。


---

## 3. P1 · 渲染主线增量（按依赖顺序，一次只起一项）

| 序 | 项 | 来源 | 为什么这个位置 | 成本 |
|---|---|---|---|---|
| 5 | **RenderGraph 帧图**（M-RG0 **已落码过闸**，`feat/rendergraph`，双后端 12 张 PNG 全 bytes） | Carrot `render/RenderGraph.cpp` | **唯一的顺序依赖**：先有图，后面所有 pass 都便宜；开工闸勘误——barrier 由 NVRHI 自动插，真实收益是声明式编排（详见 §3 勘误 + `docs/MILESTONES.md` M-RG0 段） | A 薄图已交付；B 全量迁移未采纳 |
| 6 | **clustered lighting** | Carrot `render/ClusterManager.cpp` | 城市夜景/车灯/路灯是天然多光源场景；现固定光源表（LightConstants 96B）撑不住 | 3~4d |
| 7 | **mesh shader 硬件光栅分支** | bevy `visibility_buffer_hardware_raster.wesl` | nanite 性能第二增长点；有软件光栅基线可逐卡对拍 | 3~5d |
| 8 | **Solari 世界缓存 + DLSS RR 降噪** | bevy `bevy_solari/src/realtime/`（`world_cache_*` / `resolve_dlss_rr_textures`） | GI 质量与稳定性：解决探针漏光/闪烁；我们无参考实现对拍 | 5~8d |

> **批注（2026-11-27）**：序 8 **已立项转 `gi-vol` 轨**（worktree `nl-engine-gi-vol`，分支 `feat/gi-vol`）——用户任务书三合一：M-GIV0 froxel 体积雾底座 → M-GIV1 体积光柱 → M-GIV2 Solari 世界缓存 + 降噪（本序），风险最大放最后；降噪改自研 spatiotemporal（DLSS RR 是 NVIDIA 黑盒不可 vendor，bevy 的 resolve 只是配合方），定量验收用 M-PTR0 path tracer（render-p1 轨 @ `77eeb76c`）对拍。

---

## 4. P2 · 工程效率（痛点驱动，非阻塞）

| 序 | 项 | 来源 | 触发条件 | 成本 | 状态 |
|---|---|---|---|---|---|
| 9 | 资产热重载 + 依赖追踪 | bevy `bevy_asset/src/{processor,server,meta,folder}` | 现在改一个资产要重烘全链 | 3~5d | ✅ M-EFF1 落码收口（2026-11-27，`3969e0c1`：core hotwatch mtime 轮询+去抖 / shader 账本 12 shader·10 PSO 失败保旧 / 纹理+场景 json+rml 全文档 / cleanobjs；`--hot-reload` 默认关零像素；双后端 ctest 189/189 ×2 + 回归 30 用例 bytes 一致；挂账 traffic-city 场景、shadow/present 链账本） |
| 10 | C++ 热重载 | Carrot `jet-live`（`Engine.cpp:104~193`） | 改引擎代码必须重启 | 3~5d（Windows 需自研 DLL 热替换） | ✅ 调研收口（2026-11-26 拍板：**不做**——jet-live Windows 死路/Live++ 商业/RCC++ 全仓宏手术/DLL 负收益；C# 层已有 reload-script、用户拍板改投 shader 热更+增量编译依赖洞修复，并入 M-EFF1。报告 `docs/efficiency/EFF2-HOTRELOAD-RESEARCH.md`） |
| 11 | mimalloc | Carrot | 低垂果实，换分配器即可 | 0.5d | ✅ M-EFF0 落码收口（2026-11-26，v3.7.0 vendor + 全局重载单 TU；双后端 189×2 ctest + 保形 bytes 一致 + 350 帧长跑 + dotnet/SDK 三风险实测；**顺带修掉 master 潜伏真 bug**：collectBones 悬空引用（CRT 布局假绿/mi 布局 SEGV）。纪要 `docs/efficiency/EFF0-MIMALLOC-NOTES.md`。实际成本 >0.5d：ASAN 定位链 + 混树排查） |

> **勘误（2026-11-26）**：本稿初版把「反射驱动 Inspector」列为短板，**错了**。`PropertyPanelPlugin`（`editor/plugin.cpp:909`，M-E10 **DONE 2026-11-14**）已是描述表驱动的通用属性面板——`scene.getProps` 拉表、按 float/int/bool/vec3/color/quat/string 渲染控件、`scene.setProp` 写回，新增组件字段只需引擎侧描述表加一行、面板零改动；C# 侧 `[Prop]` 走 .NET 反射（M-SC10）。C++ 反射层已按 M-SC10 拍板不做，故 bevy_reflect 整条路线不吸收（§1）。

---

## 5. P3 · 触发才做

| 项 | 来源 | 触发条件 |
|---|---|---|
| assimp 全格式导入 | Carrot | 美术给 FBX/OBJ 而非 glTF |
| decal / LTC 面光源 / OIT | bevy `bevy_pbr/src/{decal,ltc}` + `core_pipeline/oit` | 具体画面需求（车漆反光、贴花、透明排序） |
| volumetric fog | bevy `bevy_pbr/src/volumetric_fog` | 天气轨要体积光。**已立项转 `gi-vol` 轨 M-GIV0（2026-11-27）**：froxel 体积雾底座先行，体积光柱（M-GIV1）为 froxel 副产品 |
| 超分（DLSS / FSR） | bevy `core_pipeline/upscaling` | 4K 帧率不足 |
| **path tracer 参考实现** | bevy `bevy_solari/src/pathtracer` | **建议提前**：它是 GI 的验收工具，让「看着像」变「可验证」 |
| googletest | Carrot `tests/` | 单测规模再涨 |
| 编辑器剩余能力（资产浏览器 / Dock 布局 / 操作命令化） | Carrot `editor/src/peeler` | 编辑器真给人用（**多选、undo 栈、Properties 面板已有**：M-E13 / M-E10） |

---

## 6. 明确不做

VR / OpenXR、Metal / WebGPU / WASM、Rust 重写、ECS 重写、lightmap、Mono、Vulkan 直写、教学 samples。

---

## 7. 收敛建议（若只做 5 项）

按「收益 ÷ 成本」：

1. **KTX2 / BC7 纹理压缩**（P0-4，最大技术债）
2. **RenderGraph**（后续一切的放大器）
3. **资产热重载**（每天受益的开发效率）
4. **clustered lighting**（城市夜景可用性）
5. **path tracer 参考实现**（不产出画面，但让 GI 从「看着像」变「可数值对拍」）

若要加第 6 项：**mimalloc**（0.5d，低垂果实）。

> 编辑器的属性面板不在候选里——已有（M-E10），见 §4 勘误。

---

## 8. 待拍板清单（清零后才落码）

### 已拍板（2026-11-26）

| # | 问题 | 决定 |
|---|---|---|
| Q1 | NFDe 版本 | **B：另取上游最新 tag** → v1.4.1（`65b2f07`，2026-10-01），vendored `thirdparty/nativefiledialog-extended/` + `VENDOR.md` |
| Q2 | 震动范围 | **A：只做 XInput**（Xbox 兼容手柄）；DualSense HD 震动/自适应扳机列二期 |
| Q3 | IME 落点与范围 | **A：`thirdparty/rmlui/Backends/` + 仅 RmlUi 输入框**；HUD/console 中文另立 `M-ABS4` 候选 |
| Q5 | KTX2/BC7 是否提到 P0 | **B：后排**到 RenderGraph 之后（P1 首位） |
| Q4 | P1 首项 | **RenderGraph（2026-11-26 拍板）**，先 A 薄图；B 全量迁移 / C 纯 DAG 观测均否 |
| Q7 | `M-ABS4`（HUD/console 中文）是否立项 | **已消解**：2026-11-26 用户追加提 P0，随 M-ABS2 同批落码收口 |

### 仍待拍板

> 2026-11-26 全部清零：Q6 用户拍板 **path tracer 提前进 P1**（与 mesh shader 硬件光栅、LTC 面光源同一 wt 一条轨，三项连续做、最后一次性 merge）。理由：本仓 RT 基建全在（BLAS/TLAS/Ray Query + probe/world_cache/`csReferenceGI` 单弹射参考链），bevy_solari pathtracer 参考仅 403 行；产物作为 GI 验收尺，供后续 M-RG 序 8（Solari 世界缓存+降噪）定量验收。体积雾维持 P3 远期（WEA M-WEA2 解析高度雾已覆盖当前需求，等画面要体积光再动）。


另有两条**已知前置**（非选项，落码时必须处理）：
- IME 开启与现有热键冲突：`core/src/window.cpp:178` 现为 `ImmAssociateContext(nullptr)`（防中文输入法抢反引号呼控制台），开 IME 必须同步重做热键通道（0.5~1d）。
- 中文显示缺字体：`assets/ui/fonts/` 仅 `NotoSans-Regular.ttf`（无 CJK），需补 Noto Sans SC / 思源黑体（OFL 1.1，可再分发）。

---

## 9. 证据索引（2026-11-25~26 实读）

### Carrot（MIT，596 源文件，Vulkan 单后端）

| 结论 | 证据 |
|---|---|
| 有聚类光照 | `engine/engine/render/ClusterManager.{cpp,h}` |
| 有帧图 | `engine/engine/render/RenderGraph.{cpp,h}` |
| 有 C++ 热重载 | `jet-live`；`engine/engine/Engine.cpp:104~193`（`optJetLive` / `useCppHotReloading`） |
| 无 D3D12 | `engine/core/cmake_modules/runtime` 全仓 grep 无 DX12 痕迹；渲染走 `engine/engine/vulkan/VulkanDriver` |
| 纹理/内容管线厚 | thirdparty：`KTX-Software`、`bc7enc_rdo`、`assimp`、`OpenEXR`、`MikkTSpace`、`harfbuzz`。**批注（2026-11-27）**：bc7enc_rdo 已立项转 `tools` 轨 **M-TOOL0**（BC7 离线烘焙 CLI，vendor MIT 走选型闸通例；产出端补 M-RG1 只读消费端）；**MikkTSpace 现状确认已清偿（M-TOOL2，2026-11-27 用户拍板不做）**：tinygltf 路线无切线属性，`model.slang:666` 用 ddx/ddy 就地构 TBN（对拍 Filament/bevy 同款支持，已随 PBR 主线收口），切线属性属增强非缺口，meshoptimizer 已 vendor（`meshopt_generateTangents` 备用），要做另立项；assimp 维持 §5 触发才做 |
| 音频厚 | `openal-soft`（HRTF + EFX） |
| 测试为单测 | `tests/core`（15 项）、`tests/engine`；**无像素基线** |
| 编辑器成熟 | `editor/src`：panels / commands / ecs / layers / particle_editor / Inspector。**批注（2026-11-27）**：particle_editor 面板已立项转 `tools` 轨 **M-TOOL1**（本仓 editor 内 ImGui 粒子调参面板，读写 M-PT0~PT5 粒子描述表；落盘格式/面板形态先拍板） |
| 文件对话框现成 | `thirdparty/nativefiledialog-extended`（git `6db343ad341ba2d7166f1a71b5b182a380e5bc08`，2025-06-06；zlib） |

### bevy（`0.20.0-dev`，65 crates）

| 结论 | 证据 |
|---|---|
| meshlet 软件 + 硬件双光栅 | `crates/bevy_pbr/src/meshlet/visibility_buffer_{software,hardware}_raster.wesl` |
| meshlet 剔除三件套 | 同目录 `cull_bvh.wesl` / `cull_clusters.wesl` / `cull_instances.wesl` |
| Solari GI 完整 | `crates/bevy_solari/src/realtime/`：`initial_path` / `restir` / `world_cache_{query,update,compact}` / `presample_light_tiles` / `resolve_dlss_rr_textures` |
| 有 path tracer 参考 | `crates/bevy_solari/src/pathtracer` |
| 资产管线 + 热重载 | `crates/bevy_asset/src/{processor,server,meta,folder}` |
| 渲染广度 | `bevy_pbr/src/{atmosphere,decal,lightmap,ltc,volumetric_fog,ssao,ssr,cluster}`；`bevy_core_pipeline/src/{oit,tonemapping,upscaling}` |
| Windows 默认 Vulkan（非 DX12） | `crates/bevy_render/src/settings.rs:32~35` 注释 |
| 无物理/寻路/网络/脚本 crate | `ls crates`（65 项）中均不存在 |

### 本源仓现状缺口（本次 grep 结论）

| 缺口 | 证据 |
|---|---|
| 无 RenderGraph | `renderer/` 无 `RenderGraph` 符号 |
| 无 clustered lighting | `cluster` 命中均为 nanite 几何簇，非光照聚类 |
| ~~无 KTX2/BC7~~（已补，2026-11-26 M-RG1） | `core/src/ktx2.cpp` 只读解析 + `viewer --ktx2`，GPU 原生 BC7 上传；格式契约见 `thirdparty/ktx-format/VENDOR.md`。完整 KTX-Software 仍未 vendor（零运行时解码路线不需要） |
| 无 decal/lightmap/LTC/OIT/DLSS/FSR | `renderer`/`core` grep 全空 |
| 软件光栅单路径 | `renderer/shaders/visbuf.slang:8` 仅注释引用 bevy 硬件光栅，未实现 |
| 无资产热重载 | 无对应实现 |
| **属性面板已有（非缺口）** | `editor/plugin.cpp:909` `PropertyPanelPlugin`（M-E10 **DONE 2026-11-14**，描述表驱动 + `scene.getProps/setProp`）；`docs/editor/EDITOR-PLAN.md:46` |
| C++ 反射层按拍板不做 | M-SC10（2026-11-14）：C# `[Prop]` → .NET 反射 → POD 描述表 → ImGui；「C++ 侧零新反射层」 |
| 固定光源表 | `LightConstants` 96B（M-TOON 扩充后） |

---

## 10. 变更记录

| 日期 | 变更 |
|---|---|
| 2026-11-27 | **tools 轨立项**（用户任务书，worktree `nl-engine-tools`，分支 `feat/tools`）：M-TOOL0 = bc7enc_rdo 离线烘焙 CLI（本表 §9 bc7enc_rdo 行批注，产出端补 M-RG1 消费端）；M-TOOL1 = 粒子编辑器面板（§9 editor/particle_editor 行批注，落盘格式先拍板）；M-TOOL2 = 挂账清偿（KTX2 超压缩+cubemap——§2 序 4「拒绝留后续」的后续、M-EFF1 shadow/present 热重载账本、MikkTSpace 现状确认）。不排：HRTF/混响、assimp、googletest、编辑器 Dock/undo。 |
| 2026-11-26 | 起草。用户拍板「Carrot/bevy 优点吸收」，本稿为优先级台账；P0 三项参数与 P1 首项待拍板。 |
| 2026-11-26 | **勘误（用户当场指出）**：初版误判「编辑器没有自动属性面板」——`PropertyPanelPlugin`（`editor/plugin.cpp:909`）M-E10 **DONE 2026-11-14**，描述表驱动、新增字段零改面板。已删 P2「反射驱动 Inspector」、将 bevy_reflect 列入排除项（与 M-SC10 拍板冲突）、收敛建议第 5 项改为 path tracer。 |
| 2026-11-26 | **M-ABS0/M-ABS1 收口**：`thirdparty/nativefiledialog-extended/` v1.4.1（Windows 子集 + VENDOR.md）；`nl/core/file_dialog.hpp` + `gamepad.hpp`（公开头零第三方类型）；viewer 控制台 `dialog.open/save/folder`、`pad.rumble/stop`。DX12 构建 rc=0（SELFTEST 16/16）、ctest 189/189、`--console-exec` 实机验证命令注册与执行。链接坑：Win8+ SDK 导入库是 `xinput.lib`（非旧 `xinput1_4.lib`）。 |
| 2026-11-26 | **M-ABS2/4 IME + 中文显示整合**：用户追加「HUD/console 中文」提 P0。收敛为方案 A 最小接线——`window.setImeEnabled(bool)` 按焦点（RmlUi `input` 或 console 输入行）逐帧幂等开关 HWND IMC，默认关保反引号热键；GLFW `WM_CHAR` 提交串本已通到 `textChars`。ImGui 用 `MergeMode` 把 CJK 字形合进 Font0（ASCII 像素不变保基线），RmlUi 用 `LoadFontFace(fallback=true)`。新增 OFL 字体 `NotoSansSC-Regular.otf`（8.33MB）+ `demo.rml` 输入框（rmlui-demo 基线 0 卡）。 |
| 2026-11-26 | **M-RG1 KTX2/BC7 落地**（feat/rendergraph 轨，用户「先做KTX」）：开工闸确认路线——GPU 原生 BC7 上传、运行时零解码、现成 bc7 资产验证；clustered 立项依据被三源证据推翻（Carrot `ClusterManager` 实为几何簇），用户拍板放弃。实现只 vendor Khronos KTX2 **格式契约**（`thirdparty/ktx-format/VENDOR.md`），不搬 225M KTX-Software：`core/src/ktx2.cpp` 只读解析 vkFormat 145/146、scheme=0、2D 单 face，超压缩/cubemap/3D 明确报错。测试卡由现成 Ryfjallet BC7_SRGB cubemap 离线 zstd 解压取 face0 合成（`assets/thirdparty/baseline_refs/textures/bc7_test_sc.ktx2`，512×512 无压缩）。复用 `--compare` 右半屏通道 → `viewer --ktx2` 端到端 GPU 采样。闸：双后端 BUILD OK + SELFTEST 18/18；DX12 ctest 189/189（2 卡 stale nmesh 假红，备份后复验）；pbr-direct 5/5 ×2 + s8.3/mirror-scene 1/1 ×2 全 bytes（12 张 PNG 零漂、kStage 保持 S8.3）；两后端 KTX2 出图目检一致、deviceErrors=0；`server.py --check` rc=0。坑：① VkFormat BC7 = **145/146**（非坊间 100/101）；② viewer 参数梯子贴 MSVC C1061 嵌套上限，`--ktx2` 必须走独立预扫循环，插主梯子即 C1061 编译失败；③ `--repeat until-pass:3` 已内建于 `wt.bat`，重复传参被 cmake 拒。 |
| 2026-11-26 | **M-ABS2/M-ABS4 收口**。闸：DX12 / VULKAN 双后端 BUILD OK（SELFTEST 16/16，DX12 shader 194/194）、DX12 ctest 189/189、`--console-exec` 正向路径 rc=0（`help` 列出 dialog/pad 命令、`pad.stop` 正常、`deviceErrors=0`）、`regression --only pbr-direct` 10/10 bytes（含 HUD 面板双后端逐字节一致，基线未重拍）。坑：① `runScene` 的 HUD cvar 变量是 `viewerHudEnabled`，误抄 `runNormal` 的 `hudEnabled` 直接 C2065；② ctest 二轮跑在旧 `lod-suzanne.*.nmesh` / `fb-suzanne.*.nmesh` 上触发 `nanite-tools` 的 ALREADY COMPLETE 早退，锚字符串变化导致 2 卡假红，14 个产物移入 `build/DX12/modules/nanite-tools/stale-suzanne-20261126/` 后 189/189；③ VULKAN 首次构建撞 MSVC `C1090 PDB API call failed (0x6BE)`，原样重试 rc=0；④ `--console-exec "pad.rumble ..."` 无手柄按设计返回失败并计入错误计数器，会触发 viewer 的零错误验收闸，负向验证需单独跑。 |
