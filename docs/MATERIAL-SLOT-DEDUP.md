# MATERIAL-SLOT-DEDUP.md — 材质贴图槽去重（SLOT-1）

> **条目号**：SLOT-1　**状态**：已落码（构建绿；干净树像素复验待做）　**登记**：2026-12-11
> **归属**：M-EXT1 收尾（引擎材质基建）
> **一句话**：模型材质的贴图纹理与 bindless 描述符槽改为「按内容 / 按纹理共享」，
> 每 prim 每字段不再各建一张纹理、各占一格；新增扩展的 per-prim 槽位边际成本降到 0。
>
> **相关台账**：跨后端像素差异见 `docs/BACKEND-PARITY-LEDGER.md`（另一问题，勿混记）；
> 官方口径差异见 `docs/EXT1-ANISOTROPY-DIFFS.md`（本条目在其 §7.6 有摘要指针）。

---

## 1. 问题（为什么必须做）

旧实现（M-RF5 起）为**每个 prim × 每个贴图字段**各建一张纹理：

- 无贴图字段也建一张 1×1 dummy（白 / flat normal / 黑 / aniso 默认 / thickness 等）；
- 每个字段再各占一个 bindless 描述符槽（`kModelBindlessSlots = 1024`）。

后果：

| 项 | 旧口径 | 说明 |
|---|---|---|
| 3 prim 资产的槽数 | 3 × 13 = **39 槽** | 真实贴图通常只有 4~6 张 |
| 每加一种「每 prim 贴图」扩展 | 上限 = `1024 / (13 + n)` 个 prim | n 每 +1，prim 上限继续下降（13 → 78 prim、14 → 73 prim…） |
| 显存 | 每 prim 重复持有一份同内容纹理 | 同 image / 同默认值被重复创建 |
| 语义 | 「扩展一个新材质特性」会线性吃掉全场景可用 prim 数 | 与「参数扩展、一条管线」的路线冲突 |

> 结论：这不是「当前资产放得下」的问题，而是**每加一个材质扩展都要向全场景收税**的扩展性问题。

## 2. 三处参考怎么做（2026-12-11 实读）

| 工程 | 机制 | 原文位置 |
|---|---|---|
| **Carrot**（Vulkan） | `MaterialData` 每 material 一行，贴图字段只存 **uint32 slot 索引**；未用槽写全局默认纹理的 slot（白/黑/flatNormal 各建一次）；描述符是一个 1024 元素 sampling 数组；释放时只回写单格 | `MaterialSystem.h:22-32`、`MaterialSystem.cpp:137-148`、`:250-308`、`:171-215`、`:29-54` |
| **bevy** | bindless slab 中**每个 material 占一格**，空 binding 用全局 `fallback_buffers`；纹理兜底是全局单例 `FallbackImage`（按维度/格式各一张）；meshlet 每 instance 只存一个 `material_bind_group_slot`，无材质用 dummy binding id | `bevy_render/src/material_bind_groups.rs:1-3, ~118-140`、`texture/fallback_image.rs:23-230`、`bevy_pbr/src/meshlet/visibility_buffer_resolve.wesl:95`、`instance_manager.rs:129` |
| **UE 5.8**（Nanite） | per-material 数据只打包 bin 号（`FNaniteMaterialSlot`，4×u32）；着色走 bindless `MaterialUB`；未用贴图用全局 `GSystemTextures.WhiteDummy/BlackDummy` | `Nanite/NaniteMaterials.h:15-47`、`NaniteMaterialsSceneExtension.cpp:619-771`、`NaniteCullRaster.cpp:3316-3318`、`DistanceFieldLightingPost.cpp:234` |

**共同点**：参数里只存索引；未用槽指向全局共享默认资源；**没有任何一家按 prim×槽建 dummy**。

## 3. 方案（两层，均在既有 bindless 表内部）

约束：不新增机制、不改 `ModelMaterial` 布局（272B 冻结）、不改 shader 消费方式
（shader 仍读 `ModelMaterial.texXxx` 的绝对句柄）。只改 CPU 侧的「谁建纹理、谁占槽」。

### 3.1 纹理对象按内容去重

- key = `尺寸 + mip 数 + sRGB 滤波语义 + level0 字节`（64-bit FNV-1a）。
- 同一 key 只建一张 `nvrhi::Texture`；全部 prim 复用同一句柄。
- 无贴图的字段天然同 key：白 / flat normal / aniso 默认 / thickness 等**各只剩一张全局纹理**。
- 实现：`renderer/src/scene_material.cpp` 的 `texContentKey()` / `encSrgb8()` / `encLin8()` 与
  `initModelMaterials()` 内的 `texByContent` + `acquireTex()`。

### 3.2 bindless 槽按纹理共享分配

- `buildModelMaterialTable()` 内维护 `slotByTex`（`ITexture* → slot`）；
- 首次见到某纹理才 `writeDescriptorTable` 分配新槽，后续 prim/字段直接复用槽号；
- `ModelMaterial.texXxx = modelBindlessBase_ + slot`（共享槽号，语义不变）；
- 溢出检查移到唯一槽分配处；另加逐字段 null 纹理检查（不静默错渲）。
- 实现：`renderer/src/scene_material.cpp` 的 `buildModelMaterialTable()`；
  `kModelBindlessSlots` 注释同步改为「去重后的唯一槽数上界」（`renderer/src/scene.hpp`）。

### 3.3 为什么选内容 hash 而不是「glTF image 索引」

`PrimitiveMesh` 只保留解码后的 RGBA（`core/include/nl/core/mesh_io.hpp:75-135`），
loader 对每个 prim 各自 `toRGBA8(model.images[index])`，**没有把 image 索引带出来**。
用内容 hash：

- 不改 core 头（避免全量重编与布局变动）；
- 能覆盖「同一图被不同 image 索引引用」「不同文件但字节相同」两种重复；
- 冲突风险 1/2^64，可忽略。

## 4. 效果与扩展性

| 指标 | 旧 | 新 |
|---|---|---|
| 槽位分配 | `prim × 字段` | 唯一纹理数（dummy 全局各一张） |
| 3 prim × 13 字段 | 39 槽 | 唯一贴图 + ~6 张默认纹理 |
| 新增扩展字段的 per-prim 成本 | 每 prim +1 槽（无贴图也 +1） | **0 槽（无贴图，指向共享 dummy）**；有贴图 = 该 prim 新增的唯一贴图数 |
| prim 上限 | `1024/(13+n)` 线性下降 | 与 prim 数解耦 |

实测日志（`[nl:info|renderer]`）：

```
model textures: prims=2 logical fields=26 -> unique texture objects=11
model material: prims=2 fields=26 -> bindless slots=11 (cap 1024)
```

即 2 prim 资产从 26 槽降到 **11 槽**（-58%）。

## 5. 当前状态

| 项 | 状态 |
|---|---|
| 代码 | 已落（`scene_material.cpp` + `scene.hpp` 注释） |
| 双后端构建 | DX12 / VULKAN 均 `rc=0`，selftest 29/29（2026-12-11 17:41） |
| 像素复验 | **未完成**：本轮同树存在另一会话的未提交 shader/postfx 改动（`env.slang` / `pbr_shade.slangh` / `scene.cpp` / `scene_postfx.cpp` / `rt.slang` / `viewer_mode_normal.cpp`，17:28~17:32），基线卡 FAIL 表现为**背景/全局亮度漂移**（如角落 113→135），不能归因于本改动。需在干净树重跑 `ref-m0/iridescencesuzanne`、`ibl-done/toycar-gltf`、`cs-calib/k3-white-const-env` |
| 文档 | 本文件（独立条目）+ `EXT1-ANISOTROPY-DIFFS.md §7.6` 摘要指针 |

## 6. 已知边界与后续待办

1. **上传仍按 prim 重复**：共享纹理会被多个 prim 各上传一次（字节相同）。正确但浪费；
   后续可在上传循环加 `uploaded` 集合跳过重复（小改动，收益仅加载期）。
2. **debugName 取首个创建者**：共享纹理的名字是第一个 prim 的名字，调试时注意。
3. **多模型重入**：`buildModelMaterialTable` 目前每次调用从 slot 0 重新分配；
   若将来同 Scene 需要并存多个模型的材质表，需改为「每模型独立 slot 基址」或全局分配器。
4. **默认纹理仍按语义各一张**（白 / flat normal / 黑 / aniso 默认 / thickness / irid 等）；
   进一步可把「无贴图」改为 shader 开关位、连 dummy 采样都省掉，但属另一层优化，不在本条。
5. **收口遗留**：干净树复验 + 回归 + `MILESTONES.md` 台账条目（M-EXT1 收口时补）。
