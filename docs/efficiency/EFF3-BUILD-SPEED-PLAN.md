# M-EFF3 · 编译提速：Ninja + PCH + 局部 configure（拍板 2026-11-28）

> 状态：**已拍板待开工**（2026-11-28 用户五项拍板；排期 = M-IBL0 补收口之后、M-RF0 之前）。
> 执行口径：主线（不建 wt / 不 claim，同 EFF0/EFF1 先例）；构建一律后台 + 尾写 `bg-last.log` 锚。
> 冻结面：**零源码改动**——本轮不碰任何 .cpp/.hpp/.slang 一行，纯构建链与 CMake。

---

## 1. 背景（2026-11-28 规划轮实测）

- 全仓 `NMake Makefiles` 生成器 = **纯串行编译**（无并行），无 PCH、无 unity build；全量重编分钟级，双后端各一轮。
- 单 TU 巨石放大痛点：scene.cpp **16869 行**（改一行 = 重编整个 TU）、「改布局类头必删全部 obj」（nmake 头依赖追踪失效，M-TOOL0 踩坑④）。
- **shader 编译非瓶颈（实测）**：model.slang（1623 行/15 入口）单入口 slangc DXIL 0.48s / SPIR-V 0.40s，全 30 产物 ≈ **15 秒**。编译提速主战场 = C++ TU。
- NMake 必用的历史理由（DEV-PITFALLS §26）= 避 VS/MSBuild 的 `HTTPS_PROXY`/`https_proxy` Hashtable 冲突——**该理由对 Ninja 不成立**（Ninja 不走 MSBuild）。
- **`build-m0.2.bat` 每次构建都无条件重跑 configure**（第 44~48 行）——2026-11-28 用户点名「光 CMake 组装就要花很久」，实测热树 configure 6.0s（Configuring 0.5s + Generating 5.4s），每轮白付；冷树更贵（待补测）。
- 头耦合面实测：scene.hpp 只被 3 个 TU include（双 backend + scene.cpp）；**renderer.hpp（919 行）被 10 个 TU include**（viewer/main.cpp、scene.hpp、各面板 hpp、football 模块）= 真正的耦合大头。

## 2. 三处证据（2026-11-28 定向实读）

| 来源 | 怎么说 |
|---|---|
| Carrot | PCH 两级（core 标准库+glm / engine vulkan+Jolt）+ `/MP` + `/Z7`，**无 unity build**；目录模块 ≠ target 拆分（17 模块目录塞一个 STATIC，目录拆分的编译收益被 target 粒度吃掉） |
| bevy | 65 crates + bevy_dylib（空壳 dylib 跳过最终全链，"make incremental builds compile much faster"）——细粒度编译单元 + 动态链接是 Rust 侧解法；C++ 侧对应物 = 多 TU 并行 |
| UE5.8 | unity + adaptive unity + shared PCH 默认全开（引擎模块默认 unity，游戏模块须 ≥32 文件才开——小模块强制非 unity 保单文件迭代速度，`UEBuildModuleCPP.cs:939-953` / `TargetRules.cs:1930-1936`）；AdaptiveUnity 后台跑 `git status` 取工作集，自动把正在改的文件移出 unity 球并以 virtual file 占位防 blob 重排（`SourceFileWorkingSet.cs:120` / `Unity.cs:355-462`）——unity 对增量迭代不友好的官方机制自认；**`Renderer/Renderer.Build.cs:35-38` 注释原文承认 Renderer 大模块非 unity 增量更快（勘误：5.8.4 中 `bFasterWithoutUnity` 属性已删，该 4 行注释为残迹死代码，引用时须注明）** |

## 3. 拍板记录（2026-11-28，用户拍板）

- **① 主路线 = Ninja + PCH**。否决 JOM（nmake 头依赖坑仍在）、否决仅 PCH（全量仍串行）。
- **② unity build 不做**：与 M-RF0 拆文件方向相反；匿名 namespace static 冲突风险（CMake UNITY_BUILD 对冲突文件要逐个排除）；Carrot 不用、UE 官方注释承认大模块非 unity 增量更快——增量才是日常痛点。
- **③ 局部 configure（2026-11-28 用户追加硬要求「局部 CMake 要支持，不能每次跑全量」）**：日常构建只 `cmake --build`，不再每次无条件 `cmake -S -B`；configure 只在首建/显式要求时跑；CMakeLists.txt 变化由 Ninja 自带 build.ninja regenerate 规则自动补跑兜底。
- **④ ninja.exe 便携单 exe**（MIT/Apache-2.0），与便携 cmake 同放 `E:\UE_STUDY_2026\.build-tools\`（仓库外，不入库；来源/版本记录在本文件 §5，同 cmake 管理惯例，无 VENDOR.md）。
- **⑤ 并行分层口径（规划问答固化）**：Ninja = TU 级并行（吃多 TU 排队）；局部 configure = 吃组装等待；PCH = 吃单 TU 头解析。三者互补，主杠杆 Ninja + 局部 configure。单 TU 内部不可并行——M-RF0 拆文件是编译优化的另一半，两里程碑互补。

## 4. 步骤

| 步 | 内容 | 验收 |
|---|---|---|
| EFF3.0 | **基线计时**：DX12/VULKAN 各一轮全量（clean 起步）、configure 热态/冷态、改 scene.cpp 单 TU 增量、改 scene.hpp 删 obj 全量、viewer.exe 链接耗时。数字记进本文件 §6「前」列 | 六项数字齐 |
| EFF3.1 | **Ninja 切换**：ninja.exe 落 `.build-tools` → `build-m0.2.bat` 的 `-G` 改 `"Ninja"` → 旧 NMake build 树作废（改名让位或删，`build/DX12`、`build/VULKAN` 全新重建）→ 双后端 BUILD OK + selftest 全绿 + `--only` 抽 2~3 卡 bytes 零漂 | 双后端绿 + bytes 零漂 |
| EFF3.2 | **PCH**：`target_precompile_headers(nl_renderer …)` 吃 nvrhi 头族 + STL 大头；`nl_core` 吃 STL 大头（taskflow/Jolt 是否进 PCH 按实测取舍）。构建时间对比 + bytes 零漂 | 对比表 §6「后」列 |
| EFF3.3 | **依赖追踪验证**：改 scene.hpp → 不手删 obj 直接增量构建 → 验证 Ninja `/showIncludes` 依赖链正确重建。成立则 DEV-PITFALLS「改布局头必删 obj」条目改写为「Ninja 树免删（`wt.bat cleanobjs` 保留兜底）」 | 结论写回 DEV-PITFALLS |
| EFF3.4 | **构建脚本分层（拍板③落地）**：`build-m0.2.bat` 拆「configure（首建/显式）」与「build（日常）」两档——日常档只 `cmake --build`（Ninja regenerate 自动兜底 CMakeLists 变化），configure 档保留给首建/NL_MODULES 子集/生成器切换。`wt.bat build` 入口同步 | 二次连跑：第二次构建零 configure 耗时 |
| 收口 | 主线口径：annotated tag `efficiency-m3` + MILESTONES 四栏 + 全量总闸（双后端全用例）+ `server.py --check`；耗时对比表固化进本文件 | 全绿 |

## 5. 工具溯源（ninja.exe）

- 上游：https://github.com/ninja-build/ninja ；许可 MIT（Apache-2.0 双许可组件详见上游 LICENSE）。
- 零构建期新依赖：单 exe 无运行库新依赖、不联网拉取、不要求厂商 SDK；MSVC/NMake 环境变量体系（INCLUDE/LIB/PATH 显式写死）原样复用。
- **落码（2026-11-30）**：版本 **v1.12.1**（latest stable tag）；release asset `ninja-win.zip` sha256 `f550fec705b6d6ff58f2db3c374c2277a37691678d6aba463adcbb129108467a`；解压后 `ninja.exe` sha256 `68865c3276d449d746cea5065fdec2baf755d7813e161ab04205b0907b2629b8`（`--version` 实测 `1.12.1`）。落点 `E:\UE_STUDY_2026\.build-tools\ninja-1.12.1\ninja.exe`（仓库外，同便携 cmake 管理惯例，不入库）。

## 6. 耗时对比表（EFF3.0 落码时补齐「后」列与全量项）

| 项 | 前（NMake 串行，2026-11-28 实测） | 后（Ninja 并行 + PCH + 局部 configure） |
|---|---|---|
| configure（热树） | **6.0s**（Configuring 0.5s + Generating 5.4s），bat 每轮白付 | 日常 0s（跳过）；CMakeLists 变化时 regenerate 自动补 |
| configure（冷树） | 待测（EFF3.0） | 待测 |
| DX12 全量（clean） | 待测（EFF3.0） | 待测 |
| VULKAN 全量（clean） | 待测（EFF3.0） | 待测 |
| scene.cpp 单 TU 增量（16.9k 行重编+归档+链接，DX12） | **27.9s**（stage5 可控测量：touch→build→viewer.exe 重链；单后端口径） | 待测（单 TU 增量收益主要来自 PCH 降单 TU 成本，TU 并行对此项收益有限——诚实口径） |
| viewer.exe 链接 | ~4s（由产物时间戳 53→56 推得，含于上项） | 待测 |
| 双后端日常全链（configure×2+build×2+selftest） | ~1.5 分钟级体感 | 待测 |

> 测量口径：`VCToolsInstallDir` 等四环境变量齐备直跑 cmake（漏变量 = crashrptdump LNK1181 假障，见 §7）；scene.obj 16.4MB、viewer.exe 8.9MB，产物 mtime 核验真编非假绿。

## 7. 风险与注意

- `build-m0.2.bat` 是 wt_gate 双闸锚点（`check-build`），改动后须 `scripts/wt.bat <track> build` 兼容验证一遍；已 merge master 的 worktree 自动带新 bat，未 merge 的旧 wt 旧 NMake 树互不影响。
- 切换后首轮全量 = 冷构建（无增量缓存），计时基线在旧树测完再切。
- slang 产物路径 `${CMAKE_CURRENT_BINARY_DIR}/shaders` 不变；运行期字节码加载与 EFF1 热更账本不感知生成器。
- **探针环境必须四变量齐（2026-11-28 实锚教训）**：EFF3.0 基线首轮增量挂在 `nl_crashrptdump` LNK1181 `atls.lib.lib`（双后缀）——初判「跨会话同树构建冲突」**已被推翻**，真因 = 探针直跑 cmake 时漏 export `VCToolsInstallDir`（bat 第 35 行注入、CMakeLists:366 `$ENV{}` 消费）→ 路径展开为空 → 链接项烂掉。仓库代码无 bug；直跑 cmake 探针必须齐 `INCLUDE`/`LIB`/`PATH`/`VCToolsInstallDir`（带尾反斜杠）四变量。构建前 `tasklist | grep -iE "nmake|cl"` 清点残留进程的习惯保留（EFF1.3 踩坑④同族风险仍在）。
