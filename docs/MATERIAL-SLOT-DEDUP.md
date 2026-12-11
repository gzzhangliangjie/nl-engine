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
| 代码 | 已落（`scene_material.cpp` + `scene.hpp` 注释）。两层去重 + 上传按句柄去重（§6.1）；`scene_material.cpp` 头部注释的条目号由误写的 `BP-1` 修正为 `SLOT-1`（分账不混记）。 |
| 三处对照（2026-12-11 实读） | Carrot `MaterialSystem.cpp:137-148`、`bevy material_bind_groups.rs:2082-2175`、`UE NaniteMaterials.h:15-46` 均"参数存 slot 索引 + 未用指向全局默认纹理"，与本条目两层去重同构；bevy 的 `resource_to_slot`+`ref_count` 是"按纹理共享槽"的完整权威实现。 |
| 双后端构建 | DX12 / VULKAN 均 `rc=0`，selftest 29/29（2026-12-11 17:41；上传去重落码后 18:48 双后端复检均 `BUILD OK` + `SELFTEST PASS (29/29)`，日志 `build/slot1-dedup-{dx12,vulkan}.log`，锚 `.workbuddy/bg-last.log`） |
| 收口闸（2026-12-11 19:40 终态） | 双后端编译 `BUILD OK` + selftest 29/29 ✓；ctest DX12/VULKAN 各 **195/195 rc=0** ✓；对齐闸 strict **749 OK / 0 违规** ✓；回归 `ref-m0` 26/26、`cs-calib` 6/6、`ibl-done` 6/6、`s8.4` 2/2、`ft-m2` 16/16 **ALL GREEN** ✓。里程碑 annotated tag **`ext1-m0`** 已打并推送（见 §6.5 / `MILESTONES.md` M-EXT1 收口栏）。 |
| 像素复验（FAIL 归因与收口） | 18:55 首轮回归三类 FAIL **全部非本改动引起**：① `ref-m0` rc=2 = 对齐闸预检拒跑（两卡欠 `--sun 0`/alignment 记录），根本没进像素比对；② `cs-calib` 初跑缺 `PIL`（环境），装 Pillow 13.0.0 后暴露真实漂移；③ `ibl-done` 全局亮度漂移。共同根因：基线 mtime `12-04 18:39`，TM0 色调映射归位（commit `95995f2b` 12-11 17:46）使基线过期。后续已按对齐纪律立靶重对两卡、修资产灯被 `--sun 0` 误关的 bug，并重拍 `cs-calib` / `ibl-done` 基线，全部转绿。`ft-m2` 14 条 FAIL 同源（基线同为 `12-04 18:39`，当前输出整体变亮；同参 `ft-m2/ibl-on` 与已绿 `ibl-done/toycar-gltf` 两后端逐字节一致，`water-off` 与 `water-nowater` 仍逐字节相同），19:40 用 `tools/gen_card_baselines.py ft-m2` 重拍 14 张基线后 `--only ft-m2` **16/16 ALL GREEN**（15 bytes + 1 near ±1 噪声）。日志 `build/slot1-ftm2-{rebase,verify}.log`。 |
| **A/B 实证（19:01，零像素影响坐实）** | 经典 A/B：父版本 `57dd3651`（含 TM0、无上传去重）vs 当前 `f2befe72`（含去重），各自编译 DX12（exe md5 `d97b7b78...` vs `8d360b41...`，确认两版不同），跑同一张卡 `cs-calib/k3-white-const-env`：两版 PNG **各 34073 字节、逐字节 identical=True**，回归 FAIL 数值也完全相同（509893 像素 / maxDelta 23）。**证明上传去重对像素零影响**，所有 FAIL 与去重无关。TM0 后相关基线（ref-m0 两张活基准 / cs-calib / ibl-done / ft-m2）均已重拍/重对并转绿。日志 `build/slot1-ab2-{parent,dedup}-*.log`，锚 `.workbuddy/bg-last.log`。 |
| 文档 | 本文件（独立条目）+ `EXT1-ANISOTROPY-DIFFS.md §7.6` 摘要指针 |

## 6. 已知边界与后续待办

1. **上传仍按 prim 重复**（2026-12-11 已落码）：共享纹理原先会被多个 prim 各上传一次
   （字节相同）。现 `initModelMaterials()` 上传循环按 `ITexture*` 维护 `uploadedTex` 集合，
   每个纹理句柄首次出现才上传整条 mip 链、后续复用句柄整条跳过。按句柄而非内容 hash
   判重（与 `buildModelMaterialTable` 的 `slotByTex` 同 key），成对字段（spec/specColor、
   occl/emissive、aniso/thickness、irid/iridThick）各自独立判重。幂等前提：`acquireTex`
   保证同内容→同句柄、同句柄 level0 字节→同 mip 链，故跳过零像素影响，收益仅加载期。
2. **debugName 取首个创建者**：共享纹理的名字是第一个 prim 的名字，调试时注意。
3. **多模型重入**：`buildModelMaterialTable` 目前每次调用从 slot 0 重新分配；
   若将来同 Scene 需要并存多个模型的材质表，需改为「每模型独立 slot 基址」或全局分配器。
4. **默认纹理仍按语义各一张**（白 / flat normal / 黑 / aniso 默认 / thickness / irid 等）；
   进一步可把「无贴图」改为 shader 开关位、连 dummy 采样都省掉，但属另一层优化，不在本条。
5. **收口遗留（2026-12-11 已销）**：干净树复验 + 回归 + `MILESTONES.md` 台账条目已在 M-EXT1 收口轮补齐；本条目随 `ext1-m0` annotated tag 收口。剩余 §6.3 / §6.4 属独立待办，不在本条冻结面内。
