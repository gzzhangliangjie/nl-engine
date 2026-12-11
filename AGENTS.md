# AGENTS.md — nl-engine 项目协作铁律

> 本文件是 **Agent 协作的权威指令**，每次在本仓库开工前必须通读。项目其余约定见 `docs/ROADMAP.md` 与 `.workbuddy/memory/MEMORY.md`。

---

## 决策前置铁律（最高优先级，2026-11-07 固化）

**每开始一轮新任务，必须同时读过下面三处参考代码 + 本项目开发历史，带着证据做决断；任何超出「已定计划内机械执行」的判定，不许自己拍板——先把三处证据 + 历史决策摆出来，再让用户定。**

用户已多次指出此前每轮任务没有遵守本条。违反即视为失职，用户可随时追责（「这轮你读三处代码了吗」）。

### 为什么单列这条（背景）

- 三处来源口径经常**不一致**：bevy 的 DAG 管 LOD 层级、BVH 管 GPU 遍历剔除（两者配合不是替代）；UE 是工业终态的满分答卷；Carrot 是从零起步的节奏参照。漏看任何一处都会得出偏颇结论。
- 本项目有大量**已固化约定**（`MEMORY.md` / `ROADMAP.md`「里程碑交代规范」/ 各 `S*-PLAN.md`）。擅做决定会破坏一致性、造成返工。
- **用户实测结论 > 网页/官方文档看到的任何信息**（见用户级记忆「沟通与判断原则」）。不看历史，就容易把已被否掉的方案重新拎回来。
- UE 代码**只读不抄**（EULA 与本项目 MIT 不兼容，一行都不许进 repo）；Carrot / bevy 是「抄思路不抄代码」。

---

## 自研边界与第三方库选型闸（2026-11-09 用户拍板，覆盖旧原则）

**核心诉求只有 nanite / lumen 手写**；关联系统（任务调度 / 物理 / 寻路 / 音频 / 脚本 hosting / 编辑器与工具链等）**优先 vendored 成熟库，不再以「有参考就从头写」为默认**。用户原话：「可以直接用 Taskflow，这些关联系统完全自己写的确意义不大，核心诉求是 nanite 和 lumen 手写」「复杂度一上来，很多自己写的就不够用了」「当然前提是那些成熟库，必须是开源并且无使用风险的」。

本条**作废旧原则**：`docs/NON-RENDER-ROADMAP.md` 头部「有参考的内容就考虑从头写，参照实现只作对照与节奏校准」，以及各计划里把 Jolt / Recast-Detour / miniaudio / Taskflow 称作「例外」的表述。从此**用成熟库是通例，自研是例外**；自研只在「核心算法（nanite / lumen 及其渲染主线）/ 无成熟方案 / 成熟方案确不适用」三种情况下成立，且须单独拍板。

### 选型硬闸（缺一不可，不得跳过）

1. **开源且无使用风险**：宽松许可证（MIT / ZLib / Apache-2.0 / MIT-0 / Public Domain 等），**LICENSE 原文随 vendored 入库**；禁 copyleft 传染（GPL/LGPL/MPL 须单独评审）、禁 EULA 限制的厂商 SDK、禁只读参考实现的代码（UE）、禁来源不明或已停维护且无替代的项目。
2. **许可文本与项目 MIT 兼容**：允许商用 / 修改 / 再分发；无已知专利 / 授权诉讼风险。**MIT 无显式专利授权条款这一事实必须如实写明，不许对外宣称「绝对零风险」**。
3. **零构建期新依赖**：header-only 或纯源码，不联网拉取、不要求装厂商 SDK、不引入新运行时 DLL；本机 MSVC 14.38 / C++17 能编译（沿用「构建链不依赖任何厂商图形 SDK」铁律）。
4. **溯源留档**：`thirdparty/<lib>/VENDOR.md` 写明版本 / tag 或 commit / 上游地址 / 许可证 / C++ 标准 / 入库子集与排除项 / 风险核查结论；升级时同步更新。
5. **边界不变**：UE 源码仍只读不抄，Carrot / bevy 仍抄思路不抄代码；第三方库只解决关联系统，**不得替代 nanite / lumen 手写主线**。业务代码不直接暴露第三方类型，经 `nl/` 薄封装隔离，保证可替换。

### 已按本闸落地（统一归档，不再称「例外」）

| 库 | 版本 | 许可证 | 用途 |
|---|---|---|---|
| Taskflow | 3.11.0 | MIT | M-J5a 显式依赖 DAG（v4 要 C++20，故取 v3 末版） |
| Jolt Physics | 5.3.1 | MIT | 物理 |
| Recast/Detour | 上游 1.6.0 | ZLib | 寻路（**已收官 2026-11-11**：M-N0~M-N6 整轨 merge `5356c80`，tag `nav-m0`~`nav-n6` / `nav-done`，`feat/pathfinding` + `milestone/nav-done` 分支保留） |
| miniaudio | 0.11.26 | Public Domain / Unlicense | 3D 音频 |
| NVRHI / Slang / meshoptimizer / METIS / imgui / glfw / tinygltf 等 | — | 各自 LICENSE | 既有 vendored，沿用 |

---

## 每轮任务必做的 5 步前置（checklist，缺一不可）

> **第 0 步 · 对话开场归属声明（2026-11-09 用户拍板，见并行轨道纪律第 7 条）**：每个对话开场先声明本次归属的**里程碑编号**；用户没给就提示补充，补上后 `python tools/wt_pool.py claim --track <轨道> --milestone <编号>` 登记，然后才动手。**收尾必须对称释放（2026-11-09 用户拍板）**：本轮里程碑做完（或对话要结束时），`python tools/wt_pool.py release --track <轨道> --milestone <编号>` 释放占用——否则 `.wt_pool_busy.json` 里的锁一直挂着，其他对话全被挡。正常收尾不带 `--force`（`--strict` 可校验文档闸）；异常中断后接手清理才用 `--force`。

1. **Carrot 代码** — `E:\UE_STUDY_2026\Carrot\engine\engine\render\` + `engine\resources\shaders\`（.slang）。
2. **bevy 代码** — `E:\UE_STUDY_2026\bevy\crates\bevy_pbr\src\meshlet\` + `crates\bevy_solari\src\realtime\`。
3. **UE5 官方代码** — `E:\UnrealEngine\5.8.4\Engine\Source\Runtime\Renderer\Private\`（Nanite / Lumen 模块），只读对照表点名的文件，定向读不漫游。
4. **开发历史** — 至少读：
   - `docs/MILESTONES.md`（四栏台账：动作 / 提交版本 / 完成情况 / 踩坑）
   - `docs/carrot-history.md`
   - `docs/bevy-history.md`
   - `.workbuddy/memory/MEMORY.md`（长期约定）
   - `.workbuddy/memory/2026-*.md`（最近一份当日 / 前日日志）
   - 当前步骤的 `docs/s*/S*-PLAN.md` 与 `...-TOOLS-GUIDE.md`
5. **现成工具盘点（2026-12-11 用户拍板，起因：立靶轮重复造轮子连出三错）** — 动手写**任何**脚本 / 工具 /
   取证代码之前：`ls tools/`，读对应目录的 `README.md`（对齐取证 = `tools/align-ref/`），并在回复里写明
   「本轮复用了哪些现成脚本、真正缺的是什么」。真正缺的按该目录现有约定补进去并登记其 README；
   **禁**在 `.workbuddy/tmp` 或别处写临时脚本（对齐纪律第 12 条，会话级 hook R7 拦截）。
   拦替官方应答 / 模仿对方行为之前，先读对方**消费它的那段源码**定形状，不许猜。

> **当前步骤对应哪几份文件**：先查 `docs/ROADMAP.md`「步骤 → 本地代码对照总表」。查不到对应行时，按功能就近读三处源码的同类模块，并在回复里**明确写出读了哪几个文件、得出什么结论**，不许含糊带过。

> **（2026-11-08 追加，M5.1 失职教训）证据与当前里程碑模块一一对应**：新里程碑（M*.x）开工时，即使同一阶段内上一里程碑（M*.x-1）已经读过三处，也**必须按对照总表重读本里程碑点名的文件**——误差公式读过的 `cull_shared.wesl` 不能顶替遍历结构要读的 `cull_bvh.wesl`。复用旧证据前先自问：这份证据覆盖的是**本轮要落码的那个模块**吗？不是就重读。

### 开工闸：计划内不得留「待拍板」架构判定（2026-11-10 用户拍板固化，M9.0 教训）

- **开工前必查**：当前里程碑的 `S*-PLAN.md` / 任务书 / 拍板记录里，凡出现「待拍板 / 待定 / 待用户确认 / TBD」且涉及**架构、范围、技术选型、绑定布局、资源格式**，一律视为**未满足开工条件**；先按本节补齐三处实读 + 本项目历史约定，把 2~3 个可拍板方案（含代价矩阵）摆给用户，**拿到拍板并写回计划之后**才允许落码。
- **架构判定未定不许开里程碑落码**：不许把待定项写成一句「待拍板」就开始写相邻代码。第一行落盘代码（RT / UAV / `register` 槽位 / 格式 / BindingSet 布局）就等于把决策隐式拍死，后续消费端（S10/S12/S15）返工最贵；也不许在注释、CMake、README、commit message 里顺手把形态写死。
- **判定边界**：只有「已定计划内机械执行」可直接落码；与待定架构**无关**的纯搬移 / 测试 / 回归可以并行做，但必须在回复里显式声明「冻结面」有哪些、哪些一行没碰。
- **本轮反例**：M9.0 开工时 `docs/s9/S9-PLAN.md` Q4「GBuffer 落盘形态」仍标「待拍板」，助手却已启动落码，还自行把「新增独立 GBuffer 落盘」写进任务书第 3 条（Q1 用户只拍了「GBuffer 抽取 + 公共反解头」）。纠正动作 = 冻结落盘 → 定向实读 Carrot / bevy / UE 三处 + 历史约定 → `docs/s9/Q4-GBUFFER-OPTIONS.md` 摊方案 → 交用户拍板 → 结论写回 Q4 并删任务书挂账句。

---

## 「不许擅做决定」的判定边界

| 类别 | 处理方式 |
|---|---|
| **可以自己做的** | 在已定计划 / `S*-PLAN.md` 验收判据**内**、不改变架构 / 范围 / 约定的机械执行（照计划实现某函数、补测试、跑回归、按既有规范补图）。 |
| **必须摆证据 + 让用户定的** | ① 触碰架构、范围、技术选型、约定（后端、资产格式 `.nmesh`、退出码语义、展示台规范）；② 与历史决策 / 约定冲突或要扩展它；③ 三处来源口径不一致、需二选一或综合；④ 任何「看起来更优」但偏离既定路线的改动。 |

**做法**：回复里**先列「三处代码分别怎么说 + 历史约定怎么定」**，再给建议，**最后用提问或选项请用户拍板**，不要直接落地。

> 遇到用户架构层面的质疑，先自查是不是自相矛盾，认了一次改到位，**不要拿依赖清单 / 官方文档 / 理论可行性辩护，也不要留「也可以……」的尾巴**（见用户级记忆「沟通与判断原则」）。

---

## 对齐/复刻工作纪律（2026-11-29 用户拍板固化，违反率高的坑）

1. **严禁通过截图推测效果**。对齐目标（Babylon/glTF sample viewer/UE/Carrot 等）的口径判定必须来自**对方已验证过的 shader 源码和实现代码**（如 Babylon `pbrBlock*.js` / `pbrIBLFunctions.js`、glTF-Sample-Renderer `_ref_ibl_*.js/.frag`），截图只许做**落码后的验收证据**，不许当**根因分析依据**。2026-11-29 ToyCar Babylon 对齐轮实证：靠截图采点反推烧掉大量轮次且推出错误根因，读 Babylon shader 源码后 lod 公式 / sheen 架构 / 折射采样源三个真根因一次全中。
2. **接入新效果禁止发明新机制，走已有效果的参数扩展路线**。已有架构不能满足需求时，先看它是不是同一物理含义的不同**参数化**（mip 级数 / 排程 / 系数 / 采样源），是就把参数做成资产自描述（如 env HDR 头 `#?NL-IBL` 行）或尾部扩槽（`envP→ccP→sheenP→tonemapP→emissiveP→iblChainP` 先例），**不是**就加 `--xxx-mode` 式 CLI 分叉旗标。引擎只有一条管线，新对齐目标 = 新参数集，不加新代码路径。
   **对齐目标的名字（Babylon.js / Khronos viewer 等）只许出现在「参考实现出处」里，不许当引擎里的家族 / 链 / 分支 / 模式名**：
   2026-11-29 用户定性「legacy / 官方 glTF / 官方 Babylon 三套实现 = 模式扩展」，2026-12-04 质问「现在还有 Babylon 链么」，
   2026-12-11 再点名「Babylon 概念很久之前就说要弱化去掉，现在还有」。文档、注释、用例名一律写「`.env` 参数集 / glTF 官方
   参数集 / 参数集隔离」，不写「Babylon 家族 / Babylon 链」；文件名与数据出处（`babylon_studio.env`、「LUT 数据来自 Babylon.js」）保留。
3. **对齐流程四段式（2026-11-29 用户拍板固化，禁止挤牙膏式逐块抄）**。对齐一个渲染目标时，严格按以下顺序，不许跳段、不许在段间穿插渲染验证：
   - **段零：立靶——先把官方代码跑起来（2026-12-11 用户纠正后补入，先于一切）**。对齐的对象是「跑起来的官方实现」，不是官方仓库里的静态截图：把官方 viewer 在本地跑起来（本地部署或官方发布版直连），版本 / commit 钉死，加载**同一个资产、同一份 env、同一个 tonemap、同一视口**，取得活的官方基准；官方源码按同一 commit 取到本地。**官方代码没跑起来、源码没到手，不许进段一，更不许看图对拍**（案发见第 10 条；操作步骤见 `docs/ALIGNMENT-PLAYBOOK.md` 段零-A）。
   - **段一：全量 review 差异**。把对齐目标的全部相关源码**一次性读全**（shader 全部 block/函数库 + LUT/纹理生成代码 + loader/材质赋值 + 默认常量），与本引擎对应实现逐项对比，产出一张**完整差异清单表**（每行：差异项 / 对方原文口径 / 我方现状）。清单不全 = 段一没结束，不许落码。判断「清单是否全」的标准：对方主 shader 入口文件的每一个 include 和每一条 define 分支都已在表里出现过。
   - **段二：全量抄源代码**。按差异清单**一次落码全部差异项**，目标分支语义整体替换（不留新旧混搭）。此阶段**禁止任何渲染/截图验证**——抄代码不需要看效果。资产类（LUT/irradiance 等）按对方官方解码公式生成，公式以对方源码原文为准。
   - **段三：图作辅助验收**。段二全部落完 + slangc 编译入口通过后，才允许一次构建渲染，与**活靶（跑起来的官方代码的输出）**并排核对；官方仓库的静态 `screenshot.png` 只作旁证。图只回答「落码后像不像」，不回答「该怎么写」——出现差异一律回段一那张源码差异清单确认口径，不在图上找根因。
   - **段四：局部调整**。只针对段三暴露出的残余差异做小步修正；每修一项前先回对方源码确认该项口径（段一未覆盖的遗漏项补入清单），修完再渲染。
   - 违规模式（2026-11-29 ToyCar 轮实证，全部踩过）：发现一个症状→查一块源码→补一块→渲染→再冒下一个（挤牙膏）；抄代码中途反复插入渲染对拍当「阶段性安慰剂」；自造中间机制（自转 .hdr 烘 SH9）替代对方官方直传链（`.env` irradiance→polynomial）。
4. **验收标准清单固化（2026-11-29 用户拍板）**。用户明示的验收标准（如 ToyCar 轮：绒布明暗过渡 / 玻璃质感 / 车漆颜色）必须原文记入当前任务的差异清单表表头，**每次报「完成/请验收」前逐项核对打勾，任一项未满足禁止报完成**。只核对「本轮刚改的那一项」= 违规（2026-11-29 实证：修完 LUT 见绒布变红即报修复未核明暗过渡、车漆绿即报对齐未核玻璃，属检查范围缩小而非疏忽）。
5. **官方分量截图是段三验收的前置基建（2026-11-29 用户拍板固化）**。对齐轮开工前先把官方 debug 分量截图流水线跑通并落盘（ToyCar/Babylon 轮 = `docs/TOYCAR-SCREENSHOT-PIPELINE.md`：shot_all.py 一发子弹 + debugMode 权威枚举表 + 对拍配对表），我方探针直出口径必须与官方 DEBUGMODE_GAMMA 对齐（pow 1/2.2），禁止拿线性裸输出当「全黑」根因证据（2026-11-29 fdiff3 假象实证）。
6. **禁发明源码里没有的方向变换 / 变体扫描去凑终色（2026-11-29 升格红线）**。车漆高亮等视觉差异，只准照官方已验证源码的口径落码；**禁**自造反射方向翻转（yflip / 二次 z 取反 / 恒等）、**禁**一张图里直出八种方向变体扫描挑最优、**禁**拿终色 ratio 当优化目标做参数 sweep。**官方 `pbrBlockClearcoat.js` 只有 `REFLECTIONMAP_OPPOSITEZ`（z 取反），无 y 翻转**——照抄即正确；若逐行对照源码后仍查不出差异，如实报「查不出」，不许发明口径试探。案发与机理见 `docs/流程禁手台账.md`「发明方向变体凑效果族」。
7. **探针读数必须先证「编码 / 量化 / 覆盖 / 编译新鲜度」（2026-11-30 用户拍板升格，起因：M-IBL2 前窗泛绿 40 轮绕圈）**。
   任何探针（shader diag / readPixels / 中间缓冲直出）落地前，必须按顺序做四件小事，每件只花一次渲染：
   - **先证编码**：塞常数（如 `return float4(0.2,0.2,0.2,1)`），像素 **51 = 线性直出 / 124 = 经 sRGB**。
     本波把 sRGB 值当线性，直接得出"内饰亮 5×""t10 亮 4×"两个假结论；真因（`transmissionBg_` 存 gamma 值）
     恰恰是靠这一步锁死的。
   - **先证量化下限**：8-bit 输出里 < 1/255 恒显示 0。本波把 `fCc≈0.0017` 读成"clearcoat 完全没生效"。
   - **先证探针没被覆盖**：本 shader 的 `d1/d2/d3` 有内置赋值；用 `return` 早退，别赋 `d1` 后继续跑。
   - **编译三验**：`rc == 0` **且** `grep -c error == 0` **且** dxil mtime ≥ 源码 mtime。本波一次 `rc=127`
     让后续读数全来自旧 shader，产出一整串自相矛盾的数。
8. **对齐差异先证「每个像素采到的是什么」，再谈比值 / 系数（2026-11-30 用户拍板升格）**。
   区域三带比值与 `official ≈ a·ours + b` 的截距**只能用来找方向，不能用来归因**：本波据此连续推出
   "均匀加性 +0.021""tint 强度""相邻 texel""光照偏色""RTT 分辨率差"五个错误方向，而真因第一次暴露
   只用了三个数（副本 0.317 / 场景线性 0.080 / 官方 0.065）。**内容错了，任何系数都补不出来**；
   分桶看 Δ 走向（加性 vs 乘性 vs 内容差）必须先于线性拟合。
9. **同一材质/同一段代码的多个实例要分块对比（2026-11-30 用户拍板升格）**。
   本波"左右窗全对、只有前风挡错"这一条，一句话就把问题从"玻璃代码"挪到"透过的内容"——
   之前 40 轮盯着整块风挡比值全打偏。凡一个材质有多个可见实例（四窗、多个金属件），
   **先逐实例算比值**：只要有一个对上，问题就不在代码在输入。配套作业手册：`docs/ALIGNMENT-PLAYBOOK.md`。
10. **对齐的靶子是「跑起来的官方代码 + 官方源码」，不是静态截图；图只是辅助（2026-12-11 用户纠正，升格红线）**。
    对齐任何渲染目标，开工第一件事是把**官方代码在本地跑起来**（立靶：官方 viewer 本地部署或官方发布版直连，
    同资产 / 同 env / 同 tonemap / 同视口），工作方式是**代码对齐**——官方源码逐行对照出差异清单、按源码落码；
    官方仓库里的 `screenshot.png` 只作落码后的**辅助**验收证据。**禁**在官方代码没跑起来、源码没对照之前进入
    「看图对拍 / 分块量像素」；段三出现差异的第一动作是回官方源码确认该项口径，不是对图找根因。
    案发见 `docs/流程禁手台账.md`「跳过立靶直接对图族」（2026-11-29 首案 → 2026-12-11 再犯）。
11. **env + 镜头一致先于一切效果对比（用户铁律：2026-12-04 提出，2026-12-11 再犯升格红线）**。
    效果还原的任何一步，**先把 env 和镜头对齐，再谈效果**。「对齐」只认下面三条证据：
    ① **env**：我方用的环境图与**官方 App 实际加载的那一份文件逐字节相同**（记 sha256；来源 = 官方源码里的
    加载地址 + commit）；环境旋转 / tonemap / 曝光 / 背景模糊等参数照官方**活状态**抄。
    ② **镜头**：相机参数**从跑起来的官方 App 里读出实参**（目标点 / 距离 / yaw / pitch / fov / 画布尺寸），
    我方用同一组参数；不靠「复刻了官方的 fit 算法」自称一致。
    ③ **验证**：官方活基准图与我方图做几何掩膜 bbox，偏差 ≤ 1px。
    **禁**把「卡上带了 `--env` / `--cam-official`」当成对齐；**禁**在①②③的证据拿到之前产出、展示或比较
    任何「效果」图——那种图只允许用来证明路径在环，不许写成还原进度，更不许写「构图一致」之类的结论。
    **机械闸**：带 `--shading pbr` 的 Khronos 对拍卡必须带 `alignment` 记录并通过
    `modules/test-framework/check-alignment.py`，否则回归预检拒跑（逃生口 `NL_ALIGN_ALLOW=1`，仅限刻意的主线操作）。
12. **取证 / 对拍脚本只进 `tools/`，禁临时脚本（2026-12-11 用户拍板）**：抓图、dump、取数、立靶取证一律**先用现成工具**
    （对齐取证 = `tools/align-ref/`，开工先读其 `README.md`）；确实缺的，按该目录现有约定补进去并登记进该目录 README，
    **禁止在 `.workbuddy/tmp` 或任何临时目录写一次性脚本**。案发：2026-12-11 立靶轮在 tmp 写了 5 个临时脚本，而库里
    早有同约定的工具；临时脚本每次重搭、坑重踩（拦截应答的形状没读消费端源码就猜、没捕获页面异常 / 对话框导致
    挂死、根路径算错），连续三次报错才被用户点停。拦截 / 替官方应答任何请求前，**先读消费它的那段官方源码定形状**。
    机械闸：会话级 hook R7 拦截（Write/Edit 或命令重定向往 `.workbuddy/tmp` 落脚本文件即 exit 2；逃生口 `NL_HOOK_ALLOW=1` 留痕）。
    步骤与记录格式见 `docs/ALIGNMENT-PLAYBOOK.md` 段零-C；案发见 `docs/流程禁手台账.md`「env+镜头未对齐就出图族」。


---

## 自我纠偏

- 若发现某一轮已经没遵守（漏读来源 / 擅做决定）：**立刻在回复里承认、补读三处、重做决断**，并同步更新 `MEMORY.md` 与本文件对应条目。
- 纠正结论后，**同步清理所有相关文档里的旧表述**，避免下次又捡回来。
- 本文件就是给用户的「可追责入口」：用户可随时要求复述本轮读了哪些来源。

---

## 里程碑交付纪律（每个里程碑收口必做，2026-11-07 固化）

**每个里程碑（M0.x 各阶段、S* 各子阶段）验收通过、准备放行之前，必须完成下列「交代」，缺一不可；tag 在验收通过之后才打，严禁「先 tag 再补证明」。**

> ⚠️ **本节是全部纪律里违反率最高的一节**（2026-11-09 用户再次暴怒点名：M6.0 收口漏 example 卡、漏台账、漏修改文件清单，「我不知道提醒多少次了 还是不听话」）。下面第 9 条的四项自查清单是硬闸：**清单没逐项打勾，不许宣布收口、不许打 tag**。每漏一项都视为失职，用户可追责。

1. **先验收再放行**：每阶段节奏是 `目标 → 亲眼可见用例 → 验收判据 → 放行`。用例必须是能亲眼看到 / 截图 / 演示的东西，不能是「我觉得写完了」。
   1b. **收口硬闸（2026-11-09 固化，机械强制）**：里程碑收口前必须跑 `python tools/wt_pool.py close --track <轨道> --milestone <编号> --tag <tag> [--version <example版本>]`——机械校验（tag annotated 且在 MILESTONES 台账、example 交付物齐 + `server.py --check`、`git show --stat` 原文机器生成）**任一失败 exit 1 = 不许宣布收口、不许打 tag 流程视为未完成**；通过后生成的报告（主树根 `.wt_pool_close/`）补齐「待填」格后**原样作为收口回复第一屏**；最后 `release --done`（校验报告无未填格才放行）。中途结束对话（里程碑没做完）仍用不带 `--done` 的 `release`。**例外（2026-11-10 M9.0 实读澄清）**：该闸只对**并行轨道**生效 —— `TRACKS` 未注册主线轨道、`release --done` 强制要求 active claim，`.wt_pool_close/` 全部报告来自 feat/* 轨道；S7 / S8 主线收口从未跑过。**主线（master）收口按既有口径执行**：annotated tag + `MILESTONES.md` 四栏台账 + 全量总闸 + `server.py --check`，不新增 track、不 claim，也不要为凑闸去改注册表。
2. **必须有「交代」**（渲染版本 / 工具版本各一套）：
   - **渲染版本** = `example/` 截图基线（基线 PNG + `run.bat` 进 `example/<版本>/`，登记唯一数据源 `modules/test-framework/cases.json`）。
   - **工具版本** = 展示台网页 `kind:"tool"` 用例（点运行实跑、输出展开；usage / 正向 / 负向三条起步，`expectExit` 约定 0/1/2）+ `docs/s*/...-TOOLS-GUIDE.md` 式归档。工具不产 GPU 截图时，也要有从工具真实输出生成的证据图（cases.json `preview` 静态图，不许手绘示意）。
3. **每轮迭代必须更新 `example/`**：基线 PNG + `run.bat` 进 `example/<版本>/`；验收 / tag 前跑 `python modules/test-framework/showcase/server.py --check` 退出 0 才放行（以 `renderer/src/renderer.cpp` 的 `kStage` 判定阶段）。**覆盖边界（2026-11-10 M9.0 实读澄清）**：`--check` 只校验 `kStage` 对应的那一张版本卡；若本里程碑按拍板**不 bump `kStage`**（如 M9.0 保持 `S8.2`），新版本卡不在其覆盖范围内 —— 此时新卡齐备必须由 `example/<版本>/run.bat verify` + `regression.py --only <版本>` 双重机械校验，`--check` 只用来证明旧阶段没回归，不得当成新卡已验收的证据。
4. **回归按需跑，非必要不跑（2026-11-08 用户拍板，覆盖一切「顺手跑全量」的惯性）**：
   - **默认不跑回归**。改了什么就只跑受影响的几条关键用例：`python modules/test-framework/regression.py --only <版本>[/用例]`（可叠加 `--backend` 单后端）挑 2~3 条即可。**`--backend` 大小写不敏感**（2026-11-14 拍板，M15.2 事故：`--backend VULKAN` 炸 usage 浪费一次执行）——工具内已归一小写，DX12/VULKAN/Vulkan 均合法，无需再手工转小写。
   - **全量总闸（双后端 × 全部历史用例）只在打 tag 收口放行时跑一次**（M0.9 起生效，用 `--jobs N` 默认 4 提速）。除此之外任何场景——包括「验证 regression 工具本身的改动」——**禁止起全量**，一律小子集验证。
   - 并行口径：用例间并行、同用例双后端串行（工具用例写共享路径，同用例并行会打架）。
4b. **ctest 单测命令统一带 `--repeat until-pass:3`（2026-11-10 实锤固化）**：便携 cmake 3.31.6 的 ctest 对 0.07s 级快进程**随机丢全部 stdout**（竞态特征：`Required regular expression not found` + `<end of output>` + 时长正常），挂时**产物文件已写出**（进程实际跑完，纯 ctest 捕获竞态，python subprocess 直拉同命令 100/100 全过实锤）。凡 ctest 报 missing anchor / 空输出失败，先带 `--repeat until-pass:3` 重跑再定性——竞态重试即绿，**真回归稳定挂重试后仍挂，不会被此闸掩盖**。判别两族用 python 直拉对照：直拉也挂 = 真秒退（0xC0000409 族），直拉全过 = ctest 竞态。
5. **每个小里程碑本地提交一波 + 打 tag**：`docs/MILESTONES.md` 四栏（动作 / 提交版本 / 完成情况 / 踩坑）写实追加，不许只写「done」。
   5b. **大版本里程碑收官必须留分支记录（2026-11-09 用户拍板）**：主工程每个大版本（S* 收官）打完 tag 后，必须**在同一 commit 上建 `milestone/<tag名>` 分支**（如 `milestone/s6-done`），与 tag 一并推远端（无 remote 时先建本地，配好远端后补推），推完用 `git ls-remote` 确认分支与 tag 都到了远端。并行轨道（feat/*）的 tag 不在此列。历史上 s0-done~s6-done 已于 2026-11-09 补建。
6. **固化文档**：本阶段新产生的约定、不变量、口径变更，必须写回 canonical 文档（`docs/s*/S*-PLAN.md`、`docs/ROADMAP.md`、`docs/MILESTONES.md`、或 `.workbuddy/memory/MEMORY.md`），不许只活在 commit message 或口头里。
7. **收口必须报「提交版本 + 修改文件清单 + 固化内容」（2026-11-08 拍板；2026-11-09 用户点名扩充 ③）**：每段工作做完，收口回复里必须给出——①**提交版本**：commit 短哈希 + tag 列表（一行一个里程碑，写实不许漏）；②**固化内容**：本轮写进了哪些 canonical 文档 / 台账 / 注册表、各补/改了什么；③**修改文件清单**：按类别列出本次提交改动的**每一个文件**及一句话说明（用 `git show --stat` 核对，不许只报「N 个文件 +N 行」的数量糊弄——M6.0 收口就栽在只报数量没列清单上）。三项缺一即为失职；发现遗漏当场补齐再报。
8. **交互纪律（2026-11-09 用户拍板固化，起因：动作系统 worktree 清理往返事故）**：①**确认类问题（有没有 / 是不是 / 在哪 / 什么时候）只回答状态，一个句号落地，禁止附带任何工具调用与执行**；②**删除 / 移除 / 恢复类操作（worktree、文件、分支、目录）必须先列影响面清单、等用户明确批准才动手——用户的疑问句一律不当作批准**；③用户说「打住 / 停 / 等」= 冻结一切操作；④命令被用户中断 = 停止，报告执行到哪一步，等指令，禁止自行进入「评估→修复→重建」连环动作；⑤修复自己造成的损坏属于例外（必须做），但修复前报告方案，修复后如实报告做了什么。
9. **收口前四项自查清单（2026-11-09 用户拍板固化，起因：M6.0 收口漏交代物被连续点名）**：宣布收口 / 打 tag **之前**，逐项过下列清单，**任何一项没完成就不许宣布收口，更不许等用户点名**——用户已经点名过多次，再漏就是明知故犯：
   - ① **渲染交代物**：`example/<版本>/` 基线 PNG（**肉眼核验过**，不是拍完就完）+ `run.bat`（含 verify 机器断言）+ `modules/test-framework/cases.json` 登记版本卡与用例卡 + `python modules/test-framework/showcase/server.py --check` 退出 0；
   - ② **工具交代物**：展示台 tool 卡（usage / 正向 / 负向）+ TOOLS-GUIDE 归档（纯研究轮次无工具产出时可免，但要在收口回复里写明「本轮无工具交代物」）；
   - ③ **`docs/MILESTONES.md` 四栏台账**：动作 / 提交版本 / 完成情况 / 踩坑，写实追加；
   - ④ **固化文档**：新约定 / 铁律写回 `SHADER-CONVENTIONS.md` / `S*-PLAN.md` / `UE-DIFFS.md` / `MEMORY.md` 等对应 canonical 文档。
   - 收口回复里**逐项报告四项状态**（如「① example/s6-hiz 卡 + server --check OK；② 无工具产出；③ 台账已追加；④ §2.7/§2.8 已固化」），让用户一眼可验，不许含糊。
   - **渲染轮次收口必须主动把验收证据图展示给用户**（卡片/预览直接打开，2026-11-09 用户拍板：不许只在文字里报文件路径等用户问「图呢」；M6.1 收口两次被点名教训）。纯文档 / 无新截图的轮次也要显式写「本轮无新证据图」。
   - **执行机制（2026-11-09 pbr-direct 收口第三次漏项后拍板）**：上述清单靠「写的时候记得」**已被证明无效**——规则明文在手边（本节 + 记忆注入）仍连漏三次（M-E1、两次点名、pbr-direct 又漏文件清单+证据图）。故收口回复**第一屏必须是四项自查 + 三要素的清单表格本身**：先跑 `git show --stat`、先 `present_files` 打开证据图，再逐格填表；清单在正文最前面，哪格空了一眼可见。**禁止**把清单藏在叙述后面、或先写验收结论再补交代——结构上让漏项无处可藏。

10. **开工闸（与收口闸对称，2026-11-10 用户拍板固化）**：里程碑「开工」同样有硬闸——**计划内不得留「待拍板」架构判定；架构判定未定不许开里程碑落码**。检查点：① 逐条读 `S*-PLAN.md` 的拍板记录与任务书，确认无「待拍板」架构项；② 有则先补决策前置功课（三处定向实读 + 历史约定 + 2~3 个方案的 RT/UAV 数量格式 / 写入 pass / 绑定布局 / 显存带宽精度 / 消费端扩展面 / 基线改动面），交用户拍板；③ 拍板结论写回 `S*-PLAN.md` 拍板记录，并**同步删掉任务书里对应的「待拍板」挂账句**；④ 之后才允许写第一行架构代码。与第 9 条一样，靠「写的时候记得」已被证明无效：**开工回复第一屏必须报告「本轮待拍板项 N 个 / 已拍板 N 个 / 冻结面清单」**。详见「决策前置铁律」节的「开工闸」条。
> 规范详版见 `docs/ROADMAP.md`「里程碑交代规范」节与 `.workbuddy/memory/MEMORY.md`「开发节奏」节。

---

## Agent 执行效率纪律（2026-11-14 用户拍板固化，起因：长任务前台阻塞等待烧积分）

**核心就三条，凡分钟级任务一律适用：**

1. **长任务一律后台化，禁止前台执行（2026-11-14 用户拍板硬闸）**：构建 / 回归 / ctest 这类**预期分钟级及以上**的命令**只准 `run_in_background`**，前台跑 = 违规，「看起来不会太久」不构成借口；跑完会主动通知回来。前台阻塞 600 秒 = 600 秒全程计费；后台跑 = 立刻结束这一轮回复，等待期不烧任何积分，通知到达后再起一轮收结果。
2. **绝不 sleep 空转轮询**：需要查进度时用非阻塞查询（`block=false`）或 30~60 秒短超时，查完这轮就结束，不挂机等。连续 sleep 等待是最纯的浪费。
3. **同批次任务必须串成一条后台链，禁止一条任务一个回合（2026-11-14 深夜拍板，起因：M-NL2-C 批次 15 个任务 8 分钟拆 15 个回合，烧掉 220+ 积分）**：同一批次的所有构建 / 回归 / 验证 / 探查任务写成**一条**后台命令（`A && B && C`，每个阶段各自写 `bg-last.log` 锚），全程只收**一次**结果。单看每条命令都合规、合起来烧掉整场会话 = 违规。
4. **后台任务完成通知到达 = 下一动作立即查结果并报数，且只准读锚报数**，不许插任何中间动作（2026-11-14 晚三次教训：通知到了不报，等用户问「卡死了吧」才看）。**报完数不得自动启动下一个任务**——下一个任务必须等用户对整批清单拍板后才启动；「字面合规地继续拆步」就是 220 积分事故的烧法。
5. **长任务运行期间主动播报进度**：我方每次工具调用之间带一句进度/状态，不留静默窗口——静默 = 用户看到的「卡死」。
6. **每条 Bash 命令无例外 `cd <目标树> && pwd && <命令>`，pwd 输出必须看**（含后台任务、git 相对路径操作、`./xxx.exe` 直跑）：cwd 每条命令重置，2026-11-14 晚漂移复踩 5+ 次，其中两次相对路径跑成**主仓 exe**还把结果误当 worktree 结论。相对路径跑脚本/exe 前先看 pwd；regression / dump 等**写文件类**工具脚本挂 `wt_gate.py check-cmd`，不按「只读」豁免。
7. **说了要记录/写档的，当轮必须伴随实际写入**，不接受「稍后再写」（2026-11-14：口头承诺写日志被第二次追问才落盘）。
8. **验证类操作禁止裸跑 viewer.exe**（2026-11-14 拍板「从根源上解决」）：出图 / 冒烟 / 负向一律走 `regression.py --only <版本>` 或 `example/<版本>/run.bat verify`——两者自带 60s watchdog + 超时强杀 + 强制报告，跑完必留单据。裸跑直拉 = 无闸无单据，跑挂没人收，是 M15.2 无头挂死事故（`--frames 8` 不带 `--screenshot` 跑到 frame 22695 烧 13 分钟 GPU）的直接根源。唯一例外：人盯窗口的交互查看。临时诊断确需直跑时必须 `timeout 60` 前缀（超时真杀不转后台）且跑完当场收结果。
9. **后台任务必须带预期完成时长；超预期无通知 = 异常信号**，主动查一次而不是无限等（挂死的后台任务永远不会来通知）。前台命令 120s 超时**自动转后台 ≠ 完成**，一律视为异常立即查+杀（同晚 M15.2 僵尸 13 分钟事故 = 秒级命令超时转后台后被弃养）。viewer 侧代码级兜底：显式 `--frames` 即按帧数退出、不再依赖 `--screenshot`（master `574dcaf`，四树已同步）。

9b. **后台命令尾部必须写结果锚文件（2026-11-14 用户拍板，补「通知到达即查」的机械缺口）**：任何 `run_in_background` 命令尾部统一追加 `; rc=$?; echo "$(date '+%F %T') <任务名> rc=$rc" >> .workbuddy/bg-last.log`——结果落盘不依赖对话记忆与通知回路，即使通知被淹没/回合被中断，任何后续命令或下次会话读锚文件即知上次后台任务结局（成功/失败/退出码）。锚文件是追加式台账，报告结果时引用最近一条；长链命令在**每个阶段**（构建完/冒烟完）各自写一条，不只在整链尾写。

9b-手册. **后台任务操作手册**：`docs/BACKGROUND-TASK-GUIDE.md`——把 §9 的后台用法、结果锚（9b）、闸 R3/R5（§闸门 10）、完成回调（通知到达即读锚报数）收敛到一处，含 2026-11-21 八条反面清单。执行后台任务前照此手册核对三件套（cd + 日志 + 锚）。

9c. **流程禁手台账（2026-11-14 用户拍板，移植 rea_potato 成熟范式）**：`docs/流程禁手台账.md` 是唯一案发登记处，定规「**同类流程坑第二次触发=当场升格红线，勿等第三次**」。五步升格流程（案发即登记 / 第二次当场升格禁令措辞「禁 X」/ 同族按机制归类 / 红线再犯交付摘要单列交代 / 条目不撤销只修订）见台账头部。闸拒绝自动落账（被拦住 ≠ 案发，进机械拦截区）；close 报表 ③b 行挂台账与拦截计数。落账两份：仓库侧 `.workbuddy/gate-blocks.log`（wt_gate/pre-commit）+ 会话级 `~/.workbuddy/hooks/gate-blocks.log`（wt_tree_gate/nl_ops_gate，含豁免）。**统计入口**：`python ~/.workbuddy/hooks/gate_report.py`——汇总两份台账，同族 ≥2 案自动标升格提示（台账升格流程第 2 步的触发器）。

---

## 代码开发与双后端纪律（2026-11-07 固化）

通用管线是 **NVRHI + Slang 单源**，DX12 与 Vulkan 是**对称双后端**，不是两个项目。任何渲染 / 管线 / shader / 资产改动，都必须按下面三条过：

1. **双后端必须同时通过**：DX12 和 Vulkan 必须**同时验证通过**，缺一不可——只在一个后端过了不算完成。验收核心 = 一份 `.slang` 双目标（SPIR-V + DXIL）两后端都能加载并出正确画面。
2. **双后端画面一致分档（禁止笼统写「一致」）**：两后端结果必须落到下列三档之一，验收时写明是哪一档、并附证据（截图 / `regression.py` 比对）：
   - `bytes`：MD5 逐字节相同（最优）。
   - `near`：像素差 ≤ 1/255 且差异像素 ≤ 2 个（可接受近似）。
   - `FAIL`：超出 `near` 阈值（不可接受，必须修）。
   不允许只写「两后端一致」而不给分档。
3. **与官方效果对齐**：关键算法 / 视觉结果必须和参考实现对比核验（UE5 官方 = 工业终态满分答卷、bevy = 同代实证、Carrot = 节奏参照）：
   - 几何 / 简化 / DAG 类，对照 UE `NaniteBuilder`、`SimplifyTriangles`、bevy `meshlet` 的产出口径（如 fallback 焊接 2.6% ≈ UE 默认 2%、朝向锚判定随折叠同步更新、按组重切保证父子簇不重叠）。
   - 任何偏离官方口径的地方，必须**解释原因并留痕**（写进 `S*-PLAN.md` / `MILESTONES.md` 踩坑栏），不许静默偏离。
   - **偏离集中台账**（2026-11-08 固化）：所有与 UE5 官方做法的不一致，除上述散落留痕外，必须随手追加到 **`docs/s5/UE-DIFFS.md`**（一条 = UE 做法 + 出处、我们现状、定性〔有意简化/未实现/计划内待办〕、升级路径/触发条件）；每个里程碑收口 / review 前过一遍该文档，确认升级路径仍成立。

> 双后端比对由 `python modules/test-framework/regression.py`（全量历史用例 × 双后端比对基线）执行，提交 / tag 前必须全绿。完整口径见 `.workbuddy/memory/MEMORY.md`「架构」「S2/S3 约定」与 `docs/ROADMAP.md`。

---

## 构建与崩溃调试纪律（2026-11-15 固化，起因：M14C3 混合 obj 布局事故，详 PLAN §11 / MILESTONES M14C3）

1. **改布局类头文件必须删全部 obj 全量重编（最高优先级；按生成器分档 2026-11-30 EFF3 勘误）**：凡是改了含 struct 成员 / enum / 数组尺寸的头文件（scene.hpp、renderer.hpp、gpu_timer.hpp 等），增量构建 = 新旧对象布局混链——旧布局 obj 按旧偏移写成员会踩进新布局的相邻成员，产生「崩点随每次构建漂移的假随机崩溃」（实测同一代码一会儿崩 `GpuTimer::end`、一会儿崩 `ensureProbeTargets`，有时干脆不崩）。`wt.bat clean` 只删 exe 不删 obj；obj 清理用 PowerShell `[IO.File]::Delete` 逐个删 `build/<BE>/CMakeFiles` 下全部 `.obj` 后重建。**症状识别**：基线代码 rc=0、新代码「确定性崩」且崩点每次构建不同 = 先怀疑混合布局，第一动作直接全量重编，不要先做代码二分。**分档勘误（EFF3.3 实证）**：本条根因 = NMake 树头依赖追踪失效；**Ninja 树（`NL_NINJA=1`）`/showIncludes` 依赖链正确，改 scene.hpp 免手删 obj 直接增量重建即安全（实测 10s rc=0 selftest 绿）**——NMake 树（旧 wt / 缺省路径）维持原规则，详 `docs/DEV-PITFALLS.md` §2。
2. **dump 单点崩栈 ≠ 踩踏者**：崩溃点的调用栈只是「读被踩对象」的一方，真正的写入方在更早时点、且可能已被覆写掩盖。定位踩踏者用组合拳：① 哨兵快照（写前/写后逐槽检查，定性单指针写 vs 块写 + 被踩值特征如 0x100000000）；② cdb 附着 + 符号断点动态设数据断点：`bp 模块!函数 ".echo HIT; ba w8 @rcx+偏移 \"k 30; g\"; g"`（无 gflags/PageHeap 机器上的可行路径；程序内 VEH/Dr 寄存器在无调试器时不可靠）；③ init 入口哨兵二分时间窗；④ 干净全量重建做终审判决。
3. **拍 PNG 基线前必须确认构建干净**：混合 obj 期间拍的截图/字节基线不可信，bytes 门基线一律用干净全量重建后的输出定版（M14C3 基线已因此重定版）。

---

## GPU 资源排查纪律（2026-12-05 固化，起因：M-EXT1 BarnLamp TDR 连跑几十轮才定位，详 `docs/DEV-PITFALLS.md` §9）

1. **TDR / device lost 第一动作 = 读全量 debug layer 日志（`grep -i error` 不设过滤）**：M-EXT1 案里 `CreateCommittedResource3: MipLevels must be 0 or <= 1 when Width is 1` 从**第一轮**就在日志里，被当成噪音淹没了几十轮 shader 实验。铁律：挂死类问题开工先拉全量错误行，报错点名什么就先修什么，修完干净了再做二分——**在脏 GPU 状态下做的任何实验结论全是假阴性**。
2. **TextureDesc 整体复制陷阱**：`td = ad;` 连 `mipLevels` 一并继承——兜底 1×1 纹理配大贴图的 mip 链长 = D3D12 非法 desc（debug layer 点名）。凡 desc 复制后只改 width/height 的，**mipLevels 必须显式重算**（`mipChainCount(w,h)` 或 1）。
3. **强诊断三炮有硬优先级，先于一切手工二分（按成本/信息量排序，GBV → VK → WARP）**：DX12 挂死/TDR 在读完全量日志后，**第一步就打三炮，按序打**——① **GBV**（`ID3D12Debug1::SetEnableGPUBasedValidation`，逐条校验 GPU descriptor 访问、报错点名资源与操作；GPU 侧证据，一炮定性「CPU 侧 vs GPU descriptor 层」）；② **VK 后端同场景对照**（一份 .slang 双后端零成本切换；VK 绿 = 毒在 DX12 特有层，VK 挂 = 引擎 bug，一炮切掉 API 半边）；③ **WARP**（`EnumWarpAdapter` 软渲染；WARP 过 = DXIL/驱动层无毒，一炮切掉编译层）。三炮各自一运行时（分钟级）就能把问题空间切到 1/8，**禁止在打完三炮之前开始任何 shader/C++ 手工二分实验**。本案这三炮全排在几十轮二分之后才打——任意一炮早打都砍大半轮次。
4. **实验数据可信三闸（不满足即作废重跑）**：① 构建独占——禁止多个后台 fullbuild 交叠写同一 build 树（本案 dxil 时间戳差 2 分钟=半成品产物，三组数据全废）；② build 尾部必 `grep "error C"`——构建静默失败跑旧 exe 出无效数据（v12 实证）；③ 产物时间戳晚于源文件。
5. **NVRHI bindless 纹理必须 Scene 成员持有**：command list 只对显式绑定资源持引用，heap-directly-indexed 资源**无人追踪**；descriptor table 也不持引用。init 函数局部 TextureHandle vector 析构后全靠延迟释放窗口侥幸（本案 frame 4 ≈2s=TDR 窗口挂、GBV 持引用救活即此机制铁证）。铁律：模型纹理建完转 `Scene::modelTexKeep_` 类成员 + shutdown 清单释放（先例：VK 退出 139）。

---

## git 危险操作闸门纪律（2026-11-10 固化，起因：checkout 误还原在途修复）

**还原 / 切换 / 清理类 git 操作一律先过闸门，禁止「顺手一把梭」。** 事故实录（E1b merge 收口轮）：`git checkout -- example/` 本意清音频噪声，把同路径下**未提交的 32 张重拍基线 + cases.json 五处用例修复**一并打回原形，最终闸打出 43 FAIL 假象。

1. **`git checkout -- <path>` / `git restore` 前置闸门**：必须先跑 `git status --porcelain=v1 -- <path>` 列出将被还原的文件，并逐项核对其中是否含**本会话刚产生的未提交工作**（基线重拍 / 用例修复 / 脚本产物）。只要含一项在途修复 → 禁止整路径 checkout，改走下面第 2 条。
2. **还原必须显式点名**：与「Windows 清理临时文件用显式文件名、通配符会误删基线」同一哲学——还原噪声文件只允许逐个写显式路径（`git checkout -- example/audio-s0/probe.log`），禁止整目录 / 通配；噪声多时先列清单再逐个执行。
3. **在途工作优先落盘**：会话中段要清理工作区时，正确顺序是先把在途修复 `git add` 到暂存或 `git stash push -- <修复文件>`，再清噪声；事后还原 stash 必须核对内容。
4. **`git switch` / `git checkout <branch>` 同闸**：切分支前 `git status` 确认无未提交工作，或已妥善 stash/提交；禁止带脏工作区盲切。
5. **危险操作后必须自证**：任何还原 / stash / 切分支动作执行后，立即重跑受影响面最小的验证（如单用例回归），确认预期内容仍在，才允许继续后续步骤。
6. **行尾 / eol 规则变更必须当场体检（2026-11-10 固化，起因：主树 25 个 s 系 bat 陈旧 LF 检出）**：Git 在 `.gitattributes` 的 eol 规则变更时**不会自动重检出**已有工作树文件——index 是 LF、工作树也是 LF，status 干净，只有读原始字节的工具能抓到；长寿命检出（主树）永远比 wt 先踩。铁律：① 凡改 `.gitattributes` 的 eol/文本规则，**当场**跑 `git ls-files --eol` 审计（`i/lf + w/lf + attr eol=crlf` 交集 = 陈旧名单）并立即重 smudge，不留到下次回归才爆；② bat 门禁 FAIL 报 LF-only 时直接 `python tools/check-bat-encoding.py --fix` 机械修复（修复后 `git add` 清幻影 M，`git diff --cached` 必须为空才算干净）；③ 修复动作是纯工作树操作，index/提交零变化，**禁止**用「改完提交行尾 churn」的方式处理。

---

## 并行轨道 worktree 纪律（2026-11-08 固化）

**多并行任务互不干扰靠固定的 `feat/*` worktree 实现，不动态建临时分支、不引入更复杂的调度机制。** 单用户开发、无多进程抢坑，固定分支 + 工作线粘性已满足"互不干扰"。

1. **什么进 worktree / 什么不进**：
   - **进**：A 类并行轨道（引擎化 / 非渲染，不碰 `kStage`、不进渲染回归）—— 如材质图、Job 系统、动作系统。
   - **不进**：VSM（S9 后插入）、TSR（S7 后拆分，见 `ROADMAP.md`）是主线 S 节奏的插入项，留在主 worktree 顺着 S 轨走，不拆出。
2. **实例注册表（四个登记轨道，占用说明见 `docs/PARALLEL-TRACKS.md` §7）**：

   | 轨道 | worktree 绝对路径 | 分支 | 计划归属 |
   |---|---|---|---|
   | Job / Task 并行 | `E:/UE_STUDY_2026/nl-engine-job-system`（junction 共享 `.workbuddy`/`slang dist`） | `feat/job-system`（保留） | **M-J5a 已合回 master**（merge `0accf6e`，2026-11-09）：vendored Taskflow 3.11.0 做显式依赖 DAG + A 档 4 路 slangc fan-in 并行 + 抽共用编译入口 `recompileGraph`；M-J0~J3 已收官 + 双向合并回 master + 可视化证据图补交；M-J4 仍等 P9 V4，M-J5b/c 为后续步。计划 `docs/p8/P8-JOB-PLAN.md`（REUSE 盘点与后续消费者已并成一份） |
   | 材质图 → Slang | ~~`E:/UE_STUDY_2026/nl-engine-material-graph`~~（worktree 已移除，2026-11-09） | `feat/material-graph`（保留） | **已收官**：B2~B4（tag `mg-b2b4`）+ T1 编辑器 M1~M3（tag `mg-t1`，merge commit `e5505bc`）全量合入 master；B5 接 PBR + T1-6 预览视口排 S7 后，届时按 §7.1b 重建 |
   | 动作系统 / 动画控制器 | ~~`E:/UE_STUDY_2026/nl-engine-action-system`~~（worktree 已移除，2026-11-09） | `feat/action-system`（保留） | **已收官**：M-A0~M-A5.4 全量 merge 回 master（merge commit `5a1912f`，tag `anim-ma1`~`anim-ma5c`）；nl/anim 纯逻辑层 + anim-tools 自测 + viewer skin 模式 + skindump/skin-demo 四资产演示页；验收纪要 `docs/MILESTONES.md` M-A 节 + `docs/action-system/ACTION-PLAN.md` + `ANIM-TOOLS-GUIDE.md`；GPU 调色板等更大规模蒙皮资产再立项 |
   | 开发者控制台 | ~~`E:/UE_STUDY_2026/nl-engine-console`~~（worktree 已拆，2026-11-09） | `feat/console`（保留） | **已收官**：M-C0~C3 全量 merge 回 master（merge commit `9e12cc6`，tag `console-mc3`）：core/console 纯逻辑内核（CVar 四类型 + ExecCode 四档）+ ImGui 前端（`` ` `` 呼出/Tab 补全/历史/可拖缩）+ installBuiltins（help/cvar.list/cvar.set）+ cam.*/hud.show 真参数回调 + panelShow 解耦；selftest 49/49、双后端构建+selftest 绿、展示台 console-mc3 卡五用例实跑；归档 `docs/p8/CONSOLE-TOOLS-GUIDE.md` + `docs/screenshots/CONSOLE-EVIDENCE.md`；计划 `docs/p8/P8-CONSOLE-PLAN.md` |
   | ECS-lite 场景 | `E:/UE_STUDY_2026/nl-engine-ecs` | `feat/ecs` | **E1a 收官 / 全量 merge 回 master**（2026-11-09，merge commit `2d4ad49`，tags `ecs-e0`~`ecs-e3`）：Carrot 式 OOP 组件内核（World/Entity 延迟增删 + Component 层级 + System 签名收编 + 场景 JSON roundtrip 字节一致）+ `nanite-scene` 工具 + 展示台 `p8-ecs` 卡 4 条 + `docs/p8/ECS-TOOLS-GUIDE.md`；wt 保留（E1b 渲染集成后挂等 S6 收官 tag `s6-done`，届时另编号触发渲染纪律）；计划 `docs/p8/P8-ECS-PLAN.md` |
   | 物理（Jolt vendored 集成） | `E:/UE_STUDY_2026/nl-engine-physics` | `feat/physics` | **M-P0 + M-P1 + M-P2 已收口**（tags `phys-p0` / `phys-p1` / `phys-p2`，2026-11-09 提前解锁排期闸）：worktree 已建（junction 共享 + skip-worktree），Jolt v5.3.1 + 最小世界 + 4 层碰撞矩阵与双向关联 + 6 箱体堆叠稳定/休眠岛三用例；M-P0/M-P1 TSV 双基线逐字节回归锁死；**M-P5 场景集成仍 gate 在 P8 E3 之后**；计划 `docs/p8/P8-PHYS-PLAN.md` |
   | 3D 空间音频（vendored miniaudio） | `E:/UE_STUDY_2026/nl-engine-audio` | `feat/audio` | **M-S0 已收口**（tag `audio-s0`，2026-11-09 用户指令「开工 M-S0 建 feat/audio」= 提前解禁 M-S0~S2）：worktree 已建（junction 共享 + skip-worktree）；vendored v0.11.26 + `nl/audio` 薄封装 + `audio-tools` 离线确定性 PCM dump（双后端 selftest 21/21）+ 展示台 `audio-s0` 卡 7 用例 + 波形/验收双证据图；归档 `docs/p8/AUDIO-TOOLS-GUIDE.md`；**M-S3 场景集成仍 gate 在 P8 E1/E1b 之后**；计划 `docs/p8/P8-AUDIO-PLAN.md` |
   | 驾驶能力轴：碰撞事件桥 + 载具物理 | `E:/UE_STUDY_2026/nl-engine-drive` | `feat/drive` | **M-D0 已收口**（tag `drive-m0`，2026-11-10）：Jolt `ContactListener` 三回调 → Jolt-free `ContactEvent` POD + `simulateContactProbe` 三体事件流 + phys-tools `contact-trace`/`contact-check`/selftest `contacts` 节；Q2 owner 缓存实证 6/6 removed 命中（cache_misses=0）；DX12/VULKAN TSV 逐字节一致、ctest 4/4、`example/drive-m0` 五段式 ALL GREEN；归档 `docs/p8/DRIVE-TOOLS-GUIDE.md`；**M-D1 已收官**（tag `drive-m1`，2026-11-10）：bevy 两帧保活双缓冲 `ContactEventStream` + PostPhysics 自足 `ContactEventSystem`（`TickGroup` 枚举序为唯一顺序源，owner→Entity 双 `exists()` 过滤）+ phys-tools `ecs-trace`/`ecs-check`，真实帧循环 240 帧 41 事件全消费 `dropped=0`、DX12/VULKAN TSV 逐字节一致、双后端 ctest 各 7/7、`example/drive-m1` 五段式 ALL GREEN；**M-D2 / M-D3 均已收官**（tag `drive-m2` / `drive-m3`，2026-11-10）：M-D2 = Jolt `VehicleConstraint` 无头集成（Q-D2-1 拍板 A fresh world、4 轮 raycast 接触边沿合成事件喂 M-D1 流）；M-D3 = `DebugScene` scenario 2 训练场 + viewer 注入管线 / `vehicle.*` cvar / 默认关独立 HUD（Q-D3-1~4 拍板，相机代码零改动、`kStage` 保持 `S8.2`）。**整轨 M-D0~D3 已全量 merge 回 master**（2026-11-10，merge commit `a2e3cff`，tags `drive-m0`~`drive-m3` 全成 master 祖先；冲突 1 处 = `MILESTONES.md` 两侧四栏并集保留，`example/cases.json` 由 `merge-cases.py` 语义并集 80→84 张卡）；合并后双后端构建 + selftest 16/16×2、归档 TSV 六组逐字节零回归、ctest 双后端各 12/12、`--only drive-m3` 12/12 bytes、`server.py --check` exit 0。**wt 已拆**（2026-11-10 按 camera 惯例：先摘 junction 再 `git worktree remove`，TRACKS 标 CLOSED；`feat/drive` 分支与四个 tag 留档）；camera b 段前置已解除。计划 `docs/p8/P8-DRIVE-PLAN.md` |
   | 性能与内存观测（vendored Tracy，2026-11-11 开轨） | `E:/UE_STUDY_2026/nl-engine-profiling`（junction 共享 `.workbuddy`/`slang dist` + skip-worktree） | `feat/profiling` | **M-TR0 开工**（2026-11-11 用户「确认开工」，Q1~Q6 六项拍板结论在 `docs/p8/P8-TRACY-PLAN.md` §7）：Tracy **v0.15.0**（BSD-3-Clause）性能 + 内存检查；M-TR0 = vendored `public/` 子集 + `NL_TRACY` 默认 OFF + CPU zone/FrameMark(present 处)/线程命名 + HUD K1/K5；M-TR1 = 引擎侧全局 new/delete 内存钩（**Tracy 0.15 上游无此钩，走 `TracyAllocS`/`TracyFreeS` 自实现**）+ 泄漏残留清单 + K2 进程内存；M-TR2 = RenderDoc 进程内抓帧；M-TR3 = 工具卡 + 归档。不 bump `kStage`、不加渲染版本卡、GPU 显存 K3 不做；计划 `docs/p8/P8-TRACY-PLAN.md`，tag `tracy-m0`~`tracy-m3` |

   上述 worktree 均 `junction` 共享主 worktree 的 `.workbuddy` 与 `thirdparty/slang/dist`；`.workbuddy` 已 `skip-worktree`（git status 干净，不会误把纪律源 commit 进 feature 分支）。
   **Junction 建/删操作铁律（2026-11-09 用户点名低级错误后固化——建与删的坑都踩过两遍）**：Git Bash 里一切 `cmd //c + Windows 路径` 的尝试都会被 MSYS 路径转换破坏（建：`mklink /J` 坏；删：`rmdir` 坏或进交互模式挂起），**禁止发起**，一律 PowerShell 工具原生 API 一次到位——**建**：`New-Item -ItemType Junction -Path <link> -Target <目标>`；**删**（只摘链接、绝不穿透目标）：`[IO.Directory]::Delete($path, $false)`。删完必验证目标目录内容完好再继续拆 wt（`git worktree remove --force` 前必须先摘全部 junction，否则 force 会穿透删共享内容）。
   **待建 worktree（已立项，执行排 P8 场景整合 E1 之后）**：~~寻路 `feat/pathfinding`~~（**2026-11-11 整轨 M-N0~M-N6 收官**：merge `5356c80` + `d3d6127`，tag `nav-m0`~`nav-n6` / `nav-done`，worktree 已拆 / TRACKS CLOSED / 分支 + `milestone/nav-done` 保留；重开按 §7.1b）；**3D 音频 `feat/audio` 已按下方「例外 4」提前建树开工，不再属于待建**。**例外（2026-11-09 拍板）**：ECS 场景轨道（`feat/ecs`，`docs/p8/P8-ECS-PLAN.md`）作为 E1 的 E1a 拆分段**提前开工**，不受此排期闸限制。**例外 2（2026-11-09 拍板）**：脚本轨道（`feat/script`，`docs/p8/P8-SCRIPT-PLAN.md`）E4 脚本段**解禁提前**（鸣潮方向 C#/.NET hosting，目标扩展+热更），M-SC0 无依赖即刻开工。**→ 已收官（2026-11-09）**：M-SC0~SC3 全链 merge 回 master（merge commit `1b49b5f`，tags `m-sc0`~`m-sc3`；M-SC3 = 脚本热更 bootstrap 中转 + collectible ALC）；worktree 已拆（junction 链接先摘后拆，见上方铁律），`feat/script` 分支保留；归档 `docs/p8/SCRIPT-TOOLS-GUIDE.md`。**例外 3（2026-11-09 用户指令「建 feat/physics 开发物理模块内容」）**：物理轨道（上表行）提前开工 M-P0~M-P3（这几步只吃 Jolt 世界 + 体封装，不依赖场景整合；计划 §排期约束括号内亦允许与 E1 并行）；**E3（序列化 + Inspector）依赖的 M-P5 不解锁**，仍按原排期闸执行。**例外 4（2026-11-09 用户指令「开工 M-S0 建 feat/audio」）**：音频轨道（上表行）提前建树开工 **M-S0~S2**（纯逻辑 / 无设备离线渲染，不依赖场景整合，照物理 §7.1e 先例）；**M-S3 场景集成仍 gate 在 P8 E1/E1b 之后**，不随本轮解锁；M-S0 已收口（tag `audio-s0`），详见 `docs/p8/AUDIO-TOOLS-GUIDE.md` 与 `docs/MILESTONES.md` P8 M-S0 节。**选型二次确认（2026-11-09）**：用户拍板物理用现成库、不自研（成本取舍），候选评审后**继续走 Jolt 5.3.1**；例外理由不再是 UE 口径（UE5 自研 Chaos，见 `UE-DIFFS.md` D10），UE 口径不参与选型。
3. **固化文档闸**：track 分支 **merge 回 master 前**，必须在本轨道 `S*-PLAN` / `MILESTONES.md` 写验收纪要（目标达成 / 判据 / 证据 / 踩坑），否则不 merge。坑点只活在工作记忆 = 下个会话必重踩。
4. **假绿防护 · 占坑 ≠ 文件指向**：
   - 在 track worktree 干活时，所有编辑绝对路径、shell 每条命令的 cwd **显式在对应 wt 路径内**，不依赖默认落点；
   - **cd 必须落在 command 文本里（2026-11-10 M-GL5 事故加固）**：`cd <树路径> &&` 必须写在**每条** shell 命令的开头——写在命令描述/参数说明/任务清单里不算数，只有 command 文本本身带 cd 才有效；会话中途 cwd 会被重置回默认树，长命令链的每一节都要自带 cd。危险等级分层：`regression.py` 等接了树闸的工具落错树会被拒（exit 2），但 `build-m0.2.bat`、ctest 等未接闸的命令落错树 = **直接在错树里构建/重链**（M-GL5 两次误构建主树即此因）；拿不准就 `cd <树> && pwd` 双保险，构建/回归前必跑；
   - **构建/ctest/回归统一入口 `scripts\wt.bat`（2026-11-13 用户拍板 C 方案，因当天再次发生「相对路径裸调 build bat → 编了主仓」）**：`wt.bat <track> build [DX12|VULKAN]` / `wt.bat <track> ctest <DX12|VULKAN> [extra]` / `wt.bat <track> regression [args]`——track 名显式声明目标树（经 `tools/wt_gate.py locate` 查 `.wt_pool_busy.json`），**cwd 从此无关**；同时 `build-m0.2.bat` 已内接 wt_gate：脚本所在树不是注册活跃 worktree → exit 3 拒跑，主仓构建必须显式 `set NL_BUILD_MAINREPO=1`。跨树裸调 `build-m0.2.bat` / `ctest` / `regression.py` 的旧写法作废（wt 内调自己树的副本仍合法——脚本树=目标树）；worktree 分支要 merge master 后其 build bat 才带闸，merge 前靠 wt.bat 入口兜底。
   - **cwd 漂移双闸 B+C（2026-11-13 用户拍板，因当天 cwd 漂移连出三事故：主树构建产物误删 ×2、cases.json 卡误写主树、MILESTONES 误提交 master `a83b8c0`）**：①**B = 危险操作内闸**——`python tools/wt_gate.py check-cmd [--expect-track <track>]` 作为**一切 cwd 敏感的删/写/追加类脚本入口第一行**（删产物、写 cases.json、追加版本卡等）：cwd 所在树不是注册活跃 wt → exit 3 拒绝，track 不匹配同样拒绝；主仓操作必须显式 `NL_CMD_MAINREPO=1`（与 `NL_BUILD_MAINREPO=1` 同款对称）。删构建产物**禁止裸 `rm` 相对路径**，一律 `wt.bat <track> clean [DX12|VULKAN|all]`（删目标树 `build/<backend>/viewer.exe + nanite-tools.exe`，mtime 陷阱口径，cwd 无关）。②**C = master 提交闸**——`.git/hooks/pre-commit`（正本入库 `tools/hooks/pre-commit`，改后须 `cp` 回 `.git/hooks/`；hooks 目录全 wt 共享）：分支为 master/main 且 `.wt_pool_busy.json` 有 active claim → 拒绝提交并打印指引，刻意主线提交显式 `NL_COMMIT_MAINREPO=1`；feat/* 等 wt 分支直通不受影响。
   - merge 回 master 前**双向自查**：`git -C <wt> status` 看得到本批改动、主 worktree `git status` **没有**本批改动（出现即落错树，立即迁移）；
   - 验证可信度自查：改了什么就在产物里找什么——文本 / 数值类改动后若无任何差异是红旗不是绿灯。
5. **工作线粘性**：同一轨道回同一 worktree，一条工作线**只 merge 一次**（验收 FAIL→补丁→复验全部在占坑内闭环，不中途 merge 又裸干）。任务收尾才 merge 回 master，下个任务回同一坑。
6. **收尾即同步关联文档（2026-11-08 用户拍板固化）**：worktree 内每完成一个里程碑 / 阶段，除在 track 分支写本轨道验收纪要外，**必须同步更新 master 侧关联文档**——`AGENTS.md` 实例注册表状态、`docs/PARALLEL-TRACKS.md` §7 注册表、相关候选 / 计划文档（如 `NON-RENDER-ROADMAP.md`）——不许让 master 侧文档停在过时值。注册表 / 跨轨道文档的更新在**主 worktree 提交**（避免与 feature 分支双份冲突；教训：动作系统 M-A5.1 已落地，master 侧注册表仍写「候选」，下个会话即误判进度）。
7. **对话归属登记 = wt_pool 占坑闸（2026-11-09 用户拍板，事故防复发）**：**任务号 = 里程碑编号**（如 M-C1、S4.2，里程碑编号天然关联轨道，不另设任务编号体系）。①**每个对话开场必须声明里程碑编号**；用户没给就先提示补充，补上后立即登记归属：`python tools/wt_pool.py claim --track <轨道> --milestone <编号> --note "本对话用途"`。②**动任何 worktree（编辑 / merge / 删除 / 清理）前先过闸**：`python tools/wt_pool.py check --track <轨道> --milestone <编号>`；CLOSED 轨道一律不碰（要重开按 §7.1b 重建）；被其他里程碑占用一律停手。③锁文件 `.wt_pool_busy.json` 在主树根，全部 worktree 共享一把锁（已 .gitignore）。④工具自测 `python tools/wt_pool.py selftest`（21 项），全表 `python tools/wt_pool.py status`。本条是对话轨道边界的机械可查实现——「这个对话只处理自己轨道的东西」不再只靠自觉。
8. **树边界闸（2026-11-10 用户拍板，防占坑会话越界污染）**：占坑会话伸手改主树 / 别的 wt（跑错树的 regression、重拍错树的 example 基线）是错乱主因，两道机械闸：①**cwd 自查**：claim 后第一步、以及任何切换目录之后跑 `python tools/wt_pool.py scope [--milestone <编号>]`——在自己 wt 内 = exit 0；在主树且锁里有活跃 claim = exit 2 警告（主线会话核实后可忽略）；在别的 track 的 wt 内 = exit 1 拒绝。②**脚本树闸**：共享入口工具（`modules/test-framework/regression.py`、`modules/test-framework/showcase/server.py`、`tools/reshot-hud-s71.py`，后续同类入口照接）开头已接 `tools/tree_gate.py`——**脚本所在树 ≠ cwd 所在树 → exit 2 拒绝**，跑工具一律用自己的树的副本；刻意例外（CI 沙箱 cwd 无关等）设 `NL_TREE_GATE_ALLOW=1` 放行（输出 WARN）。③`wt_pool.py` 本身不受树闸限制（它就是跨树占坑工具，锁在共享 .git）。
9. **会话级 PreToolUse 硬闸 = dev-expert hooks 框架（2026-11-14 用户拍板固化；+57 事故：cases.json 追加命令无 cd 前缀、cwd 重置回主树误落 +57 行，仓库级三闸拦不到裸 python 命令）**：会话级工具调用拦截用 **dev-expert 技能自带 hooks 框架**——`C:\Users\zlj10\.workbuddy\skills\dev-expert\hooks.json`（模板，`{{PYTHON_BIN}}`/`{{HOOKS_DIR}}` 占位符）+ `hooks\` 脚本目录。机制：PreToolUse/PostToolUse matcher 正则匹配工具名（Bash 族 = `Bash|execute_command|run_command|run_in_terminal|terminal`，写族 = `Write|Edit|write_to_file|replace_in_file`），命中即调脚本，stdin 收事件 JSON（`tool_input.command` / `tool_input.file_path`，多字段容错），**`exit 2` = 阻断**，打印文本回给 Agent 自纠。已挂 `hooks/wt_tree_gate.py`：命令/写路径含 `cases.json` 且无 nl-engine 树锚点（nl-engine 绝对路径或 `cd <nl-engine树>` 开头）→ exit 2 阻断并打印改法；逃生口 `NL_HOOK_ALLOW=1`。**维护铁律（2026-11-14 实测）**：①WorkBuddy 运行时真正加载的入口是 **`~/.workbuddy/settings.json` 的 `hooks` 字段**（或项目级 `.codebuddy/settings.json`），dev-expert 的 `hooks.json`/`hooks.installed.json` 是 CodeBuddy CN 侧入口——两处都要维护（脚本正本 `~/.workbuddy/hooks/`，dev-expert 侧用 `install_hooks.py` 同步；改完不用重启，下一次工具调用即生效）；②skill 内嵌 hook 默认不生效需手动信任，正本放中性目录 `~/.workbuddy/hooks/`；③Windows 管道下 Python 输出默认 GBK，hook 脚本必须 `sys.stdout.reconfigure(encoding='utf-8')` 否则拦截信息乱码；④新增硬闸流程：`~/.workbuddy/hooks/` 加脚本 → settings.json 登记 matcher → 用样例命令实测（阻断 exit 2 + 放行 0 + 中文信息无乱码）→ dev-expert 侧同步。已挂 `wt_tree_gate.py` 并实测生效（探针被拦 + cd 锚点/绝对路径/逃生口三路放行）。

10. **A 档纪律闸 = nl_ops_gate.py（2026-11-14 用户拍板「A档全做」，口头规范升级硬闸省钱）**：同一 hooks 框架（`~/.workbuddy/hooks/nl_ops_gate.py`，settings.json Bash matcher），五条：
  ①**R1 回归禁全量**：命令含 regression.py 无 `--only` → 拦（AGENTS §4.4；逃生口 `NL_REG_FULL=1`）；
  ②**R2 ctest 必带 repeat**：裸 ctest 无 `until-pass:3` → 拦；`wt.bat <track> ctest` 入口放行（内部已注入）；逃生口 `NL_CTEST_ALLOW=1`；
  ③**R3 后台必写锚**：`run_in_background=true` 且命令无 `bg-last.log` → 拦（§9b；逃生口 `NL_HOOK_ALLOW=1`）；
  ④**R4 递归 rm 须锚点**：`rm -r/-rf` 无树锚 → 拦并引导走 `wt.bat clean`；非递归 `rm -f`（index.lock 例行）放行。
  ⑤**R5 长命令禁前台（2026-11-14 晚拍板，2026-11-27 扩渲染类）**：构建/ctest/regression 类（`wt.bat <track> build|ctest|regression|clean`、`cmake --build`、`modules/test-framework/regression.py`、裸 ctest）**+ 渲染/出图/打包/起服务类（2026-11-27 扩，起因 ptr-m0 验收卡前台跑双后端路径追踪烧 400+ 积分：`example/*/run.bat`、`reshoot_cases.py`、裸 `viewer.exe`/`nanite-tools.exe`、`build-m0.2.bat`/`scripts/build.bat`、`package.py`、`server.py` 起服务——`--check` 秒级校验豁免）**在 `run_in_background=false` 下执行 → 拦并提示改后台 + 写锚；`git commit` 命令整体豁免（message 字样误伤）；`timeout N` 前缀 WARN 放行；逃生口 `NL_FG_ALLOW=1`。
  ⑥**R6 前台看门狗强杀（2026-11-27 用户拍板「前台指令跑太久直接中断 + 两者结合限制」，上限 5 分钟）**：R5 放行的前台命令由闸写状态文件（`~/.workbuddy/hooks/fg-wd/<tag>.json`，指纹=按 `&&`/`;`/`||` 拆段剔 cd/pwd/环境变量前缀的工作段，**零进程派生**），全局**单例**收割进程 `fg_watchdog.py`（psutil 7.2.2 枚举主通道、空闲 180s 自杀、全链路 CREATE_NO_WINDOW）对**过截止（挂载后 300s，`NL_FG_KILL_SECS=N` 可调）仍存活**的本轮派生进程 `taskkill /T /F` 连树强杀，落账 `rule=R6-KILL`。兜底 120s 工具超时自动转后台后的弃养僵尸（M15.2 13 分钟 GPU 事故族）。分层防御：R5 提交拦截 → timeout 前缀自杀 → R6 看门狗强杀。豁免：后台命令不挂；全段纯只读快命令不挂；`NL_FG_NO_WATCH=1` 跳过。实现教训（勿重踩）：**活判禁 `os.kill(pid,0)`**（detached 进程抛 WinError 87 → 守护误判死重复拉起，potato M0-B8-09 同坑，用 psutil.pid_exists/OpenProcess）；**指纹必须按段提取**（Bash 工具 payload 文件机制，命令全文不在任何进程命令行，整串指纹永不命中）；**匹配用整段∨段尾 30 字符双探针**（`python.exe -c` vs `python -c` 可执行名差异）；**所有子进程必须 CREATE_NO_WINDOW**（弹窗轰炸案发）。机制对码成熟范式 `E:\potato_ue\Tools\gate_watchdog.py`。
  ⑦**R7 禁临时脚本（2026-12-11 用户拍板「不允许在 tmp 下面写临时脚本，走复用路线；没有脚本也补到 tools 下」）**：落在 `wt_tree_gate.py`（同一脚本服务 Bash 与 Write|Edit 两个 matcher）：往 `.workbuddy/tmp` 写脚本文件（Write/Edit 的 `file_path`，或命令里 `>` / `>>` / `tee` / `cp` / `mv` / `touch` / `sed -i` 之后跟 tmp 脚本路径）→ 拦并指向 `tools/` 对应目录 README；只读 / 只跑旧脚本不拦；nl-engine 域外不管；逃生口 `NL_HOOK_ALLOW=1` 留痕。**ZCode 运行时同一规则**：薄壳 `~/.zcode/cli/hooks/nl_engine_gate.py` 经 `runpy` 调同一真身（规则单源），按 ZCode 协议输出 `permissionDecision: deny`，登记在 `~/.zcode/cli/config.json` 的 PreToolUse 两个 matcher；配置在会话启动时加载，**改完要新开会话才生效**。
  探针离线实测生效（R1~R6 各正反例 + 豁免；R7 十四条正反例两套运行时各测一遍）。新增硬闸照第 9 条维护铁律四步流程；逃生口一览：`NL_REG_FULL` / `NL_CTEST_ALLOW` / `NL_HOOK_ALLOW` / `NL_FG_ALLOW` / `NL_FG_NO_WATCH`（R6 免挂）/ `NL_FG_KILL_SECS=N`（R6 截止秒数，默认 300）。
> 完整版（含占用说明、M-J0 等里程碑衔接）见 `docs/PARALLEL-TRACKS.md` §7。

---

## 本项目其余硬约束（速查，完整见各文档）

- **回复语言：简体中文（2026-11-09 固化）**：本项目所有 Agent 回复默认使用简体中文；代码、标识符、技术术语、命令、文件路径等保留英文原文不翻译。
- **UE 源码只读不抄**：EULA 与项目 MIT 不兼容，一行 UE 代码都不许进 repo；参考结构与边界情况处理思路。
- **构建链不依赖任何厂商图形 SDK**：`CMakeLists.txt` 不得出现 `VULKAN_SDK` / `find_package(Vulkan)`。后端对称：D3D12 走 Windows SDK，Vulkan 头走 `NVRHI_FETCH_VULKAN_HEADERS`，Slang 独立获取。
- **图形 API / NVRHI / ImGui 符号只允许在 `renderer/`**；`core/` / `viewer/` 零命中。
- **双后端纪律（必须同时通过 / 画面一致分档 / 与官方对齐）**：见上方「代码开发与双后端纪律」节。
- **构建 / 编译 / 运行期踩坑汇总**：见 `docs/DEV-PITFALLS.md`（NMake 必用、Vulkan 静态链接宏、139 段错误、SPIR-V 入口恒 `main`、NMake 时间戳陷阱、`SceneConstants` 160B 等）。
- **里程碑必须有「交代」**：见上方「里程碑交付纪律」节（渲染版 = `example/` 基线、工具版 = 展示台用例 + 归档；tag 在验收后打、提交前 regression 全绿、四栏台账写实、约定写回 canonical 文档）。
- **展示台网站（里程碑 review 入口，2026-11-09 固化）**：`modules/test-framework/showcase/start.bat` 或 `python modules/test-framework/showcase/server.py --port 8787` → http://127.0.0.1:8787/；侧栏按里程碑版本回放成功用例，数据源唯一 `modules/test-framework/cases.json`、基线图在 `example/<版本>/`；验收闸是 `--check` 退出 0；起服务前先 `netstat -ano | grep 8787` 查残留进程（详见 `docs/DEV-PITFALLS.md`）。
- **用户实测结论 > 任何网页 / 官方文档信息**。
