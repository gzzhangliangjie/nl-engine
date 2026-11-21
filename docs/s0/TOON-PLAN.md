# 穿插项计划：卡通着色 ramp + 描边（tag：`toon`）

> 状态：**已落码并验收（2026-11-22，tag `toon`）**。开工时按本页执行，落码期共 5 处勘误（下方 4 处开工勘误 + 落码期 1 处见文末）。
> **开工前勘误（2026-11-22，核对当前代码后修，共 4 处）**：
> 1. **shading mode 5 → 6**：5 已被 pbr-direct 占用（`model.slang` mode 5 = shadePbr），且 S7 visbuf 材质反解也用 5；toon 取 **6**，`kShadingCount` 6→7。同理 mode 6 分支只进 `psMain`（与 pbr 同款 binding 作用域：需要 b1）。
> 2. **b1 `LightConstants` 已存在**（pbr-direct 里程碑建的，80B：lightDirW/lightColor/cameraPos/…），「谁先做谁铺」条款落空，toon 直接复用，**不新建 cbuffer**。
> 3. **描边外扩改世界空间**：原计划 view space 外扩需要 view 矩阵，而 b0 `SceneConstants` 只有 `g_mvp`/`g_model`（160B 禁整块 memcpy，不加字段）。世界空间 `pos + worldNormal * width` 再 `mul(g_mvp,…)` 用现有矩阵即可达成同一「等世界宽度」语义，零 cbuffer 改动。
> 4. **kStage 不 bump**（保持 `S8.3`，M9.0 先例）：bump 会波及全量 `--hud` 基线重拍（M-CLEANUP3 刚清零 199 FAIL，代价不成比例）；`example/toon` 新卡按 M9.0 口径 `run.bat verify` + `regression.py --only toon` 双机械校验，`--check` 只证明旧阶段无回归。
> 定位：主线「穿插项」，与 Nanite/Lumen 研究目标零耦合、纯展示性，随时可插（或排 P7 与 S14 同类）。
> 成本最低：只改 shader 分支 + 同一 render pass 里多一个 draw，pipeline 复用 M0.8 的组合表扩一档。
> 硬规则不变：example 归位 + cases.json + `--check` 退出 0；tag 用名字 `toon`，不占 m0.* 编号。

## 为什么是它（背景）

- 「多类型渲染展示」是框架的验收目标之一：同一份 `.slang` 出 SPIR-V + DXIL、双后端渲染**风格化画面**，比 PBR 更能证明管线不绑死「物理渲染」一种语义。
- M0.8 的 shading 分支（`g_options.x`）+ pipeline 组合表已把地基打好：卡通着色 = 新分支 + 描边壳 = 新 pipeline，两处都是纯增量。

## 做什么

### 1. `model.slang`：shading mode 5 = `toon`

- 阶梯漫反射：`NdotL` 经**三段阈值**量化（`0.0 / 0.5 / 0.85`，暗/中/亮三档），阈值写死 shader 常数——保证确定性（截图回归可用）。
- 阶梯高光：Blinn-Phong `pow(NdotH, spec)` 后 `step(0.5, ...)` 二值化。
- 边缘光 rim：`pow(1 - saturate(NdotV), 3)` 加进亮部。
- 光方向/颜色复用 **`b1` `LightConstants`**（与 PBR 穿插项共享同一份 cbuffer 基建；**若 toon 先开工，由 toon 建这个 b1，PBR 沿用**——谁先做谁铺，别各建一份）。**不塞进现有 `SceneConstants`**（严格 160 B + 禁整块 memcpy 的老规矩）。

### 2. 描边：同一 render pass 第二个 draw（背面外扩壳）

- 顶点外扩：view space `pos.xyz + normal * width` 再投影——**等世界宽度**，实现最简、确定性最好；等屏宽（clip space `pos.xy += normalView.xy * width * pos.w`）留作可选进阶，先不做。
- Pipeline：新增第 5 套 `outline`（`CullMode::Front`——项目剔除约定是反直觉的：CCW 外表面被判 back，描边壳要画背面壳，验收时先拿一个球确认露出来的是轮廓再上 Suzanne）。
- 绘制顺序：**outline 先画并写深度，正常面后画盖掉内侧**——只露轮廓；顺序反了内侧描边会残留。
- 描边颜色写死 shader 常数（近黑），不进 cbuffer。

### 3. 参数与 HUD

- `--shading toon` 合法值入枚举，非法值照旧 exit 1；`--outline <宽度>` 默认 0 = 关（与 `--shading toon` 独立：描边也能叠在 textured/PBR 上展示）。
- HUD：shading Combo 加 `toon` 项；outline 复选框视面板高度决定（上限 510，加完 960×540 实拍确认不裁底——M0.6~M0.8 三连教训）。

### 4. example 归位（老流程）

- `example/toon/`：`--shading toon` 双后端基线 + `--shading toon --outline 0.02` 描边对照 + `run.bat` + cases.json；`kStage` 改 `toon`；`server.py --check` 退出 0。

## 验收判据

1. `--shading toon`（含描边开/关）双后端出正确画面、`deviceErrors=0`、调试层零输出。
2. **不带新参数行为与 M0.8（或当时的最新主线版本）完全一致**：Suzanne `--no-hud` 基线 MD5 不变，selftest 全过。
3. 描边宽度参数变化肉眼可见且随距离缩小（等世界宽的预期行为）；三段色阶边界清晰。
4. `model.slang` 单源出 SPIR-V + DXIL，魔数 selftest 照旧覆盖。
5. `example/toon` 归位 + cases.json + `--check` 退出 0。

## 踩坑预判

- **硬边裂缝**：Suzanne 有硬边（顶点法线在棱处被拆分），顶点沿各自法线外扩会在硬边处撕开描边。属已知现象，**先记录不修**——按位置索引合并法线是 S1 meshlet 的事，穿插项不提前铺。
- **剔除方向**：项目 `setFrontCounterClockwise(true)` 的语义下，`CullMode::Front` 才是画背面壳；先用球体验证，再上带硬边的模型。
- **深度顺序**：outline 必须先画（写深度），反了内侧残留描边。
- **确定性**：阈值/描边宽度/光向全部常数或 CLI 固定值，无常数传播问题，截图回归可用。
- **HUD 面板高度**：加 combo 项不增行，复选框/滑条会增行——加完必拍 960×540。

## 不做什么（边界）

- 不做 SDF 脸影、分材质 ramp、顶点色控制线宽（Brioche-Puppet 级进阶，真做卡通项目时另立门户）。
- 不做后处理描边（Sobel on depth/normal）——需要离屏 RT，那是 S7+ 的基建。
- 不做描边抗锯齿 / 抖动；三段色阶不做平滑过渡（smoothstep 混合留作可选进阶）。

## 卡住翻哪

- 卡通整体做法与描边：`HanetakaChou/Brioche-Puppet`（卡通节）；Unity Chan / UTS 文档当通用做法对照。
- 光栅光照基础（NdotL/NdotH/NdotV 全在）：zauonlok/renderer 的 Blinn-Phong shader，C89 可逐行读。
- NVRHI pipeline / cull 语义：`thirdparty/nvrhi/doc/ProgrammingGuide.md` + 本项目 `docs/SHADER-CONVENTIONS.md` §2（剔除方向老坑已写死）。

## 落码期勘误与实锤（2026-11-22）

5. **新增 Vulkan 对象必须进 Scene::shutdown 清单**（S15 UAF 纪律，本轮实锤复发）：pipelineOutline_/outlineBindingLayout_/outlineBindingSet_/vsOutline_/psOutline_ 首版漏登记 → Vulkan 侧**退出段错误 139**（对象析构晚于 vkDestroyDevice → UAF；DX12 侧不崩所以双后端差异极具迷惑性）。鉴别链：`--mode cull`（不建 outline 管线）exit=0 → normal exit=139 → 补 shutdown 清单后全 exit=0。机理与 scene.cpp「中性兜底纹理」注释同款（仅创建不绑定也复现）。

### 验收实测
- `--shading toon` / `--outline 0.02` / HUD / textured 不变量 + selftest：regression --only toon **10/10 全 bytes**；textured 双后端 MD5 = `7e528087…` 与 m0.4 冻结基线逐字节一致（mode-0 路径零波及实锤）。
- selftest 双后端 16/16，产物 180/180（166→180：实际清单含 toon 4 项；历史计数注释与实数有出入，以 selftest 输出为准）。
- 双后端间 1px/Δ1 属 near 档 GPU 取整噪声（pbr 现行基线同档；回归 near=PASS 口径）。
- 退出段错误（Vulkan）系本穿插项引入，已在收口前修复，非环境既象（首拍误判为环境级，shutdown 清单补齐后 cull/normal/toon 全 exit=0）。
- 全量总闸：见 MILESTONES M-TOON 条目（tag 放行闸）。

## 「全做」扩充（2026-11-22，tag `toon` 之上追加，用户拍板「全做 继续」）

计划页三条可选进阶全部落地：

1. **`--toon-soft <e>` 色阶软过渡**：b1 LightConstants 尾部追加 `toonParams[4]`（80B→96B，static_assert 同步；direct/material/ssr 三处 shader 仍声明 80B 前缀 = 合法子集，声明范围 ≤ 缓冲即可）。`shadeToon()` 里 e≤0 走原三元硬阶梯分支（逐字节保形；不用 smoothstep(同值,同值)——除零 NaN）；e>0 时两个阈值各取 ±e 半宽 smoothstep 混合（0.35/0.70/1.0 档位不变）。
2. **`--outline-clip <w>` 等屏宽描边**：`g_options.w` 符号位编码（负=等屏宽，abs=宽；CPU FrameParams.outlineWidth 恒正值）。vsOutline 里 w<0 分支：clip 空间沿投影法线方向外扩，NDC 偏移恒 = |w| 与视距无关；法线近平行视线（d≈0）显式分支落 (0,0) 防除零 NaN。与 `--outline` 后到者生效（同一 CPU 字段）。
3. **推送**：代理端口每会话漂移 + 本轮 59855 拒连 → `toon` tag + feat/game 批次推送继续挂起（core.sshCommand 旧端口 61314 已失效，推前须按当时 $http_proxy 重写）。

验收：缺省值（不传新旗标）既有 toon/outline/hud/textured 基线逐字节保形（e=0 硬分支 + w>0 原外扩路径）；新增 toonsoft/outlineclip 两卡双后端基线 + regression --only toon 扩至 7 卡。
