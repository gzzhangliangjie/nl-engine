# #11 TEXCOORD_1 / MultiUVTest — 多套 UV 落码方案（2026-12-13）

> 差距清单 `EXT1-ANISOTROPY-DIFFS.md` §七 Tier3 #11：`TEXCOORD_1 | MultiUVTest | 未实现（mesh_io 只读 TEXCOORD_0）`。
> 本文是独立里程碑方案；落码须遵守 AGENTS 对齐纪律 + 开工闸。

## 一、还原对象四项（段零-0）

| 项 | 内容 |
|---|---|
| ① 效果名 | glTF 2.0 多套纹理坐标（TEXCOORD_n）—— 单 primitive 带 uv0/uv1，材质各贴图按 `texCoord` 选 UV 集 |
| ② 目标资产+区域 | `assets/models/MultiUVTest.glb`（官方 Sample Assets）：三个面灰/黄/蓝，各带一个 glTF logo。baseColor 走 `TEXCOORD_0`，emissive（logo）走 `TEXCOORD_1` |
| ③ 官方基准 | 静态靶 `assets/baseline_refs/gltf-sample-assets/MultiUVTest/screenshot.png`（三面斜机位、各带 logo）；活基准 `tools/align-ref/khronos-multiuv-960x540.json`（正面 yaw=0/pitch=0、distance 4.1815、fov45、neutral、ACES Hill、稳态 True）。源码快照 `E:/UE_STUDY_2026/gtsr-ref` HEAD |
| ④ 入口命令 | `example/ref-m0/cmp.bat` 的 pbr 对比骨架（`--frames 8 --no-hud --cull back --shading pbr --tonemap aces --env-rot 90 --sun 0 --env neutral_lowres.hdr`）；机位见 §五 |

## 二、用户拍板（2026-12-13）

1. **顶点禁动解除**：用户「要就加」——明确解除 2026-12-04/05「顶点结构禁动」拍板（`EXT1-ANISOTROPY-DIFFS.md` D9），本效果允许给顶点加第二套 UV。
2. **落码形态 = 参考成熟方案，不自己瞎搞**：照 glTF 官方 viewer（gtsr-ref HEAD）标准做法实现——TEXCOORD_n attribute 读取 + 材质 `texCoord` 字段按贴图选 UV 集。不走「只修 emissive 用 uv1」的偷懒捷径，也不发明新机制。
3. **镜头自己加**：官方斜机位活基准抓不到（viewer 页面初始化 `canvas 300×150` 抖动，3 次含原始命令对照都失败，发生在 orbit 拖拽之前，与改动无关），按官方 orbit 公式自己算斜机位，配方静态三面图做定性验收。**豁免段零-C「相机从活 App 读实参」**——仅限本效果的多面对比角度；正面活基准仍用于像素对齐。

## 三、官方成熟方案（段一全量读，gtsr-ref HEAD）

权威源码：`source/gltf/primitive.js`、`source/gltf/material.js`、`source/shaders/*`、`source/gltf/user_camera.js`。

| 环节 | 官方口径（原文） | 我方等价落地（固定结构约束） |
|---|---|---|
| attribute 收集 | `collect("TEXCOORD")` 正则 `^TEXCOORD_(\d+)$`，升序排序 | mesh_io 读 `TEXCOORD_0` / `TEXCOORD_1` 两个 accessor（固定 2 套，见下） |
| slot 映射 | `assign(indices, limit, ...)`：按升序映射到连续 slot，`slots.set(index, position)`；glTF 2.0 要求从 0 连续，故 slot=n | 固定 slot 0↔TEXCOORD_0、slot 1↔TEXCOORD_1；2.0 资产即 slot=n，语义一致 |
| 数组大小 | `TEXCOORD_ARRAY_SIZE max(1, texCoordSlots.size)`，材质引用缺失集回退第一套 + console.warn | 顶点固定带 2 套；材质 `texCoord>1` 或缺 TEXCOORD_1 时回退 uv0（保白模/旧资产零漂） |
| 材质字段 | `textureInfo.texCoord`（`material.js:176`），缺省 0 | `MaterialParams` 加各贴图 `texCoord` 字段（缺省 0），mesh_io 解析 `uv.texCoord` |
| shader 采样 | varying 数组 `v_texcoord[slot]`，贴图按材质传的 slot 采样 | VSInput 加 `uv1 : TEXCOORD1`；VSOutput 传 uv0/uv1；PS 各贴图按 `texCoord` 选 uv0/uv1 |

**为何固定 2 套而非官方动态数组**：我方是固定 32B 顶点 + 一份 .slang 双后端，动态 varying 数组会引入 shader 变体/布局分叉，违反"一条管线、一份 .slang"不变量。取 `maxTexCoordSlots=2`（glTF 2.0 绝大多数资产最多 2 套；MultiUVTest 恰 2 套）是官方 `assign(..., limit, ...)` 在固定结构下的等价特化；超出 2 套的资产按官方 warn 口径回退并告警，不静默错。

## 实测证据（MultiUVTest.glb）

- 顶点两套 UV 独立 accessor，logo 走 `emissiveTexture.texCoord=1`，baseColor 走 `texCoord=0`。
- uv1 无法从 uv0 派生：identity/flipv/fliph/swap/neg 全部 maxerr 0.75~1.0（六面各自映射）→ 必须读 TEXCOORD_1 顶点属性。
- 官方相机 orbit 映射：`orbit(x,y) → rotAroundY += -x/180, rotAroundX += -y/180`（弧度）。

## 落码面（4 处结构 + 双后端）

| # | 文件 | 改动 |
|---|---|---|
| 1 | `renderer/src/scene.hpp` `SceneVertex` / `core/include/nl/core/mesh_io.hpp` `MeshVertex` | 32B→40B：加 `u1,v1`（TEXCOORD_1），2 处 static_assert 改 40 |
| 2 | `core/src/mesh_io.cpp` | 读 `TEXCOORD_1`（缺则补 0 = uv0）；材质 `texCoord` 字段解析（baseColor/MR/normal/occlusion/emissive/aniso/thickness/...） |
| 3 | `renderer/shaders/model.slang` | VSInput 加 `TEXCOORD1` varying；PS 各贴图采样按材质 `texCoord` 选 uv0/uv1；ViewState/instance 路径同步 |
| 4 | nanite vertex pool | `g_vertexPool` 8→10 floats/顶点（pos/normal/uv0/uv1），meshlet 打包同步 |
| 5 | 顶点布局注册点（`scene_material.cpp` / `scene_meshlet.cpp`） | 加 `TEXCOORD1` attribute（offset 32），stride 40 |

## 验收（用户拍板口径）

- **镜头**：自己按官方 orbit 公式加斜机位（不纠结活基准抓取失败）；用官方静态三面图 `assets/baseline_refs/gltf-sample-assets/MultiUVTest/screenshot.png` 当定性靶（用户豁免段零-C，仅本卡）。
- **落码**：照官方标准完整实现（TEXCOORD_n attribute + 材质 texCoord 按贴图选 UV），不偷懒只修 emissive。
- 双后端全量重编 + selftest 绿 + MultiUVTest 斜机位出图：三面 logo 位置对、无错位/缺失。
- 全量回归基线重拍（顶点结构变了，旧基线失效）。

## 落码实况（2026-12-13）

- shader 5 关键入口（model.ps/vs/vscull/vscluster/pscluster）uniformity 双 target PASS（0 编译错误）。
- **.nmesh 磁盘格式坑**：`meshlet_io.hpp:229` 另有 `static_assert(sizeof(MeshVertex)==32)` 隐藏点（已改 40）；磁盘顶点保持 legacy 32B（`LegacyMeshVertex` + 4 处逐顶点转换），否则 113 个既有 .nmesh 全错位。带 uv1 的资产走 glTF 直接路径不经 .nmesh。
- `texCoordBits` 落 ModelMaterial 原 pad0（288B 布局不变，CPU/GPU 同构）；13 张贴图 1bit 选集，位序见 pbr_shade.slangh UVBIT_*，与 mesh_io.cpp 枚举逐位一致。
- 斜机位 cam-direct（官方 orbit 公式，dx=115/dy=-55 → yaw≈-36.6°/pitch≈17.5°）：`-2.377971994,1.257904166,3.201283974,0,0,0,45`。
- 双后端全量构建 + selftest 29/29 PASS、ctest DX/VK 各 195/195（rc=0）。
- **作废（2026-12-13 用户点名）**：此前用静态 `assets/baseline_refs/.../MultiUVTest/screenshot.png`（仓库另一套 env/镜头渲染）当颜色靶、自编 `--cam-direct` 斜机位 + `--env-rot 90 --sun 0` 出图（`multiuv-semfix-*.png`）并报"像素对齐通过"——**参数与官方网页活基准不同组，对比无效，结论作废**。静态图只可作定性旁证，不得当颜色/镜头靶。正确流程：官方 viewer 活基准（同机位、同 env、同 tonemap）→ dump 实参 → 我方按实参原样出图 → 对拍。对齐手册 line55 的 `environmentRotation=null ⇒ --env-rot 0` 是 **Babylon** 口径，Khronos 官方 `+Z = 90` 必须 `--env-rot 90`（详见 ALIGNMENT-PLAYBOOK line78+）。
- **uv1 漏拷坑（第一版构建后复查发现）**：`MeshVertex→SceneVertex/ClusterVertex` 的聚合初始化若只写 8 字段（漏 `u1,v1`），C++ 静默补零、编译与 static_assert 全绿但 uv1 恒 0 → logo 必错。共 4 处：`renderer/src/scene.cpp:1479`（MultiUVTest 主路径）、`scene_meshlet.cpp` 的 vertexPool inset / ClusterVertex / pb.vertices 三处；已全部补 `mv.uv1[0],mv.uv1[1]` 并重建。**教训：加顶点字段后必 grep 全仓 `mv.uv[0], mv.uv[1]` 聚合初始化点，不能只依赖 static_assert。**
- **渲染 rc=139 判别**：出图两次双后端都崩，dump 显示崩在 `features:` 打印后 → `createSwapChain()` 阶段（backend 设备初始化），非本次 shader/顶点/scene 改动路径；12-12 22:49~23:40 同类崩溃（相同阶段、不同 ASLR 地址）在 #11 开工前就存在。待重建后串行复验，若仍崩按环境抖动走（清 GPU 进程/串行单后端）。
- **ctest 大回归与根因（重要）**：首次 ctest 双后端各崩 22/14 个（DX12 nav 轨全 SegFault、VK s1/s2/s3 轨全 SegFault）。历史 `bg-eff-dx12-ctest5.log`/`bg-eff-vk-ctest.log` 证本轮前 189/189 全绿 → 真实回归。根因 = **陈旧 obj 混编**：DX12 树仅 302/944 obj 重编（642 个仍是 12-12），VK 树 s1/s2/s3 同类；MeshVertex 32→40B 后新旧 TU 结构体定义不一致（ODR）→ SegFault。修法 = 按 MEMORY「改布局类头必删 build 下 .obj 全量重编」，用 PowerShell 原生 `[IO.File]::Delete` 清空两棵树全部 obj（DX12 944 / VK 945），再全量重建。**教训：改顶点/布局类头后绝不能只靠 Ninja 增量，必须显式清 obj 全量重编；ctest 必须双后端都跑（失败集合互补，单侧会漏判）。**

- **同机位对齐后的两个真根因（2026-12-13 收口前修复）**：① env-rot 用错家族口径（Khronos `+Z=90` 误用 Babylon null→0），改 `--env-rot 90` 后 avgΔ 22.6→1.94；② **cube-atlas face 边界渗色竖线**：官方真 `samplerCube` 面内 bilinear+clamp，我方 atlas `SampleLevel` 跨界渗邻面 → 黄面贯穿竖线；修法 = 新增 `cube_atlas.slangh`（`sampleCubeAtlasClamped`，与 env.slang 同款 tex.Load 面内 clamp + mip trilinear），`pbr_shade.slangh:samplePrefilter` glTF 分支改走它，CMake `_CUBE_ATLAS_COMMON` 登记进 model DEPS。修复后黄面竖线消失（x=392 伪峰 +14 → 官方一致 +7）。
- **最终验证（clamp 修复后）**：双后端构建 rc=0 + selftest 29/29 + 114 artifacts；ctest DX/VK 各 **195/195**；同机位出图 `multiuv-clampfix-DX12.png`/`-VK.png`，DX vs 官方 avgΔ3.66、VK 双端 avgΔ0.00 / Δ>10=0。残余 419px（0.08%）集中 logo 边缘 AA（官方多重采样柔和、我方主 pass 无 MSAA 偏锐），属 AA 轨能力差非 #11 UV 链路或颜色口径。对比图 `multiuv-yellowface-fix-compare.png`（官方/修复前/修复后）、`multiuv-bluelogo-zoom.png`。

## 拍板记录

- 2026-12-13：用户"要就加"解除 2026-12-04「顶点结构禁动」拍板（触发条件 D9 满足）。
- 2026-12-13：用户拍板 ①镜头自己加（官方 orbit 公式）②落码参考成熟方案、不自己瞎搞 → 本方案照 glTF 官方 viewer 标准链路实现。
