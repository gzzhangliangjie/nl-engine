# M-EFF1 · 资产热重载 + Shader 热更（落码计划）

> 状态：落码中（2026-11-27 开工）。范围已拍板 = A 全量（场景 json + png + ktx2 + rml，
> .nmesh 排除）+ shader 热更 + 增量编译两洞。**热更口径（2026-11-27 用户定）：
> 真热更 = 增量依赖追踪 + 原位 GPU 资源替换，改了什么换什么，不推倒重来、不重启进程。**
> **增补拍板（2026-11-29 用户「A B 补充一下」）**：三处参考实读（Carrot `.meta.json` 源监听+重编命令行 /
> bevy notify watcher+依赖图精确失效 / UE `RecompileShadersOnSave`+源哈希逐 shader 判定；反面教材 =
> Carrot `system()` 同步重编卡帧与静默失败）后，并入两项：**EFF1.6 = hotwatch 扩听 .slang 源文件 +
> worker 线程直调 slangc，「保存即生效」单步（原两步：保存→slangc/增量构建→热更）**、
> **EFF1.7 = 热更失败信息进 console 环形日志**。EFF1.6 排 EFF1 验收后增量；EFF1.7 可随验收轮顺带。

---

## 1. 参考方案（2026-11-27 检索定稿）

| 方案 | 取什么 |
|---|---|
| **slangpy**（shader-slang 官方生态）Hot Reload System | 双件套分工：`FileSystemWatcher`（Windows/macOS = **mtime 轮询** 100ms + 可配置延迟去抖，默认 1000ms；Linux 才 inotify）+ `HotReload` 协调器。本仓 watcher 结构对齐它 |
| **w-slang**（Rust/wgpu） | **编译/校验失败时保留旧 pipeline**（铁律，直接吸收） |
| **DX12Render**（mathijs727） | 同 DX12 + 同 visibility buffer 链的 C++ 热重载参考 |
| Odin+Slang gist / island | 「变化 → 重编译 → 重建受影响 pipeline」极简骨架佐证 |

共性结构：`文件变化 → 监听(轮询+去抖) → 重读/重编 → 失败保旧 / 成功 → 只重建受影响 PSO`。

## 2. 本仓映射（架构定稿）

```
core/hotwatch（Watcher）          ← mtime 轮询 + quiet 去抖，主循环 tick，零线程零图形
Renderer facade（renderer.cpp）   ← watcher 持有 + kArtifacts 字节码注册 + 事件分发
Scene（scene.cpp，双后端共用）    ← HotReload 协调器：shader 账本 + PSO 依赖注册表 + 失败保旧
viewer（--hot-reload，默认关）    ← enableHotReload(scenePath) + 每帧 tick + Scene 事件回调重载 World
```

- PSO 物理约束（NVRHI）：pipeline 创建时固化 shader → shader 变了 PSO 必须重建，
  但**重建范围 = 引用了该 shader 的 PSO**（依赖注册表），其余 100+ PSO 不动。
- 失败保旧顺序：读 blob 失败/创建 shader 失败 → 不动任何槽位；shader 新建成功 →
  覆盖成员槽位 → 逐个 rebuild 依赖 PSO，某 PSO 失败只 log（其槽位保持旧 handle）。

## 3. 分步清单

| 步 | 内容 | 状态 |
|---|---|---|
| EFF1.0 | core hotwatch（add/tick/去抖/selfTest）+ CMake 登记 + viewer `--hot-reload` 旗标 + Renderer wire（注册+tick）+ selftest 挂账 | **过闸**：DX12/VULKAN BUILD OK + SELFTEST 19/19 |
| EFF1.1 | Scene shader 账本（HotShaderEntry：file stem ↔ shader 槽位 + PSO 依赖地址表）+ hotReloadShader 失败保旧 + 双后端虚转发；首批 12 shader/10 PSO（scene 主链、sky_bg、outline、visbuf 四入口、material 三入口） | **过闸**：双后端 BUILD OK + SELFTEST 19/19 |
| EFF1.2 | 纹理热更：粒子贴图（重跑 ensureTexture，CPU 缓存+pendingUpload 原位替换）+ compare 参考图（重跑 loadCompareImage + compareSet_ 置 null 懒建重建）；efx 目录 png 全注册 + addHotWatchTexture 追加口 | **过闸**：双后端 BUILD OK + SELFTEST 19/19 |
| EFF1.3 | 场景 json：renderer Scene 事件置 dirty → viewer runScene 帧边界 consumeHotSceneReload → reloadWorldFromJson（deserialise 内部校验+清空重建；校验失败发生在清空前=保旧）→ rebuildLightsFromWorld + rebuildSceneObjects 现成通道。traffic-city 场景提示重启（挂账） | 落码完成，构建验证中 |
| EFF1.4 | rml 热重载扩全文档：DocRec 补 `src` 字段（loadDocument 入参原样）+ 热重载块循环化（全 documents mtime 比对，重建走 loadDocument(rec.src) 同通道；demoDocHandle 特判更新，其余 handle tombstone 失效安全） | 落码完成，VULKAN 构建验证中（DX12 补轮） |
| EFF1.5 | 增量编译两洞。**洞①已消解**（核实 `add_dependencies(viewer nl_shaders)` 仅保证顺序，字节码非链接依赖——改 .slang 本就不触发 exe 重链；运行期字节码变化已被 EFF1.0 watcher 热更覆盖）。**洞②落码**：`wt.bat <track> cleanobjs DX12\|VULKAN`（只删 \*.obj 保留 CMake 配置状态，布局类头改动后全量重编零重新 configure） | 落码完成 |
| 验收 | 默认关零像素（PNG bytes 基线不变）；开启后改 .slang→增量构建→热更生效（log + 画面）；双后端 BUILD+ctest 全绿；长跑稳定 | **✅ 2026-12-01**（tag `efficiency-m1`：总闸 1454 串行复跑 12/12 散点全绿零真回归 + ctest 192/192×2 + sky_bg 正向热更双后端 log+画面 + 失败保旧 + 多轮长跑 deviceErrors=0；详 MILESTONES EFF1 验收收尾节。挂账：probe/normal 模式 sky_bg 账本缺口、watcher 对缺文件无事件、EFF1.6/1.7 待落码） |
| EFF1.6（增补 A，2026-11-29） | hotwatch 扩听 `.slang` **源文件** → 变化后 **worker 线程直调便携 slangc**（不用 Carrot `system()` 卡帧式）出字节码 → 走既有 HotShaderEntry 账本热更。三个落码要点：① **编译参数必须与构建链逐字对齐**（DXIL 与 SPIR-V 两套，VK 侧 `-fvk-*-shift` 四参数在 CMakeLists.txt:927——参数漂移 = 运行期产物与构建期不一致，落码时以产物哈希与构建期一致做 selftest 锚）；② **双通道去重**：源驱动成功后同 stem 短窗口抑制字节码 watcher 重复触发（watcher 是 mtime 轮询，直调 slangc 更新产物后两通道都会看到变化），或统一源驱动，按去抖窗口实测定；③ 失败保旧沿用既有铁律 + stderr 回传 | **✅ 2026-12-02 落码+验收**（tag `efficiency-m2`）：参数表单一事实源 = CMake configure_file 生成（每后端 build 树一份，`renderer/gen/slang_compile_table.h.in`）——「逐字对齐」机械保证而非手工拷贝；worker 线程直调便携 slangc（CREATE_NO_WINDOW + stderr 回传 + 产物 mtime 新鲜度闸）；`NL_SLANGC_PATH` 覆写旗标（负向验收口）。验收双后端通过：正向改源 → `hot compile ok: sky_bg` + vsskybg/psskybg 双产物 reload；负向 `NL_SLANGC_PATH` 指空 → 显式报错 + 保旧。备注：①去重抑制窗 2.5s 在 drain 才生效——编译中字节码通道先触发一次幂等 reload，无害；②init 期间无帧 tick 不跑（真实交互帧循环常驻不受影响）。 |
| EFF1.7（增补 B，2026-11-29） | hotReloadShader / hotReloadTexture / PSO rebuild 失败的 outError 经 Console 既有内建通道（`echo` 或等价）落环形日志——M-C1 滚动区直接消费，热更失败从「翻日志」变「画面里直接看到」（Carrot 静默失败反面教材的对立面；UE `r.ShaderDevelopmentMode` 全量警告口径的低配版） | **✅ 2026-12-02 落码**（随 EFF1.6 同轮）：core Console 新增 public `pushLog(Severity, text)`（「echo 或等价」的等价通道——exec("echo") 依赖 viewer 注册面，无头工具不可依赖）；renderer hotReloadTick 三处失败出口（shader/texture reload + worker compile fail）统一推 `[hot] ...` 行进环形日志，M-C1 滚动区按级别配色消费。 |

## 3.1 实测踩坑（EFF1.0~1.3）

- viewer `parseArgs` 各 else-if 链已顶 MSVC **C1061 块嵌套上限**，链内 +1 行即爆——
  新旗标按仓库惯例走独立预扫环（`--ktx2` 同款）。
- NVRHI `RefCountPtr` 重载 `T** operator&()`（ComPtr 风格）：`&handle` 拿到的是底层
  接口二级指针——对象地址一律 `std::addressof`。
- `initScene` 已有 M-SC7 可重入闸（开头 `shutdownEcsScene()`）——loadEcsScene 重跑即
  全场景重建，无需专用 rebuild 闭包。
- viewer 已有 M-SC7/M-E9 帧边界 rebuild 通道（rebuildLightsFromWorld + rebuildSceneObjects：
  重收集 + interp 重置 + loadEcsScene + 当帧上屏）——EFF1.3 直接复用。
- `World::deserialise` 内部 = 结构校验 + 清空重建；version/nextID 校验失败发生在清空
  **之前** = 保旧成功。已知限制：语义错中途失败 = 半新（log 显式报错）。
- png/ktx2 独立文件加载点全仓仅 2 处（粒子贴图 + compare 参考图）；glb 内嵌贴图 /
  sprite builtin atlas 不走文件，不在监听面。
- **world_cache.slang E39001 历史遗留**（2026-11-27 全新 VULKAN 树全量编译首次暴露）：
  `g_checksumsW`(u0, fill set) 与 `g_hdrOut`(u0, viz set) 分属不同 entry point，DXIL
  编译不查跨入口 overlap——DX12 从未报错；旧 VULKAN 树靠 slang 增量缓存跳过该文件。
  全新树无缓存 → slang SPIR-V 全局 binding 校验报 E39001 overlap。修复：g_hdrOut 改
  register(u6)（u0~u5 被 fill/decay/update/blend 占用）+ scene.cpp viz layout/set
  UAV(0)→UAV(6) 双端同步。教训：**同 .slang 多入口复用 register 号是 Vulkan 隐雷**，
  slang 增量缓存会让它潜伏到下一次全量烘焙。
- 遗留后台构建链会以孤儿进程存活（bash 包装死、cmd/nmake 子链活）——重启构建前先
  `Get-Process nmake,cmake` 清点，双链并行同树会文件锁竞争 + 结果互相污染。


## 4. 已核实事实（落码依据）

- shader 加载：构建期 slangc → `paths::shaderDir()/model.vs.dxil` 等；运行期
  `readFileBytes` + `device->createShader`。scene.cpp 里 **128 个** create*Pipeline 点。
- pulling 链 shader 加载已是 lambda 模式（`loadVisShader`/`loadMatShader`，
  scene.cpp:2058/2330）——热更账本复用同形态（artifact, type, outHandle）。
- 城市主力链 shader 名单：`model.vsscene/pscene/psceneblend`（scene forward）、
  `model.vsshadow/psshadow`、`visbuf.vsvisraster/psvisraster/vsvisviz/psvisviz`、
  `material.psresolve`(+gtao 变体)、present 链（rt.vsrtpresent / tonemap / bloom / blit，文件名待 EFF1.1 落码时核实）。
- RmlUi 热重载已存在（`rmlui_backend.cpp:761` 每帧 mtime 驱动 demo 文档，
  loadDocument 同通道重建 + tombstone 失效安全）；EFF1.4 只扩全文档。
- `--ktx2` 单图链（Scene::loadKtx2Image）为比较参考图，不在常规热更面；
  常规纹理面 = model 链 baseColor/MR + scene 材质链 matBaseColor_[g]/matMR_[g]。
