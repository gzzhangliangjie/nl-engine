# M-EFF2 · C++ 热重载调研报告（**已收口：负结论 + 降级拍板**）

> 状态：**收口稿 v1.2**（2026-11-26）。**用户拍板（20:23）：「支持增量编译 + shader 热更 这个更合理」**——
> C++ DLL 热重载 / blink 接入路线关闭；落地改为 ① shader 热重载（并入 M-EFF1 监听基建）+
> ② 增量编译优化（见 §7 决议）。本报告保留为决策依据存档。
> 背景：ABSORB-PLAN §4 序 10 估 3~5d 的前提是 Carrot 式 jet-live 即插即用；本文复核该前提在
> 本仓（MSVC14.38 + C++17 + 静态单体 exe + Windows-only + SDK 打包给游戏仓）下是否成立。

---

## 1. 结论先行

| 候选 | 判定 | 一句话理由 |
|---|---|---|
| jet-live（Carrot 路线） | **否** | 上游明确「I have no plans to support windows」；机制基于 ELF/Mach-O 解析，PE/COFF 根本不适用 |
| Live++（Carrot 备选） | **否（除非买）** | 商业闭源付费（30 天试用，许可激活制），违反选型硬闸①「开源且无使用风险」，不能 vendor |
| blink（crosire，BSD-2） | **待 spike** | 唯一不需要架构手术的 Windows 方案（外挂式运行时链接器）；但 ICF/优化是真实阻力，需 0.5~1d 实测 |
| 自研 DLL 热替换 | **负收益** | 架构手术 + 破坏 M-EFF0 堆一致性 + SDK 面污染，估 7~10d+，台账 3~5d 不成立 |
| **降级①：shader 热重载** | **建议首选** | 与任务 B 监听基建共享，成本 1~2d，命中最高频迭代（改 .slang 不重启不重链） |
| 降级②：fast-rebuild | 备选 | NMake 全量重编痛点的钝刀，PCH/unity build，1~2d，收益中等 |

---

## 2. 候选事实核查

### 2.1 jet-live（Carrot `Engine.cpp:104~193` 同款）

- 上游 README 原文：*"It works on linux and macOS… **If you need something similar for
  windows, please try blink, I have no plans to support windows.**"*
- 机制不可移植：启动时读 **ELF/Mach-O** 头与 section 找符号 → 监听源码 → 增量编译 →
  新代码链成 `lib_reloadXXX.so` → dlopen → 函数 hook + 静态状态搬迁。PE/COFF 无对应实现。
- 约束：多线程应用重载不可靠（作者 TODO）；只保证 debug 构建（-O0）；lambda 带捕获不可靠。
- Carrot 能用它是因为 Carrot 开发环境在 Linux。**对本仓 MSVC14.38 = 死路，不再评估。**

### 2.2 blink（crosire/blink，BSD-2-Clause）

- 形态：**外挂工具**（`blink.exe foo.exe -args` 启动或 `blink.exe PID` 附加），完全不改工程
  结构——解析目标 exe 的 PDB → 拿源文件清单与编译命令 → 监听改动 → 重新编译单个 obj →
  COFF 运行时链接进目标进程 → 函数入口写 jump 补丁。全局变量保址（新代码引用旧地址）。
- 硬前提：目标 exe 有 PDB。本仓 CMakeLists 已有 **Release + `/Zi /DEBUG`**（M-CRASH0，
  崩溃符号化用）→ PDB 全量产 ✓。
- 已识别阻力（spike 要验证的）：
  1. 链接器 `/OPT:REF /OPT:ICF`：ICF 折叠相同 COMDAT，函数 patch 地址可能歧义 → spike 需
     关 ICF 的 dev 变体配置（或验证 ICF 下 patch 是否仍正确）；
  2. 优化内联/ stripped 符号：Release 优化下部分函数被内联，patch 不到入口 → 视 spike 结果
     可能需要 RelWithDebInfo 级别 dev 配置；
  3. 上游活跃度：master `19b1560a`（ls-remote 实查，具体日期未核），存在多个社区 fork
     （wbskyboy / phr34k / LDT9510——后者把 `--no-compile` 设默认，说明「watch+编译」模式
     有坑，改用手动触发更稳）；
  4. 附加式注入（remote thread）与游戏仓 SDK 无关——blink 是 dev 机工具，不进 SDK 打包面。
- 与本仓全局状态：函数 patch 保址保堆 → **与 M-EFF0 mimalloc 兼容**（堆还在 exe 内，
  新 obj 由 blink 自己编译链接，其 new/delete 引用目标进程已覆盖的符号——需 spike 验证）。

### 2.3 Live++（Superstimulus，Carrot 的 `USE_LIVEPP` 备选）

- 商业闭源，许可激活码制（XXXX-XXXX-XXXX），30 天全功能试用，之后付费；Windows /
  Xbox / PS5。业界口碑好（Epic/Frostbite 工程师背书），支持 MSVC 全特性。
- 选型硬闸①要求**开源且无使用风险**：闭源商业库不能 vendor、不能进 MIT 仓库分发面。
  **除非用户愿意单独购买许可并接受闭源依赖，否则按闸排除。**

### 2.4 自研 DLL 热替换（「拆 DLL」方案）

本仓冲突面清单（实读结论）：

| 冲突点 | 内容 |
|---|---|
| NVRHI 设备/交换链 | 句柄归属单 exe；DLL 重载后旧代码持有的 device/swapchain 指针跨边界 → 需 handle 间接层 |
| Slang 编译器生命周期 | 全局 session + 编译产物 blob 生命周期跨 DLL 边界 |
| dotnet hosting | hostfxr 一次性初始化 + collectible ALC；DLL 重载不能重新 host CLR，宿主接口指针必须常驻 exe 侧 |
| **全局状态/分配器** | M-EFF0 刚把堆统一进 mimalloc-static（exe 内）；DLL 方案 = DLL 侧自带 CRT/堆 → 跨边界 new/delete 即 UB，**直接推翻 M-EFF0** |
| SDK 打包面 | 游戏仓静态单体 exe；热重载 dev-only 能力，SDK 必须排除 → 打包脚本加例外面 |
| 工程规模 | viewer + 23 模块 target 全静态；可热更子集的边界（gameplay？renderer？）需先拍板 |

成本复核：台账 3~5d 基于 jet-live 现成；Windows 自研 DLL 热替换实际 = 接口拆分 +
生命周期管理 + SDK 例外 + 堆边界治理，**估 7~10d+ 且长期维护税**（每个跨边界类型都要
工厂化）。负收益，不建议。

---

## 3. 降级选项代价矩阵

| 选项 | 成本 | 收益 | 风险 | 备注 |
|---|---|---|---|---|
| ① shader 热重载 | 1~2d | 高（改 .slang 不重启不重链，最高频迭代） | 低 | 与 M-EFF1 监听基建共享（同一个 watcher + 去抖）；走 RenderGraph 声明式 pass 换 PSO |
| ② fast-rebuild | 1~2d | 中（NMake 全量重编缓解） | 低 | PCH / unity build / 增量依赖修复；与热重载正交，可单独做 |
| ③ blink spike | 0.5~1d | 待验证 | 中 | 验证 ICF/优化阻力 + mimalloc 交互 + NVRHI 句柄存活；通过后再谈接入（接入另计 2~3d） |
| ④ DLL 热替换 | 7~10d+ | 高但替代品多 | 高 | 破坏 M-EFF0、污染 SDK 面、长期维护税 |

---

## 4. 佐证：C# 层热重载已有（2026-11-26 实读，用户问询确认）

`core/src/script/ScriptHost.cpp`：**`console.reload-script` 命令已实装**——
- collectible ALC swap（可卸载 AssemblyLoadContext），同名 DLL 覆盖工作流；
- 状态留在 C++ 宿主（state stays in C++），跨 reload 重绑定无损（W2A 验收线）；
- 次序铁律：unload 前必须 `scriptUnregisterAll` 清空注册命令（旧 ALC thunk 悬空），
  load/reload 走同一幂等编排；
- 触发方式 = console 命令手动触发（无文件监听自动化；M-EFF1 监听基建可顺带覆盖）。

**含义**：gameplay 层迭代（C# 脚本改逻辑）已经不重启进程了。C++ 热重载的边际收益
收窄到「改引擎/渲染器 C++ 代码」这一个面——进一步支持 §4/§5「降级① + blink spike
可选、DLL 方案不做」的结论。

---

## 5. 补充：其他开源方案核查（2026-11-26 二轮检索）

| 方案 | 许可/活跃 | Windows | 机制 | 对本仓判定 |
|---|---|---|---|---|
| **fungos/cr**（1.8k★） | MIT；2025-03 仍更新（转 CMake） | ✓（含崩溃保护/静态状态迁移） | host/guest：宿主 exe + **guest 编成 DLL**，`cr_plugin_update` 每帧步进，CR_LOAD/UNLOAD/CLOSE 生命周期回调 | 与 §2.4 自研 DLL 同一冲突面（堆劈两半、NVRHI 句柄、hostfxr、SDK 面）；好处是边界协议现成。若未来真做 DLL 化，**底座选它而不是自研** |
| **RCC++**（RuntimeCompiledCPlusPlus，2.3k★） | zlib 类宽松；活跃（一周内有提交） | ✓ MSVC 成熟 | 运行时重编译变更 TU + 对象换入；需给热更类挂 `CR_INTERFACE` 系宏 + 元构造 | 侵入面大：本仓 23 模块/数千类要逐个标注才有效，等于全仓宏手术；且同样过不了堆边界。否 |
| **island / ponos**（tgfrerer，1.3k★） | MIT；2025-09 仍有提交 | ✓ | 函数级 patch（BYO-PLT 自研汇编 trampoline 保回调地址稳定）+ 模块化 Debug 动态/Release 静态双形态；shader/资产热重载一体化 | 思路最接近 blink（免架构手术），但它是**整套渲染器框架**，不是可嵌入的独立库——ponos trampoline 无独立发布。只可抄思路（PLT 思想对 blink spike 有参考价值） |
| hybridclr 等 | — | — | Unity IL2CPP C# 热更新 | 领域不符，排除 |

**结论不变**：开源世界里「免架构手术 + 可嵌入」的 Windows C++ 热重载只有 blink 一个
真候选；cr 是 DLL 路线的现成底座（仅当用户未来拍板 DLL 化时启用）；
island 证明「模块化 Debug 动态 + Release 静态」的工程形态可行，但不是拿来即用的库。

---

## 6. 建议（等拍板）

1. jet-live / Live++ / 自研 DLL 三路按上表排除或挂起；
2. **建议把降级①（shader 热重载）并入 M-EFF1 收口**（监听基建反正是同一套，边际成本低）；
3. blink 是否做 0.5~1d spike 由用户定：spike 只验证可行性不接产品代码；通过后再单独
   立项接入。

> **2026-11-28 拍板（综合规划轮）**：blink spike **暂缓（不立项）**——快速热更近期终态 =
> EFF1（shader/纹理/scene json/rml，验收收尾挂 M-RF 排期表）+ M-SC3（C#）；触发重评条件 =
> M-RF0/1 拆分收官后 C++ 迭代等待仍是明显痛点。本报告其余结论（jet-live/Live++/DLL 否决）不变。
