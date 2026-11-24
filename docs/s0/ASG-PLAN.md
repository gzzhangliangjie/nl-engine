# 穿插项计划：对标鸣潮 ASG 三期轨（tags：`asg-m0` / `asg-m1` / `asg-m2`）

> 状态：**计划页（2026-11-22 立项，用户拍板「按三期计划推进，先不做 MRT GBuffer」）**。落码尚未开始；文末「开工前拍板清单」清零后才动 M-ASG0 第一行代码。
> 定位：**B 类穿插项**（`PARALLEL-TRACKS.md` §0 铁律：渲染研究不另开并行线，插主线任意两步之间）——**不建 track、不 claim、不占 wt_pool**，沿用 M-TOON 同款模式：主线直接落码 + tag 名不占 m0.* 编号。
> 消费方：三游戏③（广州开放世界驾驶）的角色观感；广州城场景可随时 `--shading toon` 全城切卡通（今天已支持，见文末「现状已支持」节）。
> 权威对照：鸣潮 = UE4.26 + Deferred + SSR/GTAO + TOD 曲线角色亮度 + 独立角色打光管线（Epic 官方开发者访谈实锤，2026-11-22 核）。

## 为什么是它（背景）

- 对标鸣潮五件套里，引擎已有大半场景侧底座（SSR、bloom、godrays、WEA 天气、vis buffer deferred 族）；缺口集中在**角色侧**（卡通材质表现、角色/场景光照分离）与 **GTAO**。
- 本轨把这些缺口按「旗标门控、缺省关、基线保形」的穿插项节奏补齐；**MRT GBuffer 全量转换用户已拍板不做**——vis buffer 的 instance/cluster ID 反而是角色光照分组的地基。

## 三期总览

| 期 | 里程碑 | 内容 | 新增 GPU 对象 | kStage |
|---|---|---|---|---|
| 一 | **M-ASG0** | toon 三小项（ramp 贴图 + 暗部偏色 + 描边色）+ 阴影硬件比较采样（旗标 `--shadow-hw`） | ramp 纹理 + outline 色 CB（各×2 后端） | 不 bump |
| 二 | **M-ASG1** | per-object shading mode（角色 toon/场景 pbr 混渲）+ per-object 光照组 + TOD 曲线 | instance 属性表 buffer ×2 | 不 bump |
| 三 | **M-ASG2** | 法线/材质附属 RT + GTAO compute + （可选）PCSS blocker 搜索 | 法线 RT + GTAO 管线三件套 ×2 | 不 bump |

全程旗标缺省关：**既有 1286 用例 bytes 基线逐字节保形**是每一期的硬验收条款（M-TOON 先例：textured MD5 与 m0.4 冻结基线一致）。

---

## M-ASG0 · 一期（toon 三小项 + 硬件 PCF）

### 1. ramp 贴图（`--toon-ramp <file>`）

- 1D LUT（256×1 RGBA8）替代 shadeToon() 硬编码三段阈值；不给文件时走现有三段分支（逐字节保形）。
- **资产格式倾向 raw 二进制 ramp 文件（256×RGBA，工具生成）而非 PNG**——零新依赖（免 stb_image 核对）、确定性最好；PNG 路线待开工核对 vendored 库后再定（见拍板清单 Q1）。
- 纹理绑定：scene b1 绑定布局找空闲 t 槽（开工第一步按 `SHADER-CONVENTIONS.md` 资源偏移表核对，SPIR-V shift 256/0/128/384 纪律不变）。
- 上传走既有 staging 路径；新纹理进 Scene::shutdown 清单（S15 UAF 纪律）。

### 2. 暗部偏色（`--toon-tint <r,g,b[,strength]>`）

- b1 LightConstants 尾部追加一个 float4（RGB + strength）→ **96B→112B**，static_assert 同步；direct/material/ssr 等声明 96B 前缀 = 合法子集（M-TOON「全做」先例同款）。
- shadeToon() 暗部档颜色 = ramp 结果 × mix(白, tint, strength)；strength=0 走原路径（保形分支）。

### 3. 描边色（`--outline-color <r,g,b>`）

- 描边色从 shader 常数改为 uniform：**outline 专用小 cbuffer（16B：rgb + pad）加进 outline 绑定集**，不碰 SceneConstants（严格 160B + 禁整块 memcpy 禁不动）。
- 缺省近黑 = 现行为；psOutline 读该 CB。
- CPU 侧 FrameParams 尾部追加字段（缺省 0 保形），每帧 volatile 覆写；新增 CB 进 shutdown 清单。

### 4. 阴影硬件比较采样（`--shadow-hw`）

- 现状（实读 `model.slang`）：M-E1b.4 = R32F MIN 混合 nearest 深度 + 坡度缩放 bias + 手工 3×3 texel Load 平均；无硬件比较采样、无级联。
- 升级：`SamplerComparisonState`（NVRHI CompareFunc::LessEqual）+ `SampleCmp`，3×3 tap × 硬件双线性 = 有效 6×6 核；bevy `shadow_sampling.wesl` 口径（HW 2×2 PCF 打底 + 可选 PCSS）。
- **预判坑（开工第一实验）**：R32F MIN 混合图能否挂比较采样器——DX12 侧 R32F SRV 合法，Vulkan 侧若 format 不支持 depth-compare 降级为「hw 旗标仅提示，回落手工 3×3」并在验收注明；绝不为此改阴影图格式（那是 S15 VSM 的地盘）。
- 旗标缺省关 = ecs-e1b 阴影 bytes 基线不动；**这是 M-ASG0 唯一可能碎老基线的点，门控是硬闸**。

### 5. HUD / example / 验收

- HUD combo 不加行（shading/toon 项已有）；新增旗标不进主参数梯子（MSVC C1061 预扫环纪律，M-TOON 两犯教训）。
- `example/asg-m0/`：toon-ramp/tint/outline-color/shadow-hw 四新卡双后端 + run.bat verify + `regression.py --only` 全 bytes + 老 toon 7 卡保形复验 + selftest kArtifacts 登记（ramp 相关 shader 入口若有新增）。
- tag `asg-m0`：MILESTONES 四栏 + 全量总闸一次。

---

## M-ASG1 · 二期（角色/场景分离 + TOD + 城市 toon）

### 0. psScene toon 分支 + ECS 路径描边壳（2026-11-22 用户拍板：城市 toon 挪二期，此处为基座）

- psScene 顶部加 mode==6 分支（mode 从 b0 g_options.x 读，CPU 已写入 scene.cpp cb.options[0]）：toon 场景着色（键光 = 灯缓冲第一盏方向灯 + ambient，ramp/偏色复用 b1 扩展），缺省 mode=0 分支不进逐字节保形。
- ECS 描边壳：SceneVertex 输入布局与 glTF 路径不同 → 新入口对 vsOutlineScene/psOutlineScene + 专用 pipeline（CullMode::Front 纪律同款），drawScene 里 outlineWidth>0 先画壳后画正常面（绘制顺序契约同 TOON-PLAN §2）。
- 这是 per-object 机制的直接地基：mode 分支进 psScene 后，per-object 查表覆盖即是下一步。

### 1. per-object shading mode（= 鸣潮「物理节制·手绘感」的落地形态）

- instance 属性表 buffer（u32/实例：shadingMode | lightGroup | 保留位），材质 pass 按 instance ID 查表覆盖全局 `g_options.x`；表空/旗标关 = 全局行为（保形）。
- 普通路径与 pulling 路径都要接（pulling 在材质反解处查，普通路径 per-draw 常量覆写）；开工时按两路径实读定实现顺序。
- 验收用例：同一场景「 Suzanne toon + 地面 pbr 」同帧混渲双后端截图。

### 2. per-object 光照组（= 独立角色打光）

- 灯与物体各带 group（0=场景 / 1=角色，u32 高位段在属性表复用）；光照计算按物体 group 取对应灯集合合成，两组灯互不污染。
- preset：JSON 灯组文件（角色组灯位/色/强度 + 场景组现状缺省）——CLI `--light-preset <file>`；格式开工时对照 `.scene` 现有灯描述段设计，避免双份格式。
- 验收用例：角色组灯从侧后方打光、场景组灯不变的同帧对照图。

### 3. TOD 曲线（= 曲线驱动角色/环境亮度）

- 时间 t∈[0,24) 驱动：太阳方向/色/强度、雾密度、天空参数——**复用 WEA 的 LightConstants/天空骨架，不新建 pass**；曲线资产 JSON（24 点折线插值，确定性可回归）。
- CLI `--tod <小时>` + `--tod-curve <file>`；不给 = 现状（保形）。
- 三处对照补读（M-ASG1 开工时）：UE `CurveFloat` 采样语义（只读）/ bevy solari 光照组织 / Carrot `modules/lighting.slang`。

### 4. 验收

- `example/asg-m1/`：混渲/灯组/TOD 三卡双后端 + 保形复验 + tag `asg-m1` 全量总闸。

---

## M-ASG2 · 三期（GTAO）

### 1. 法线/材质附属 RT

- visbuf 材质 pass 加写 MRT2（R16G16B16A16F：法线八面体 + rough/metal 打包）；普通（非 pulling）路径按同格式加 MRT2 或独立 normal pass——开工按城市场景实际走哪条路径实读后定（城市 cg2 走普通路径的概率高）。
- 旗标 `--gtao` 关时不写不读，输出像素级一致（bytes 验证条款）。

### 2. GTAO compute

- 半分辨率 horizon-based GTAO + 时域/空域轻降噪起步（对照 Carrot `lighting/ao-*.slang` 与 UE GTAO 口径，抄思路不抄代码）；compose 乘进 HDR 链（离屏 RT 基建已有，T0/M-WAT0 先例）。
- 探针法线已验证过「深度 3-tap 反投影」——GTAO 用真法线 RT，质量差异进验收对照图。
- 可选进阶（不进验收硬判据）：PCSS blocker 搜索（bevy 口径），视 M-ASG0 硬件 PCF 效果决定立项与否。

### 3. 验收

- `example/asg-m2/`：GTAO 开/关对照卡 + 探针法线对照 + tag `asg-m2` 全量总闸。

---

## 冻结面（全程有效）

- **不做 MRT GBuffer 全量转换**（用户 2026-11-22 拍板；T0 Q4「GBuffer 不落盘」冻结面维持原样）。
- 不做 SDF 脸影、顶点色线宽控制、后处理描边（沿用 TOON-PLAN 边界）。
- 不改 `.nmesh` / `city.scene.engine` / roadnet 资产格式；不改 SceneConstants 160B 布局；UE 源码只读不抄。
- 不动 S15 VSM 的阴影图格式地盘（`--shadow-hw` 只在现 R32F 图上做采样升级，改格式另立）。

## 回归与兼容纪律（全程）

1. 每个特性独立旗标、缺省关；缺省路径 bytes 保形是每期硬验收条款。
2. 分钟级命令（build/ctest/regression/渲染）一律后台 + bg-last.log 锚。
3. 热文件（model.slang / scene.cpp / main.cpp / cases.json / MILESTONES.md）与 feat/game（未并）冲突面小步提交管控；收口前 `git status --porcelain` 核对无越界改动（w1-m0/drive 写坏 cg2-m0 场景文件的坑持续防）。
4. Scene 每新增 GPU 对象当帧登记 shutdown 清单（Vulkan 139 教训，M-TOON 实锤复发过）。

## 现状核对（2026-11-22 开工实读勘误）

- ~~「`--shading toon` 对任意场景（含广州城）已生效」~~ **勘误（实读证伪）**：toon 分支（mode 6）只存在于 `shade()`，被 `psMain`/`psCluster`（glTF 路径）调用；广州城等 `.scene.engine` 走 `psScene`（ECS 路径），**硬编码 Cook-Torrance PBR、无 mode 分支、无描边 draw**（描边壳只在 `draw()` 一处）。`--shading` 值虽已写进该路径 b0（scene.cpp cb.options[0]），psScene 不读它。
- **用户拍板（2026-11-22）：城市 toon（psScene mode 分支 + ECS 路径描边壳）挪二期 M-ASG1**，与 per-object shading mode 一起做（psScene mode 分支正是 per-object 的地基）。
- PBR/toon 运行时切换（HUD combo / `--shading`）在 glTF 路径已有。

## 开工前拍板清单（2026-11-22 用户开工拍板，按建议执行）

| Q | 结论 |
|---|---|
| Q1 | ramp 资产格式 = **raw 二进制**（N×RGBA8，Load 整数采样，确定性；PNG 等美术工作流另立） |
| Q2 | `--shadow-hw` Vulkan 侧 R32F 比较采样预期不可用（Vulkan 深度比较仅限 depth 格式）→ **DX12 走 SampleCmp，Vulkan 旗标回落手工 3×3**（不改阴影图格式，S15 VSM 地盘不动） |
| Q3 | 描边色载体 = **outline 专用 16B volatile CB（outline 绑定集新增槽 1）**，不碰 SceneConstants/160B 红线 |

## 收官状态（2026-11-22）

- **M-ASG0 已收官（tag `asg-m0`）**：四件套全落地——`--toon-ramp`（raw N×RGBA8 LUT，t5 整数 Load 双后端逐位一致）/ `--toon-tint r,g,b[,s]`（暗部偏色，b1 96→112B 尾部追加）/ `--outline-color r,g,b`（outline 专用 16B volatile CB）/ `--shadow-hw`（DX12 硬件比较 PCF，Vulkan 旗标回落手工 3×3，Q2 预判实锤）。台账见 `MILESTONES.md` §ASG M-ASG0。
- **验收**：保形 `--only toon` 14/14 bytes；新卡 `--only asg-m0` 14/14 bytes ALL GREEN；selftest 16/16 ×2；kStage=S8.3 不 bump。
- **M-ASG1 已收官（tag `asg-m1`）**：psScene toon 分支（场景链 ramp t8）+ ECS 描边壳（vsOutlineScene/psOutlineScene，t5 逐实例世界矩阵）+ per-object 属性表（t9：mode|group，`--obj-attrs`）+ glTF 逐 prim 覆盖（b1 toonP2.w，`--prim-mode`）+ 灯组（stride 4 + 头 2 float4，物体按组取灯）+ TOD 曲线（`--tod`/`--tod-curve`，内建 8 键确定性曲线，纯 CPU 参数面改写）。验收：保形 toon/asg-m0 双 14/14 bytes + 新卡 asg-m1 14/14 bytes ALL GREEN + selftest 184/184。台账见 `MILESTONES.md` §ASG M-ASG1（踩坑 4 条：ObjAttrs 跨列表态、t5 槽位冲突、TOD 视觉稀释、runEcs ramp 尾参补遗）。
- **M-ASG2 已收官（tag `asg-m2`，2026-11-25）**：nanite deferred 链 GTAO 五件套——`psMatResolveGtao`（matResolve MRT2 变体：SV_Target1 八面体法线+mrFactor，RGBA16_FLOAT）+ t0Depth_ 瞬态拷贝深度 + 半分辨率 horizon AO `csGtao`（bevy ssao.wesl 逐式对齐）+ 3×3 双边降噪 `csGtaoDenoise` + compose RMW 乘 HDR `csGtaoCompose`。方案经五轮收敛终拍板「**nanite走defer ecs走forward 方针不变**」：不做全量 GBuffer（vis buffer = UE5 Nanite 同款路线，法线只做附属 RT）、forward 不吃 GTAO、不做兼容（旧基线重拍退役）。新旗标 `--scene-nanite <spec>`（viewer 显式多链 nanite pulling）/ `--gtao` / `--gtao-radius`（缺省 2.0 保形）。验收：保形 toon/asg-m0/asg-m1/ng1 全 bytes + 新卡 asg-m2 双后端 6/6 ALL GREEN + on/off MD5 必不同 + 像素差量化（52% 变暗、边缘最强）+ selftest 194/194。台账见 `MILESTONES.md` §ASG M-ASG2（踩坑：vis u64 asuint 截断、fp.view 全零 NaN→世界空间重写、thickness 航拍量纲、PSO 默认深度态 vs 无深度 fb、runEcs pullingMode 漏传）。
