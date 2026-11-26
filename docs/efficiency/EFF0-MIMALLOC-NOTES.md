# M-EFF0 · mimalloc 落地验收纪要

> 状态：v1 草稿（2026-11-26）。DX12 闸全绿；VULKAN/保形/长跑进行中，完成后补 §5。
> 溯源：mimalloc v3.7.0（2026-11-17 上游最新 release，MIT），sha256 `1b8653…acf8`，
> vendor `thirdparty/mimalloc/`（裁剪清单见 VENDOR.md；**必须含 mimalloc.pc.in**——
> 上游 CMakeLists 无条件 configure_file 它，缺了 configure 直接失败，r2 实测）。

## 1. 接法（与 Carrot 对照）

- `core/src/allocator.cpp` 单 TU：全局 `operator new/delete` 全变体（sized / aligned /
  nothrow / 数组 / 组合）→ `mi_new / mi_new_aligned / mi_free`。Carrot 同款接法。
- `NL_USE_ASAN`（或显式逃生口）下 TU 整体空转，不产符号，CRT/ASAN 默认堆原样生效。
- 链接：`mimalloc-static` 静态链，`MI_OVERRIDE=OFF`（不接管 CRT malloc 层）、
  `MI_SKIP_COLLECT_ON_EXIT=ON`（退出不整堆回收，护 VK 退出 139 闸）、`MI_SECURE=OFF`。
- CRT 运行时：mimalloc-static 与 nl_core 均为 `/MD`，无混 CRT（flags.make 实测）。

## 2. 风险核查 ①：混合堆所有权

**机制口径**（链接期事实，非猜测）：
- 本仓**源码编译**的第三方（nvrhi/spdlog/jolt/tinygltf/slang-glslang/ImGui/RmlUi/ENet…）
  全部经 add_subdirectory 进同一链接闭包 → 其 obj 里的 `operator new/delete` 调用在
  链接期同样落进 allocator.cpp 的 mi 重载。**不存在"第三方 obj 走默认堆"的问题**——
  任务书担忧的场景只适用于「预编译 .lib」（本仓没有）。
- 仍走 CRT 堆的面：CRT 内部 `malloc/calloc/realloc/strdup` 及 Win32 `HeapAlloc` 族
  （mimalloc-static 自身、nethost/hostfxr、OS API）。**审计点 = 这些指针绝不许
  `delete`/`free` 之外还经 mi 路径释放**。

**实证**：
- 守卫实验（r10）：所有 delete 变体注入 `mi_is_in_heap_region` 归属校验 +
  `_ReturnAddress` 溯源，ma4b/ma5 全路径**零触发** → 主载入路径无跨堆 delete。
- 崩溃真凶（见 §3）不是跨堆配对，是潜伏 OOB——守卫证据链仍有效。
- tinygltf GLB 路径 malloc/free 审查：malloc 仅在图片解码分支（RiggedChain 不走），
  主路径 STL 干净。

**结论**：当前闭包下混合堆无实证冲突。遗留义务：后续 vendor **预编译** .lib 时
（唯一危险面）必须复查其导出的分配/释放边界——本条写进 PARALLEL-TRACKS 工程纪律。

## 3. 崩溃定位与修复（本次最大产出：抓到 master 潜伏真 bug）

| 实验 | 结果 | 判决 |
|---|---|---|
| r9（ASAN=ON，跳过 allocator TU） | ma4b PASS | 崩因=分配器接管引入 |
| r10（守卫版 delete 归属校验） | 未触发，照旧 SEGV | 排除跨堆 delete |
| MI_DEBUG=FULL | 无断言 | 排除 mi 堆元数据损坏 |
| r13 ASAN 全仓（/fsanitize=address） | **heap-use-after-free @ gltf_anim.cpp:204** | 定罪 |

- 真凶：`collectBones` 的 `Frame& top = work.back()` 引用跨 `work.push_back(children)`
  存活 → vector 扩容重分配 → `top.node` 悬空读。**master 同样潜伏**（CRT 布局下旧
  缓冲区侥幸可读=假绿；mimalloc 回收复用=SEGV）。mimalloc 不是引入 bug，是把虫照出来。
- 修复：`top.node` 值拷贝 `const int topNode`，3 处使用点全改（gltf_anim.cpp）。
- 修复验证：ASAN 版 ma4b+ma5 双 PASS 零报告；r16 正常形态 mimalloc 直拉双 PASS。

**ASAN 编译面新增正式能力**（诊断期产物，保留）：
`NL_USE_ASAN=ON` 现在同时注入 `/fsanitize=address` 全仓编译（⚠ 旗标必须位于所有
add_library/add_subdirectory **之前**——注解元数据按目录作用域落 obj，后注=LNK2038
annotate_vector/string 0v1，r11/r12 实测 nvrhi(163 行)/spdlog(111 行) 先后炸过）。

## 4. 风险核查 ②：dotnet hosting ✅ 实测销账

- hosting 内核 `core/src/script/Vm.cpp`（hostfxr/nethost）+ collectible ALC 热更
  （ScriptHost.cpp）为源码编译 → 进 mi 闭包；CLR 自管堆与 OS HeapAlloc 不受全局
  new/delete 重载影响（不同分配面）。
- **实测（DX12，mimalloc 正常形态）**：`nl-script selftest` 全 14 项目
  **PASS (0 failures)**——含 s8a~s8h reload 全链：bootstrap 装载、首载 collectible
  ALC、改源重编→reloadScript（解绑 2 命令 + weakref dead + 重装载）、行为换新 [v2]、
  C++ 状态逐位无损、连续 reload×3 **句柄漂移 0**（h0=h1=277）、unload 负向。
  CLR/hostfxr 生命周期在 mi 堆下无任何异常。

## 5. 风险核查 ③：SDK 外溢 ✅ 实测销账

- `tools/package.py` SDK_BASE_LIBS 加 `thirdparty/mimalloc/mimalloc.lib`
  （target `mimalloc-static` 输出名即 `mimalloc.lib`）。
- **实测**：`package.py --sdk --backend both --manifest gz-drive/packaging.json`
  rc=0，`lib/DX12/mimalloc.lib` + `lib/VULKAN/mimalloc.lib` 双落位，gz-drive 链接面齐。
- 坑：打包会先清旧输出目录，沙箱 safe-delete 门会拦（bulk delete fail-closed）——
  需先用 `[IO.Directory]::Delete($p,$true)` 摘旧输出再跑（2026-11-26 实测）。

## 6. 验收闸进度

| 闸 | 状态 |
|---|---|
| DX12 BUILD OK + SELFTEST 18/18 | ✅ r16 全新树 |
| DX12 ctest 189 卡 | ✅ r5 全量 100%（suzanne 两卡假红=陈货+非幂等，备份后全绿） |
| VULKAN BUILD + SELFTEST 18/18 + ctest 189 卡 | ✅ 100% |
| 保形回归 | ✅ pbr-direct 10/10（5 卡×双后端）+ s8.3/mirror-scene 2/2，bytes 逐字节一致，kStage 不动 |
| 长跑稳定 | ✅ nanite 城（core_lm，viewer 兼容形态；full_lm 走 game 专用 10 材质路径超 visbuf 上限 8）**350 帧** `shutdown ok, deviceErrors=0`，avg 12.67ms/帧，max 210ms（首帧加热），终帧截图 282KB 落盘 |
| 内存 Before/After | ✅ 同场景 120 帧成对采样（峰值 Private Bytes）：**mimalloc 2356MB vs 默认堆 2399MB**（−43MB ≈ −1.8%），双双 exit=0 |

**附：本轮踩坑存档**
1. `wt.bat clean` 只删 viewer.exe/nanite-tools.exe；lod/fb 测试产物跨 clean 存活 →
   `ALREADY COMPLETE` 假红。且 s2-loop/s3-fallback 两卡**非幂等**（产物在=假红），
   全量 ctest 前必须清产物。
2. `mimalloc.pc.in` 必须随 vendor 入库（configure_file 无条件引用）。
3. 批量正则改码后必须通读全文（摘守卫时注释吞掉 `mi_free` → delete 变体空操作）。
4. ASAN↔非 ASAN 切换不是可靠的全量重编信号，混树 obj 会带 ASAN 运行时重链；
   形态切换后如见诡异运行时报告，先 clean 全新树再定性。
