# nl-engine 开发规范与踩坑汇总（DEV-PITFALLS）

> 配套纪律见仓库根 `AGENTS.md`（决策前置铁律 / 里程碑交付纪律 / 代码开发与双后端纪律）。本文件是**构建、编译、运行期高频问题的集中速查**，内容均来自 `CMakeLists.txt` 注释、`scripts/build-m0.2.bat`、`docs/MILESTONES.md` 踩坑栏、`docs/SHADER-CONVENTIONS.md` 的实测记录。
>
> 凡本文件与 `AGENTS.md` 冲突，以 `AGENTS.md` 为准。

---

## 1. 构建系统规范（CMake）

- **后端对称、零厂商 SDK**：`NL_GRAPHICS_BACKEND`（`AUTO|DX12|VULKAN`）编译期选定；Windows 下 `AUTO` 落 `DX12`。`CMakeLists.txt` **不得**出现 `VULKAN_SDK` / `find_package(Vulkan)` / 要求装 Vulkan SDK。D3D12 头库来自 Windows SDK，Vulkan 头走 vendored `thirdparty/vulkan-headers`，loader 是驱动自带 `vulkan-1.dll`，Slang 独立获取。
- **NVRHI 只编译当前后端**：`NVRHI_WITH_VULKAN` / `NVRHI_WITH_DX12` 单开，`NVRHI_FETCH_VULKAN_HEADERS=OFF`、`NVRHI_FETCH_DIRECTX_HEADERS=OFF`（不联网）。
- **Vulkan 静态链接必踩的坑**：静态链 `nvrhi_vk` 时 NVRHI 不会自动生成 Vulkan 动态派发器存储与 init，必须显式 `target_compile_definitions(nvrhi_vk PRIVATE NVRHI_SHARED_LIBRARY_BUILD=1)`，**否则链接期存储未定义、运行期 dispatcher 未初始化直接崩**；DX12 后端不受影响（`CMakeLists.txt:75-80`）。
- **Vulkan 不链 `vulkan-1.lib`**：靠 loader 运行时解析函数指针（本机无静态导出符号可链）；`renderer` 自己也要吃 `vulkan.h`，故 CMake 给 renderer 加 `VULKAN_HPP_DISPATCH_LOADER_DYNAMIC=1` + 私有 include（`CMakeLists.txt:152-160`）。
- **DXIL 依赖 Windows SDK 的 `dxcompiler.dll`/`dxil.dll`**：CMake 用 `file(GLOB …/Windows Kits/10/bin/*/x64/dxcompiler.dll)` 取版本最高者，**不下载**。找不到 `dxcompiler.dll` 直接 `FATAL_ERROR`。
- **Slang 独立获取**：`slangc.exe` 必须在 `thirdparty/slang/dist/bin`，否则 `FATAL_ERROR`。
- **shader 自动收集**：`file(GLOB renderer/shaders/*.slang)` 自动列出源，每个 `<name>.slang` 出 `vs/ps/vscluster/pscluster` × `spv/dxil` 共 8 产物。**新增 `.slang` 后若没触发重编，手动重跑一次 build 脚本**（GLOB 在 configure 时求值）。
- **符号分层（已在 CMake 锁死）**：图形 API / NVRHI / ImGui 符号只允许活在 `renderer/`；`core/` 与 `viewer/` 零命中。`nl_core` 不链任何图形库；`viewer` 只链 `nl_core + nl_renderer + glfw`，**不调用 `groupClusters` → 链接器不把 `grouping.obj` 拉进 viewer → 无 METIS 负担**。
- **编译选项**：C++17；MSVC 下 `/W4 /permissive- /utf-8 /bigobj`，`/wd4819` 压 NVRHI 上游非当前代码页字符噪音（不影响代码）。

---

## 2. 本机构建环境（2026-11-06 实测）

- 工具链：VS2022 + MSVC **14.38** + Windows SDK **10.0.26100.0**；CMake **3.31.6 便携版**在 `E:\UE_STUDY_2026\.build-tools\`。
- **必须用 `NMake Makefiles` 生成器**：VS 生成器走 MSBuild，会撞 `HTTPS_PROXY` 与 `https_proxy` 同时存在的大小写不敏感 Hashtable 冲突而失败。这是 M0.0 踩坑 #6，别换回 VS 生成器。
- **不用 `vcvars64.bat`**：本机它内部调 `reg.exe` 定位 Windows SDK，而 `reg.exe` 被沙箱策略拦；三个环境变量（`INCLUDE`/`LIB`/`PATH`）在 `scripts/build-m0.2.bat` 里显式写死。
- **双后端分目录增量**：`build/DX12` 与 `build/VULKAN` 各自复用，`thirdparty` 保持增量；切后端 = 换目录，不重拉第三方。
- **生成器两档（M-EFF3 起，2026-11-30）**：`scripts/build-m0.2.bat` 缺省仍 NMake；`NL_NINJA=1` 切 **Ninja**（便携 exe `E:\UE_STUDY_2026\.build-tools\ninja-1.12.1\`，MIT，溯源见 `docs/efficiency/EFF3-BUILD-SPEED-PLAN.md` §5）。NMake 保留的理由只剩「VS 生成器撞 HTTPS_PROXY Hashtable」——Ninja 不走 MSBuild，无此坑。实测（EFF3 §6）：全量干净构建 DX12 578s→108s、VULKAN 648s→110s。
- **「改布局类头必删全部 obj」规则按生成器分档（EFF3.3 实证改写；⚠ 2026-12-01 M-FT2 再实证**部分**失效）**：该规则根因 = NMake 树头依赖追踪失效（SUPPRESS_REGENERATION 等）；EFF3.3 曾实证 Ninja 树改 `scene.hpp` 免删 obj 增量重建即安全（10s rc=0 selftest 绿）——**但 M-FT2 同树再次改 `scene.hpp` 时增量重建产「确定性崩 0xC0000005、崩点随 args 漂移」的混链产物（night-demo+--sky-bg 必崩、全量删 obj 重编后同一代码 rc=0），EFF3.3 的「Ninja 免删」结论不成立为普适口径**。现行铁律回归单一口径：**凡改含 struct 成员/数组尺寸的头文件，无论生成器，先删全部 obj 再构建**；「症状识别」不变（基线 rc=0、新代码确定性崩且崩点漂移 = 先怀疑混合布局，第一动作全量重编，不要先做代码二分）。
- **标准构建命令（范式见 `scripts/build-m0.2.bat`）**：
  ```
  set CMAKE_BIN=E:\UE_STUDY_2026\.build-tools\cmake-3.31.6-windows-x86_64\bin\cmake.exe
  "%CMAKE_BIN%" -S . -B build\DX12   -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release -DNL_GRAPHICS_BACKEND=DX12
  "%CMAKE_BIN%" --build build\DX12
  "%CMAKE_BIN%" -S . -B build\VULKAN -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release -DNL_GRAPHICS_BACKEND=VULKAN
  "%CMAKE_BIN%" --build build\VULKAN
  ```

---

## 3. 常见编译 / 链接 / 运行错（含 139 段错误）

| 现象 | 根因 | 处理 / 预防 |
|---|---|---|
| **进程退出码 139（段错误）** | NVRHI 析构顺序错：`shutdown()` 先销毁原生对象，NVRHI 再在已销毁的 device 上 `Reset` → use-after-free。 | 先 `nvrhiDeviceHandle_.Reset()` 让 NVRHI 用活着的 device 清内部对象，再销毁原生对象（MILESTONES:122；`backend_vulkan.cpp:733/751`）。 |
| **首帧 139 段错误** | 新增 GPU 资源时 slot 级同步表没在 `createTargets()` 初始化；`renderFrame` 在 `ensurePipeline` 之前就按 slot 访问 → 空指针。 | 任何新 GPU 资源的 slot 同步表必须放进 `createTargets()` 初始化（MEMORY 渲染约定）。 |
| **三角形全黑、调试层零报错** | SPIR-V 入口名被设成 `vsMain`。NVRHI SPIR-V 恒以 `main` 为入口，`setEntryName("vsMain")` 找不到 → `createShader` **静默返回 NULL** → pipeline 建不出。 | SPIR-V 入口恒 `main`；DXIL 才 `vsMain/psMain`（SHADER-CONVENTIONS §2.1；MILESTONES:15/185）。 |
| **顶点错乱 / 黑屏，能编译** | shader 顶点输入布局与 backend C++ 的 `VertexAttributeDesc`（slot/格式/步长）不一致。 | 改任一侧必须同步另一侧（SHADER-CONVENTIONS:37）。 |
| **`SceneConstants` 内存错乱** | 整块 `memcpy` 把尾部 `bool cullBack` 等字段冲掉。 | `SceneConstants` 严格 **160 B**，**禁止整块 memcpy**（MEMORY 渲染约定）。 |
| **NMake 显示 `Built target` 却没重编、二进制还是旧的** | 手动 `cp` 把另一后端的 exe/产物盖过来，时间戳更新 → NMake 只看时间戳判定最新。 | **覆盖产物必须删掉再编**；backend 自证看日志 `shader=spv/dxil` 与 `backend: vulkan/dx12`（`CMakeLists` 注入宏；MILESTONES:644）。 |
| **`slangc -dxc-path` 在 Git Bash 里碎** | Bash 对带空格路径再分词/转义，`dxcompiler.dll` 路径被切碎 → `failed to load downstream compiler 'dxc'`。 | 手工验证时用单引号反斜杠 Windows 路径直传；CMake 构建内不受影响（MILESTONES:395）。 |
| **map 全失败 + segfault（dump 旁路）** | 新建常量缓冲没设 `initialState` → NVRHI 状态跟踪报 `Unknown prior state` → **Device Removed**（A22，2026-12-13 实锤；崩点伪装成设备级崩溃）。 | NVRHI 新建资源（尤其 CB）凡进 dispatch/bind 必须给全 state 字段（`initialState`/`maxVersions` 同为高发丢字段）。另：mip1+ 回读唯一可行路径 = compute 直拷 kernel（`csEnvMipCopy`，`copyTexture` src mip>0 = device removed，见 IBL-ALIGN-POSTMORTEM 坑 4B/16）。 |
| **工具卡 `select` 空选项展开成空参数** | cases.json 空选项被展平成空 arg，工具侧没跳过。 | 工具侧遇到空参数跳过；server/regression 同一套 `expectExit` 语义（MILESTONES:468）。 |
| **展示台新实例绑定静默失败** | 8787 端口被旧会话残留进程占着。 | 验证前先 `netstat -ano | grep 8787` 查残留，`taskkill` 清掉再起（MILESTONES:464）。 |

> **139 是本项目最常见的运行期崩溃信号**，多半是「析构顺序 / 资源 slot 未初始化 / 覆盖产物没删」三类。定位时优先看 NVRHI 是否在活 device 上析构、首帧是否访问了未建资源。

---

## 4. Shader 与双后端一致性（速查，详版见 `SHADER-CONVENTIONS.md`）

- **一份 `.slang` 双目标（SPIR-V + DXIL）两后端都能加载出正确画面** = 通用管线验收核心，不是「顺带试一次」。
- SPIR-V 编译必须带 `-fvk-b-shift 256 0 -fvk-t-shift 0 0 -fvk-s-shift 128 0`；shader 只写 `register(b0/t0/s0)`，**禁 `[[vk::binding]]`**。
- 三角形 ID 用 `SV_PrimitiveID`（PS 直接收、VS 不用传）；颜色用整数 hash（pcg 风格），无浮点随机源 → 同参重渲染 PNG 确定，可进截图回归。
- **双后端画面一致必须分档**：`bytes`（MD5 逐字节）/ `near`（≤1/255 且 ≤2 px）/ `FAIL`，**禁止只写「一致」**（AGENTS.md「代码开发与双后端纪律」）。
- 改 shader → 重编字节码自动触发，无需手跑 slangc。

---

## 5. 离线工具与资产规范

- **`nanite-tools` 只链 `nl_core + meshoptimizer`**（meshopt 仅作 `simplify` 的对照 oracle；`core` 自身 QEM 是正式实现），零图形 API，不依赖 `renderer` / `viewer`。
- **工具 exe 恒指当前构建**：`build/{dx12,vulkan}/nanite-tools.exe` 两份都要用**本后端**重编，**别 `cp` 盖**（NMake 时间戳陷阱，见 §3）。
- **`.nmesh` 字节语义**：`Meshlet::triangleOffset` 是**字节偏移**（每三角 3 字节），不是三角号——读三角窗口一律 `base = triangleOffset + t*3`（`meshlet.hpp` 已钉死注释；MILESTONES:684）。
- **与官方效果对齐**（AGENTS.md 纪律第 3 条）：fallback 焊接 2.6% ≈ UE 默认 2%（不做第二次独立简化）；朝向锚判定随折叠同步更新；按组重切保证父子簇不重叠。任何偏离官方口径必须解释留痕（写进 `S*-PLAN.md` / `MILESTONES.md` 踩坑栏）。

---

## 6. 调试工具链（S1~S14 沿用）

- **L0** 画面证据（截图/PNG）→ **L1** RenderDoc（进程外零改动启动，精确抓帧才加 `--capture-frame N`）→ **L2** NVRHI timestamp query（整帧 GPU 计时）→ **L3** Nsight / PIX / PresentMon / Tracy（时间线佐证）。
- RenderDoc 覆盖 DX12 + Vulkan 双后端；调试工具**不进 CMake、不读 SDK 路径**。
- `viewer --selftest` / `nanite-tools selftest <sub>` 是无 GPU、无窗口的机械验收，CI 里 `ctest` 直接跑；提交 / tag 前 `python tools/regression.py` 全量历史用例 × 双后端比对基线必须全绿。

---

## 7. 踩坑记录怎么写（台账纪律）

`docs/MILESTONES.md` 四栏（动作 / 提交版本 / 完成情况 / 踩坑）**写实追加，不许写「已完成」「无」**。踩坑栏固定格式：**现象 → 根因 → 处理**。本文件 §3 的表格就是按这个格式沉淀出来的，新踩坑优先补进对应表格行，再在台账留痕。

---

## 8. 开工闸：文档状态交叉验证（2026-12-04 事故沉淀）

| 现象 | 根因 | 处理 / 预防 |
|---|---|---|
| 按「待开工」旧快照落码，往已精简的 `scene.cpp` 堆 ~100 行材质代码（CB 208→224B / t14/t15 绑定），被用户当场拦下、全量 `git checkout` 回退 | ① `.workbuddy/memory/MEMORY.md` 停留在 2026-11-28 口径「M-RF0~2 立项挂账」，没同步 12-01 收口；② `REFACTOR-PLAN.md` **头部写「待开工」、文末排期总闸却已勾销 RF0~3 全部收官**，只读前 70 行就采信头部；③ 12 月无工作日志（最后一份 11-30），「读最近日志」这条路断了；④ 用户提示「最近迭代了流程」时检索词只含「参数/流程/加参数」，没命中「scene.cpp 精简/拆分/RF0」 | ① **状态只认三处**：`MILESTONES.md` 对应节 + `REFACTOR-PLAN.md` 文末排期总闸 + `git tag -l 'rf*'`，头部/立项快照一律当历史；② **同一文档必须读全**，禁止只读前 N 行就下状态结论（本次就是栽在只读前 70 行）；③ 用户说「最近改了流程/规矩」时，检索词必须**同时含模块名与本轮动作**（如 `scene.cpp 精简 拆分`），不能只搜抽象词；④ **落码前 `grep -rln <目标函数> renderer/src/*.cpp` 确认函数当前所在 TU**，禁止按立项快照猜落点；⑤ 全程只读核查不落码，直到落点被证据确认。 |

> 本条与 `AGENTS.md`「决策前置铁律」「开工闸」同源：三处实读 + 开发历史缺一不可。
> 精简/重构后的仓库，**「函数在哪个文件」是事实问题，必须实测，不是从计划文档推断**。

---

## 9. GPU 资源排查纪律（2026-12-05 固化，起因：M-EXT1 BarnLamp TDR，AGENTS.md 同名节为速查）

**案情**：M-EXT1 KHR_materials_anisotropy，BarnLamp 采样 aniso 纹理即 TDR（0x887A0006，frame 4≈2s），连跑几十轮 shader 级二分全假阴性。终局两个真根因，全是资源层、零 shader 关系。

| 现象 | 根因 | 处理 / 预防 |
|---|---|---|
| BarnLamp 近距/远距全挂（Suzanne 全过），shader 怎么改都挂 | thickness 纹理 `td = ad;` 连 `mipLevels=12` 继承，prim0 thickness 无贴图 → **1×1×12mip = D3D12 非法 desc** → 纹理创建残废 → 上传 CopyTextureRegion 非法 → GPU hang | ① **第一轮 debug layer 日志里就有报错**（`CreateCommittedResource3: MipLevels must be 0 or <= 1 when Width is 1`），被当噪音淹没几十轮——TDR 开工先 `grep -i error` 全量拉错误行；② desc 复制后 width/height 改了、mipLevels 必须显式重算 |
| 修复一后仍挂（v2/v5/v6/v7/v10/v12b/v13 全 frame 4），同一二进制后来又连续 6 次全过 | 早期实验全在 thickness 非法 desc 的脏状态下跑，**假说全被假阴性错误证伪**；多个后台 fullbuild 交叠写同一 build/DX12（dxil 时间戳差 2 分钟）、build 静默失败跑旧 exe——数据源三次不可信 | ① 脏状态下的实验结论一律作废，先修已知报错再二分；② 构建独占 + build 尾 `grep "error C"` + 产物时间戳三闸；③ 强诊断三炮前置：GBV（GPUVA 逐条校验 descriptor）/ VK 对照 / WARP，任何一炮早打都能砍掉大半轮次 |
| GBV 一开 8 帧全过 GPUVA 零违规；v12b 持纹理句柄仍挂 frame 4；bc 纹理同样局部句柄却长期没出事 | **NVRHI command list 只对显式绑定资源持引用，heap-directly-indexed 资源无人追踪**；descriptor table 不持引用。局部句柄析构 → 延迟释放队列数帧后 destroy → 采样悬垂资源 → TDR（frame 4≈2s 时序吻合）；GBV 持全部资源引用所以救活；RF5 老 8 槽位纯属侥幸 | 模型纹理建完**必须转 Scene 成员持有**（`Scene::modelTexKeep_` 先例，含老 8 槽位一并收编）+ shutdown 清单释放；新 GPU 对象进 shutdown 清单铁律（VK 退出 139 同源） |
| 排查中两次误判「驱动劣化/硬件问题」被用户骂回 | 证据不全就往环境甩锅 | restore 形态 + Suzanne 复跑通过即证伪驱动假说——**甩锅前先跑最小对照**（已知好配置 + 被测变量） |

**方法论教训**：本案「几十轮」主要耗在顺序反了——假说驱动 + 污染数据上精确二分。正确顺序（已固化 AGENTS.md 同名节第 3 条为硬序）：全量日志 → **GBV → VK → WARP 三炮按序打完**（每炮分钟级、各自切掉 1/8 问题空间）→ 才允许进入干净状态的针对性二分。实验矩阵全景见 `.workbuddy/memory/2026-12-05.md`。
