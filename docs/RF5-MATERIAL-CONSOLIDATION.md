# M-RF5 材质参数与贴图收敛（2026-12-04 用户拍板立项）

> **起因**：M-EXT0（specular）暴露积弊——每加一个 glTF 扩展要改 5 处
> （mesh_io 字段 / batch 字段+srv / shader register / binding layout / shutdown 清单），
> specular 还因漏 shutdown 清单触发 VK 退出 0xC0000005。用户 2026-12-04 拍板
> **「先收敛，再落地新效果，不然积重难返」**，选定 **方案 A 全收敛 + 贴图统一**；
> 随后追加三条口径：①「考虑扩展性，不能走临时方案，后面又不够用」；
> ②「不要自己发明」；③「NVRHI 底层框架既然有就用上，不要纠结改编译链」。
>
> **本里程碑只做收敛，不引入任何新效果**。anisotropy（M-EXT1 #8）在本闸过后再落码。
> 收敛形态从三处参考代码的现成形态照抄，不自造抽象。

## 一、三处代码证据（段零实读）

| 来源 | 参数组织 | 贴图组织 | 结论 |
|---|---|---|---|
| bevy `pbr_types.wesl:3-30` `StandardMaterial` + `pbr_bindings.wesl:1-110` | **单一 struct**：base_color/emissive/anisotropy/clearcoat/thickness/flags… 全在一个结构 | 非 bindless 分支 = 固定槽 1~30 + `@if(PBR_*_TEXTURES_SUPPORTED)` define；**`@if(BINDLESS)` 分支** = `material_array: array<StandardMaterial>` + `material_indices: array<StandardMaterialBindings>`（material u32 + 各贴图/采样器 u32 句柄） | 直接抄 bevy BINDLESS 分支：参数单 struct + 贴图句柄表 |
| Carrot `MaterialSystem.h:24-38,104` | **单一 `MaterialData` struct**（baseColor/emissive/mr + 3 个 uint 贴图索引），进 SSBO | `MaxTextures = 1024` 大 descriptor array，uint 索引动态取（Vulkan descriptor indexing） | 句柄索引思路的现成先例，正是 NVRHI bindless 同款 |
| 本项目 `scene.hpp:102` `GPUMaterial` + `direct_shade.slangh:49` / `material.slang:178` | visbuf 链已有 SSBO 材质表 | `g_baseColorTex[8]` + `NonUniformResourceIndex(mat.baseColorSlot)` 固定槽数组 | 链内成熟先例，但**固定槽上限 8**，扩展性不足——本次升级为 bindless |
| UE（只读对照 `MaterialTemplate.ush:29`、`MaterialTexture.ush:28-60`） | 自动生成的 `Material.ush` uniform buffer | `FTexture2D` = Texture+Sampler+SamplerType 打包结构 | 工业终态，架构不照抄 |

历史约定：`AGENTS.md` 对齐纪律第 2 条（参数扩展、无 CLI 分叉）；
`SHADER-CONVENTIONS.md` §2.5/§2.7/§2.14（单一 BindingSet、shift b256/t0/s128/u384 set0、
slot 静态分配、空槽绑 1×1 dummy、NVRHI 拒空纹理）——**bindless 分支按新约定登记，见 §2.4**。

## 二、收敛形态（照抄 bevy BINDLESS 分支）

### 2.1 参数：model 链材质参数 → SSBO 单 struct

- 新增 `ModelMaterial`（CPU `mesh_io.hpp` + GPU `scene.hpp` 各一份，字段一一对应），
  收纳全部**逐 prim 材质因子**：baseColorFactor / mrFactor / clearcoat / sheen /
  specular / transmission / volume / emissive / occl / normalScale / doubleSided / flags。
- GPU 侧建成 `StructuredBuffer<ModelMaterial>`（bindless descriptor table 内一个 slot 或
  常规 t 槽，见 2.3），shader 按 `materialId` 索引——**与 bevy `material_array` 同形态**。
- `LightConstants` 收缩：`envP` 之后 9 槽（ccP/sheenP/tonemapP/emissiveP/iblChainP/
  specularP 等）移入 struct；保留前 5 槽（lightDir/lightColor/cameraPos/baseColorF/mrF）
  + 全局渲染参数（tonemap/env/iblChain 属**全局非逐 prim**，留 b1 不动）。
  `static_assert(sizeof(LightConstants))` 同步收缩。
- **边界**：只切 model 链。`direct.slang`/`material.slang`/`ssr.slang` 的 80B 短声明
  保持不动（它们只读前 5 槽，短声明合法），零波及。

### 2.2 贴图：每 prim 一套 BindingSet → bindless descriptor table + 句柄索引

照抄 bevy `StandardMaterialBindings`：材质因子 struct 里**每个贴图存一个 uint 句柄**
（descriptor index），shader 用该句柄从 descriptor table 动态取贴图。

- **NVRHI API**：`createBindlessLayout(BindlessLayoutDesc)` → `createDescriptorTable(layout)`
  → `resizeDescriptorTable(n)` → `writeDescriptorTable(table, BindingSetItem::Texture_SRV(slot, tex))`。
  DX12 走 `D3D12_ROOT_SIGNATURE_FLAG_*_HEAP_DIRECTLY_INDEXED`，VK 走
  `ePartiallyBound + eUpdateAfterBindPool`（immutable layout 不需 `VK_EXT_mutable_descriptor_type`）。
- **shader 写法**（slangc 2026.21 实测可编，见 §六探针）：
  `Texture2D tex = ResourceDescriptorHeap[handle]`（HLSL 2021）；
  SPIRV 自动产出 `__slang_resource_heap` runtime array + `OpAccessChain` 动态索引。
- **句柄分配**：一张常驻 descriptor table，`resizeDescriptorTable` 按材质贴图总数预留，
  每个唯一 `(texture, format, srgb?)` 写一个 slot，slot 号回填材质 struct 的贴图句柄字段。
  表内对象常驻（NVRHI 文档明确 descriptor table 不持有强引用、无自动 barrier），
  **sampler 仍是常规固定槽**（bindless 只放 SRV，sampler 走 set0/s128 的共享 s0~s3；
  NVRHI immutable layout 的 registerSpaces 只声明 SRV 空间，避免再加一张 MutableSampler 表）。
  **句柄结构 = descriptor index + sampler type（sRGB/linear/gray）**，照抄 UE
  `FTexture2D`（`MaterialTexture.ush:28-35`：`Texture + Sampler + SamplerType`）与
  bevy `SamplerType` 字段——不能只存裸 SRV 索引；采样后按语义过一遍
  （对应 UE `ProcessMaterialColorTextureLookup` / `ProcessMaterialLinearColorTextureLookup`
  / `ProcessMaterialGreyscaleTextureLookup`，`MaterialTexture.ush:130-175`，含 Vulkan
  灰度 sRGB 特判）。生命周期由 material system 统一管——集中释放，
  消灭"漏 shutdown 清单"这类坑。
- **空贴图**：写 1×1 白/法线/MR dummy 句柄（沿用现有 `ensureToonRampTexture` 及
  `getWhiteTexture` 系列），不写 None（NVRHI 拒空绑定）。
- 每 batch 不再各建 BindingSet → `rebuildModelBindingSets` 简化为单 set 重建。

### 2.3 槽位分配（binding layout）

- 常规 cbuffer/sampler 沿用 §2.5：`b 256 / t 0 / s 128 / u 384`，set 0，不新增偏移。
- **bindless descriptor table** 单独一个 layout：`layoutType=MutableSrvUavCbv`，
  **不得填 `registerSpaces`**（NVRHI `validation-device.cpp:1448-1454` 硬规则：Immutable
  必须有 registerSpaces、Mutable 必须没有）；`maxCapacity = kMaxBindlessSlots`
  （按资产贴图总数上界静态定，init 时 assert 对账）。
  DX12 NVRHI 自动开 `CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED` root flag，VK 由 NVRHI 分配
  descriptor set（spv 实测 `__slang_resource_heap` = Binding 2 / DescriptorSet 1，slangc 自动分配）。
  **注**：原文写「immutable + registerSpaces 指 SRV 空间」是错的——slangc 产出
  `ResourceDescriptorHeap`（Mutable 语义），Immutable 走不通；2026-12-04 实测纠正。
- `LightConstants` 收缩后 b1 保留全局参数；materialId 经材质 struct 索引，不新增 cbuffer。
- 每管线仍**恰好一个常规 BindingSet**（§2.7）+ 一个 bindless table（set1，新增约定）。

### 2.4 槽位约定文档更新（SHADER-CONVENTIONS.md）

- 新增 §bindless：model 链使用 descriptor table，shader 侧 `ResourceDescriptorHeap[]`；
  常规 shift 偏移不变；bindless 用 set1，不与 set0 的 b256/t0/s128/u384 冲突。
- 登记 `kMaxBindlessSlots` 与空槽 dummy 策略。

### 2.5 Vulkan device feature 前置（底层框架改动，用户明示不回避）

`renderer/src/backend_vulkan.cpp` device 创建链补：
- `deviceExts.push_back(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME)`（若物理设备支持）；
- pNext feature 链挂 `VkPhysicalDeviceDescriptorIndexingFeatures`，至少开
  `descriptorBindingSampledImageUpdateAfterBind`、`descriptorBindingPartiallyBound`、
  `runtimeDescriptorArray`（immutable bindless 只需这三项，不需 mutable descriptor type）。
- NVRHI `VulkanDeviceDesc` 对应标志按 `desc.deviceExtensions` 自动映射（已传，无需改）。

### 2.6 家族隔离与保形口径

- bevy 家族分支（`g_iblChainP.x>0.5`）延续 `f0Base` 先例：材质表改写只进 glTF 官方链，
  `.env` 参数集读原值，零影响。
- **默认材质 struct 全字段填恒等值**（与现有 specular 白兜底 `(1,1,1,1)` 同口径），
  保证无扩展资产逐字节保形。

## 三、冻结面（一行不碰）
- `example/` 在途 PNG（480+）、未跟踪资产/临时脚本。
- core 的 meshlet/nmesh 链、visbuf 材质表（`GPUMaterial`/t24..t40）、direct/material/ssr
  链的短声明与绑定。
- 顶点布局 `SceneVertex`(32B)/`ClusterVertex`(44B)——本次**不改顶点**（anisotropy 的
  TANGENT 属 M-EXT1，另案）。
- hud 两卡（kStage S8.4 基线过期，既定口径不计）。

## 四、验收标准清单（段三逐项打勾）
- [ ] 双后端（DX12/VULKAN）全量编译 rc=0 + selftest 29/29 + 108 artifacts
- [ ] `ref-m0` 26/26、`s8.3` 2/2 **bytes 逐字节零漂**（收敛不改任何现有像素）
- [ ] `pbr-direct` 3D 区 bytes 零漂；ToyCar 家族隔离双端 qual PASS
- [ ] bindless descriptor table 在 DX12/VK 双端同值（旧坑：多 set 静默读 NaN，本方案 set1 单表规避）
- [ ] 新增 GPU 对象全进 shutdown 清单（VK 退出无 0xC0000005）
- [ ] SHADER-CONVENTIONS.md bindless 槽位约定同步更新

## 五、落码顺序（每刀独立验收，失败即停）
1. **第一刀**：mesh_io 散落字段 → 单一 `MaterialParams` struct（纯搬移，零语义变化）
2. **第二刀**：Vulkan device bindless feature 前置 + NVRHI bindless table 基础设施
   （`createBindlessLayout`/`createDescriptorTable`/句柄分配/dummy/shutdown）
3. **第三刀**：GPU 材质表 SSBO（scene 侧）+ shader 改读材质表 + 家族隔离保形 + LightConstants 收缩
4. **验收闸**：双端编译 + selftest + 三卡回归零漂

## 六、段零探针记录（2026-12-04 实测，slot 分配与编译链的事实依据）
- slangc `2026.21`：`ResourceDescriptorHeap[3]` → HLSL 产物
  `Texture2D(ResourceDescriptorHeap[3U])`；SPIRV 产物 `#OpCapability RuntimeDescriptorArray`
  + `__slang_resource_heap`（Binding 2, DescriptorSet 1，`OpTypeRuntimeArray`）+ `OpAccessChain` 动态索引。
- warning `bindless space index unavailable`：仅 `-bindless-space-index` 参数未生效，
  slang 自动分配 set1/binding2，**不影响产物正确性**。
- NVRHI `createBindlessLayout` / `createDescriptorTable` / `writeDescriptorTable` 双端实现完整；
  VK immutable layout 用 `ePartiallyBound + eUpdateAfterBindPool`，
  不需 `VK_EXT_mutable_descriptor_type`；但需要 descriptor indexing feature（见 2.5）。
- 产物落点：`out/rf5-bindless-probe/`（probe.slang/.hlsl/.spv/.spvasm，本地证据不入库；2026-12-11 从 `.workbuddy/tmp` 迁入）。

## 七、开放风险（非待拍板，落码时用实测消解）
- **R1**：`kMaxBindlessSlots` 静态上限——按最大资产贴图总数算（当前 251 张 glb 内嵌图按
  实际去重后上界），init 对账 assert；若超上界则报错而非静默（不退化方案）。
- **R2**：NVRHI `StructuredBuffer` 在 model 链的 binding item 类型（`StructuredBuffer_SRV`），
  照 visbuf 链 `scene_shadow.cpp:1293` 先例落码。
- **R3**：materialId 传 shader 的通道——优先复用 b1 空闲槽（不新增 cbuffer），
  实测 b1 收缩后余量充足。
- **R4**：`VK_EXT_descriptor_indexing` 若某设备不支持 → 该设备拒绝 bindless 路径并明确报错，
  不静默回退到旧路径（避免双口径）；验证目标设备（本机 VK）先实测 `vkGetPhysicalDeviceFeatures2` 支持。

## 八、UE 经验吸收（只读对照，2026-12-04 实读）
不照搬 UE 材质图编译器（超出 RF5 范围），吸收三条已验证思想：
1. **统一 offset 分配**：UE `HLSLMaterialTranslator.cpp:3742-3889` 的 preshader 机制——
   每个 uniform 表达式带 `UniformOffset`，图编译器遍历时分配，统一写进生成的 `Material.ush`；
   加参数不动 CB 布局链。RF5 的 `ModelMaterial` 单 struct 是这一思想的最小落地；
   完整材质图编译器登记为长期方向。
2. **贴图按资源类型分表 + index 引用**：UE `MaterialShared.h:529-541` 按
   Standard2D/Cube/Array2D/… 分表，`FMaterialUniformExpressionTexture::GetTextureIndex()`
   （`MaterialUniformExpressions.h:103` 注释原文 "index in the full set of referenced textures
   for this material"）——与 bindless 句柄表同构，印证 §2.2 不是发明。
3. **采样语义随句柄走**：UE `FTexture2D = Texture+Sampler+SamplerType`
   （`MaterialTexture.ush:28-35`）+ `ProcessMaterial*TextureLookup`（:130-175，
   含 Vulkan 灰度 sRGB 特判）→ 我们的句柄含 sampler type、采样后按语义过滤，已写入 §2.2。

---

## 九、落码实况（2026-12-04 起）

### 9.1 第一刀（✅ 根因定位并解决；2026-12-04）
**结论**：`MaterialParams` struct 化 `PrimitiveMesh` 的代码本身**正确**。
初轮的确定性 0xC0000005 根因 = **增量构建的局部 ABI 混链**，不是 struct 化语义错误。

- 现象：初轮双端 build rc=0 + selftest 29/29，但所有渲染卡（`pbr-direct` 4/4、
  `s8.3`、`ref-m0` 13/13 双端）退出码 3221225477（0xC0000005）。
- 对照实验：回退 4 文件重编后 viewer RC=0；恢复第一刀后必崩。
- 探针分层定位：崩在 `loadGltfScene` → `visitNode` 的 `out.meshes.push_back(std::move(prim))`
  **之后**、`visitNode` 返回之前；所有 extract* 逐项通过。
- **误判纠正**：§9.1 旧版写「排除过期 obj（单树重链后新 exe 仍崩）」是错的。
  那次「单树重链」只重链 exe（1/1 Linking），**没有重编全部消费 TU**。
  `mesh_io.hpp` 被 10 个 TU 包含（`mesh_io.cpp` / `scene_material.cpp` /
  `scene.cpp` / `scene_meshlet.cpp` / `GeoLoad.cpp` / `viewer/pick.hpp` /
  `meshlet_io.hpp` / nav-tools / nanite-tools / material-graph-tools），
  改布局类头后 ninja 增量只重编了部分，新旧 `PrimitiveMesh` 布局混用 → 跨 TU
  按错误偏移读成员 → 访问冲突。独立复现程序（新编全线）RC=0 也印证此点。
- **解决**：删 304 个 DX12 产物触发 800 步全量重编；被 crashrpt 第三方库 OOM
  拖停在 `[773/800]`（与 M-RF5 无关、无 error 正文），但 10 个消费 TU 全部重编成功；
  单独补链 `viewer.exe` + 补编两个 stale 工具（nanite-tools / material-graph-tools），
  全 RC=0。
- **验证**（2026-12-04，`--only pbr-direct --backend dx12`）：5/5 用例正常跑完，
  0xC0000005 **消失**；bytes 4/4 逐字节保形（pbr/naive/textured/selftest 29/29）；
  唯一 FAIL = `hud` 卡 615 像素，差异为 HUD 首行标题文本从 S8.3（基线拍摄时的
  `kStage`）变为 S8.4（`renderer.cpp:38` 现值 `S8.4 colorspace linear scene color (M-CS3)`），
  **非本次改动回归**，属已知「kStage bump → --hud 卡重拍」事项。
- 当前态：`core/include/nl/core/mesh_io.hpp` 为继承形态
  `struct PrimitiveMesh : MaterialParams`（消费端 `prim.xxx` 语法不变）；
  其余 3 文件在基线态。**采用继承而非 §2.1 原计划的嵌套 `MaterialParams params;`**：
  两者都满足「字段收敛到单一 struct」的核心目标，但继承形态消费端 `prim.xxx`
  语法完全不变（60 处调用零改动），嵌套形态要改 60 处且没有额外收益。属机械执行
  范围内的实现选择，不改变架构。**下一步**：双端验收通过后第一刀收口，推进第二刀。
- **VK 端追加实证（同一根因）**：VK 首轮只做 9 步 target 增量构建，pbr-direct 4/5 仍崩
  0xC0000005。查 obj 时间戳：`GeoLoad.cpp.obj` 14:41、`viewer_mode_scene.cpp.obj` 14:42，
  均早于头 17:50——这俩通过 `viewer/pick.hpp` 间接 include `mesh_io.hpp`，ninja depfile
  对间接包含追踪失效，增量没重编到 → 同样的 ABI 混链。删 VK 全部 801 个 obj 全量重编（860 步）
  BUILD OK + selftest 29/29；复验 `pbr-direct` bytes 4/4 逐字节保形、0xC0000005 消失，
  与 DX12 完全一致（唯一 hud FAIL 同为 kStage 文本过期）。**第一刀双端收口**。
- **纪律沉淀（升格为通用坑）**：改 `mesh_io.hpp` 这类布局头后，**必须全量清 obj 重编**
  （`cmake --build` 增量 + 只重链 exe 都不够——ninja depfile 对间接 include 追踪不可靠）。
  回归的「exe 过期门禁」只查 exe 时间戳、抓不到 stale obj，不能当免检凭据。

<details>
<summary>原计划的第一刀记录（回退前，供方案 A 恢复参考）</summary>
- `core/include/nl/core/mesh_io.hpp`：新增 POD `MaterialParams`（17 个逐 prim 因子，
  缺省值 = glTF spec 缺省，逐值等同搬移前的字段初始化器）；`PrimitiveMesh` 顶层删掉
  这 17 个字段，改为 `MaterialParams params` 成员。贴图数据（`has*`/宽高/RGBA 向量）
  **保留在 PrimitiveMesh 顶层**——它们第二刀才走 bindless 句柄表。
- 引用点搬移：`mesh_io.cpp` 22 处写入、`scene_material.cpp` 25 处读取、
  `scene_meshlet.cpp` 13 处读取，全部 `prim.<field>` → `prim.params.<field>`；
  batch / GPUMaterial / LightConstants 的同名字段一行未动。
- 完整性检查：无 `PrimitiveMesh{...}` 聚合初始化、无 `.params.params` 双重替换、
  无残留 `prim.<因子字段>`。GeoLoad / nanite-tools 只碰顶点/索引，零波及。
- 验收：DX12/VULKAN 双端 `build-m0.2.bat` rc=0 + selftest 29/29；
  `pbr-direct` / `s8.3` / `ref-m0` 三卡双端 bytes 保形——初轮因 ABI 混链 0xC0000005 未达成；
  全量重编后 DX12 `pbr-direct` bytes 4/4 保形 + 0xC0000005 消失（见 §9.1 结论）。
</details>

### 9.2 第二刀前置实测（NVRHI bindless API 语义）
- `nvrhi.h:2132` `BindlessLayoutDesc`：`registerSpaces` 指定表绑定的 register space，
  `maxCapacity` 预留上界，`layoutType=Immutable` 时按 space 推导 SRV/UAV 类型。
  DX12 用 `*_HEAP_DIRECTLY_INDEXED` 根标志；VK 对应 SPIR-V runtime array。
- `nvrhi.h:2542` `IDescriptorTable::getFirstDescriptorIndexInHeap()` = 表首 descriptor
  index；`writeDescriptorTable(table, BindingSetItem::Texture_SRV(slot, tex))` 的
  `slot` 是**表内相对 index**（d3d12 实现 `firstDescriptor + slot`，:837）。
  ⇒ shader 侧句柄 = `getFirstDescriptorIndexInHeap() + slot`，两后端同语义。
- Vulkan device 创建链（`backend_vulkan.cpp:921-1034`）先例：feature 结构体逐个挂
  `dci.pNext`（atom64 → BDA/RT → mesh shader），扩展名单 `deviceExts` 同步给
  `nvrhi::vulkan::DeviceDesc`。descriptor indexing 照此插：查 `VkPhysicalDeviceDescriptorIndexingFeatures`
  三项（sampledImageUpdateAfterBind / partiallyBound / runtimeDescriptorArray），
  条件挂链 + 加 `VK_EXT_descriptor_indexing`。
- **layoutType 硬规则（2026-12-04 实读 nvrhi.h:2132-2171 + validation-device.cpp:1448-1582）**：
  `Immutable` 必须有 registerSpaces、`MutableSrvUavCbv` 必须没有；
  slangc `ResourceDescriptorHeap` 产物对应 `MutableSrvUavCbv`（DX12 自动开
  HEAP_DIRECTLY_INDEXED root flag）。§2.3 原写 Immutable 是笔误，已纠正。
- **编译链零改动实测（2026-12-04）**：用 CMake 同款参数
  （`-fvk-b/t/s/u-shift`，无 `-fvk-bind-resource-heap`）编译 probe.slang，
  `__slang_resource_heap` 仍自动落在 Binding 2 / DescriptorSet 1，与普通 SRV/UAV 的
  shift 互不干扰——slangc 自动分配 bindless heap 绑定，**CMake 无需加任何参数**。

### 9.3 第二刀前半落地（✅ VK descriptor indexing feature；2026-12-04）
- `renderer/src/backend_vulkan.cpp` createDevice：`deviceExts` 条件加
  `VK_EXT_descriptor_indexing`；pNext 链挂 `VkPhysicalDeviceDescriptorIndexingFeatures`
  三项（sampledImageUpdateAfterBind / partiallyBound / runtimeDescriptorArray），
  照 atom64/mesh 的条件挂法。
- 验证：增量 3/3 RC=0 + `pbr-direct` bytes 4/4 保形，设备创建正常（唯一 hud FAIL 为已知 kStage）。

## 十、第三刀段一：全量差异清单（2026-12-04，落码闸）
> 依 AGENTS.md 对齐纪律第 3 条「段一」：一次读全三处参考 + 本引擎全部消费点，
> 产出差异清单后才允许落码。清单完整性判据：model.slang 全部 3 个 include
> （pbr_shade / colorspace / scene_shade）+ 14 个 b1 槽 + 8 张逐 prim 贴图全部在表。

### 10.1 三处参考形态（实读）
| 来源 | 参数 | 贴图 | 句柄结构 |
|---|---|---|---|
| bevy `pbr_types.wesl:3-30` / `pbr_bindings.wesl:3-40` | `StandardMaterial` 单 struct（含 flags 位域 + alpha_mode 高位） | `@if(BINDLESS)`：`material_indices: array<StandardMaterialBindings>`（material u32 + 每种贴图/采样器各一 u32）+ `material_array: array<StandardMaterial>` 分两个 storage buffer | 贴图与采样器**分开两个 u32 句柄**（:5-35） |
| Carrot `MaterialSystem.h:24-35,96-98` | `MaterialData` 单 struct（baseColor vec4 + emissive vec4 + mr vec2 + 3 个 uint 索引） | `MaxTextures=1024` 大 descriptor array，uint 索引动态取 | 只存 texture uint（采样器系统统一） |
| 本引擎 visbuf 链 `GPUMaterial` | 已有 SSBO 材质表先例 | `g_baseColorTex[8]` + 固定槽数组 | 固定槽上限 8，扩展性不足 |

### 10.2 b1 `LightConstants` 14 槽逐字段归属（CPU 写入实测 `scene_material.cpp:552-665`）
| 槽 | shader 名 | CPU 来源 | 逐 prim? | 第三刀归属 |
|---|---|---|---|---|
| 0 | g_lightDirW | params.lightDir | ❌ 全局/帧 | **留 b1** |
| 1 | g_lightColor | 常量 (1,1,1,2.5·sun) | ❌ 全局/帧 | **留 b1** |
| 2 | g_cameraPos | params.eye | ❌ 全局/帧 | **留 b1** |
| 3 | g_baseColorF | b.baseColorFactor | ✅ 逐 prim | → SSBO（material.slang 短声明**只读 g_mrF.z**，见 10.4 保形处理） |
| 4 | g_mrF | b.metallic/roughness/transmission + params.options[0] | ✅ 逐 prim（.z 是全局 debug） | → SSBO；**g_mrF.z 必须另留 b1 旁路**给 material.slang 短声明 |
| 5 | g_toonP | params.toonSoft/tint | ❌ 全局 | **留 b1** |
| 6 | g_toonP2 | params.tintStrength/ramp + primShadingModes_[primIdx] | 混合（.w 逐 prim） | **留 b1**（.w 逐 prim 值继续每批写自己的 b1，不进表） |
| 7 | g_envP | envOn/强度（全局）+ b.baseColorUVScale/hasCcTex（逐 prim） | 混合 | 逐 prim 分量 → SSBO；全局分量留 b1（拆槽，见 10.4） |
| 8 | g_ccP | b.clearcoat/ccRough/normalScale/normalUVScale | ✅ 逐 prim | → SSBO |
| 9 | g_sheenP | b.sheenColor[3]/roughness | ✅ 逐 prim | → SSBO |
| 10 | g_tonemapP | toneMapMode/exposure/envRotRad | ❌ 全局 | **留 b1** |
| 11 | g_emissiveP | b.emissiveFactor[3]/occlStrength | ✅ 逐 prim | → SSBO |
| 12 | g_iblChainP | envIblNative_/Babylon_（**全局 env 设定**） | ❌ 全局 | **留 b1**；参数集隔离沿用 f0Base 先例，零改动 |
| 13 | g_specularP | b.specularColor[3]/factor | ✅ 逐 prim | → SSBO |

**关键实测纠正（两条）**：
1. 文档 §2.6 写「家族 `g_iblChainP.x` 跟资产走」是**错的**——CPU
   `lc.iblChainP[0]` 来自全局 `envIblNative_/envIblBabylon_`，全场景同值。因此参数集字段
   **留 b1 不动**，家族隔离分支（pbr_shade.slangh:104/166/186/529/764/757）一行不改。
2. **「冻结面冲突」是误判（2026-12-04 二次核实）**：`material.slang`/`direct.slang`/
   `ssr.slang` 的 b1 短声明只读**前 5 槽**（g_mrF.z 是全局 debug 开关
   `params.options[0]`，非逐 prim）。§2.1 本来就写「保留前 5 槽」——短声明零改动，
   **无需解冻**。上一轮据此把参数 struct 化整个砍掉是错的（把「前 5 槽保留」误等同于
   「参数不进 SSBO」）。用户拍板口径：**代价算未来**——参数进 SSBO 是彻底方案，
   现在多改 model 链一处，换来未来加 anisotropy/iridescence 等新参数时 b1 与短声明
   永远不碰。本刀回到方案 A 全做。

**最终归属（方案 A 全做）**：逐 prim 参数（槽 3 baseColorF / 4 mrF / 6.toonP2.w /
7.zw envP / 8 ccP / 9 sheenP / 11 emissiveP / 13 specularP）→ 全进 ModelMaterial SSBO；
b1 前 5 槽**冗余保留**喂短声明（写同值，不删）；全局槽（0/1/2/5/6.xyz/7.xy/10/12）留 b1。

### 10.3 逐 prim 贴图 8 张（shader register → bindless 句柄）
| register | shader 名 | CPU 来源 | 句柄字段 |
|---|---|---|---|
| t0 | g_baseColor | b 的 baseColor SRV | mat.texBaseColor |
| t1 | g_metallicRoughness | b 的 MR SRV | mat.texMR |
| t2 | g_normalTex | b 的 normal SRV | mat.texNormal |
| t3 | g_occlusionTex | 同 MR（R 通道）或独立 | mat.texOccl |
| t4 | g_emissiveTex | b 的 emissive SRV | mat.texEmissive |
| t9 | g_ccMask | b 的 ccMask SRV | mat.texCc |
| t14 | g_specTex | b 的 spec SRV | mat.texSpec |
| t15 | g_specColorTex | b 的 specColor SRV | mat.texSpecColor |

全局贴图 **不动**（保留固定槽）：t5 toonRamp / t6 iblPrefilter / t7 iblLut /
t8 iblIrradiance / t12 babylonLut / t13 iblPrefilterCube / t11 charlieAtlas /
t10 transmissionBg / t7 shadowMap（psScene）。采样器 s0 共享不动。

### 10.4 保形处理（差异项，逐条对应上表；方案 A 全做）
1. **material.slang / direct.slang / ssr.slang 短声明**：三者只读 b1 **前 5 槽**
   （`g_mrF.z` = 全局 debug 开关 `params.options[0]`）。方案 §2.1 本就保留前 5 槽——
   **冗余写同值，三个文件一行不改**。短声明不进 SSBO，model 链 psMain 改读 SSBO。
2. **g_envP 混合槽**：xy 全局留 b1；zw 逐 prim（baseColorUVScale / ccTexEnable）进 SSBO。
3. **g_toonP2.w 逐 prim**（primShadingModes）进 SSBO；xyz 全局留 b1。
4. **g_mrF**：x/y 逐 prim 进 SSBO；z 是全局 debug 开关，前 5 槽冗余保留喂短声明。
5. **家族 g_iblChainP.x** 全局 env 设定，留 b1，隔离分支一行不改。
6. **收益口径（用户 2026-12-04 拍板「代价算未来」）**：逐 prim 参数全进 SSBO 后，
   未来加 anisotropy rotation/direction、iridescence 等**任何新材质参数**，只需
   struct 加字段 + 一处 extract + shader 读 struct 新字段——b1 布局、`static_assert`、
   9 个 shader 的 cbuffer 短声明**永远不再碰**。这是 RF5「积重难返」根治的核心。
   上一轮按「现在改动面」收窄到只做贴图是临时方案，已推翻。

### 10.5 段一结论 → 第三刀落码范围（方案 A 全做，用户拍板）
| 原计划（§2.1/§5） | 段一核实后 | 理由 |
|---|---|---|
| 参数进 SSBO + b1 收缩 | **全做**：逐 prim 参数进 ModelMaterial SSBO，b1 前 5 槽冗余保留喂短声明 | 代价算未来：根治「加参数改 9 shader 短声明」；短声明只读前 5 槽无需解冻 |
| shader 逐 prim 参数引用改读表 | **全做**：model 链 psMain 全部 g_xxxP 改按 materialId 索引 struct | 一次改 model 链，未来新参数只改 struct + 消费点 |
| family 隔离改读表 | **不改**：g_iblChainP 全局，留 b1，隔离分支零改动 | 家族是全局 env 设定，非逐资产 |
| 8 张贴图进 bindless 表 | **全做**：本刀核心 | 消灭扩展时加 register/binding/shutdown 的痛点 |
| material/direct/ssr 短声明 | **零改动**：只读前 5 槽，冗余保留 | §2.1 本就保留前 5 槽，无冲突 |

> **方案 A 全做**：参数 SSBO + 贴图 bindless 一次收敛。一次性代价 = model 链 shader
> 接线 + 布局头全量重编；未来收益 = 加任何新材质扩展只碰 struct + extract + 消费点，
> b1 / 短声明 / binding layout / shutdown 清单全部永久冻结。当前 EXE 已 commit `533f9636`
> / tag `rf5-m0` 作回退检查点。

---

## 十一、第三刀段二落码实况（2026-12-04）

### 11.1 开工闸探针（PS 端 bindless，实产物验证）
- `out/rf5-bindless-probe/psprobe.slang`：模拟 PS 入口 + `StructuredBuffer<ModelMaterial>`
  动态索引 + `ResourceDescriptorHeap` 动态句柄 + 常规 t0/b0/s0 共存。slangc SPIR-V 实产物：
  `ArrayStride 192`（= CPU struct 192B）、`g_modelMaterials @ set0/binding16`、
  `__slang_resource_heap @ set1/binding2`、`OpAccessChain %mid` 动态索引正常、无 binding 冲突。
- **编译坑（探针抓到）**：`ResourceDescriptorHeap[h]` 返回 `UntypedResourceHandle`，
  不能直接 `.Sample()`——必须先显式赋给 `Texture2D<float4>` 局部变量（shader 侧
  `getModelTex(h)` helper 即此故）。
- CMake 编译链零改动：`-fvk-b/t/s/u-shift` 下 slangc 自动把 heap 落 set1/binding2，
  无需 `-fvk-bind-resource-heap`（与 §9.2 compute 探针一致，PS 端再验一次）。
- VK device 前置（§9.3 descriptor indexing + 半成品补的 `VK_EXT_mutable_descriptor_type`）
  是 MutableSrvUavCbv layout 的硬前提（`vulkan-resource-bindings.cpp:124` 实读）。

### 11.2 落码文件清单（段二一次落全）
| 文件 | 改动 |
|---|---|
| `renderer/shaders/model.slang` | 新增 `ModelMaterial`(192B) + `g_modelMaterials @ t16` + `getModelMaterial()`（materialId=g_iblChainP.w）+ `getModelTex(h)` |
| `renderer/shaders/pbr_shade.slangh` | `shadePbr` 开头取 `m`，函数体内逐 prim 参数/8 贴图全改读 `m.*` / `getModelTex(m.tex*)`；全局槽（iblChainP/envP.xy/mrF.z/tonemapP/lightColor）保留 b1；`shade()`/`shadeToon()` 一行未动 |
| `renderer/src/scene.hpp` | `ModelMaterial`(192B)+kModelBindlessSlots(512)+3 handle 字段+`ensureModelBindless`/`buildModelMaterialTable` 声明（半成品字段补齐） |
| `renderer/src/scene_material.cpp` | 两函数实现（bindless layout/table/句柄基址、SSBO 填充、8 贴图写表）；`initModelMaterials` 循环末尾调建表；`bindingLayout_` 加 t16 + 两处 setDesc 加 t16；`writeModelLightConstants` 写 `iblChainP[3]=primIdx` |
| `renderer/src/scene_meshlet.cpp` | skin 建 1 条目表；skin bindingLayout_/setDesc 加 t16；model pipeline `.addBindingLayout(modelBindlessLayout_)` |
| `renderer/src/scene.cpp` | 两处 model draw 加 `.addBindingSet(modelBindlessTable_)`；shutdown 清三件套 |
| `renderer/src/backend_vulkan.cpp` | 半成品：`VK_EXT_mutable_descriptor_type` 条件挂 deviceExts（§9.3 补） |

### 11.3 关键设计判定（落码时实锤，非新拍板）
- **shadePbr 内部读表、shade/shadeToon 不动**：`pbr_shade.slangh` 唯一消费者是 model.slang；
  mode 0-4 走 `shade()`（psCluster/psCull 共用）必须保留固定 t0，mode 5+ 才走 shadePbr。
  每入口死剥离 → cull pipeline 无 bindless binding（t14/t15 先例同款），无需改 cull layout。
- **materialId 走 g_iblChainP.w**：b1 是 per-prim 每批写，家族/lod 读 x/y/z 全局槽，w 作为
  per-prim 索引写 primIdx；skin 恒 0（已建 1 条目表兜底）。
- **b1 逐 prim 参数冗余保留**：writeModelLightConstants 原样写同值，短声明零改动（§10.4）。
- **SSBO 全模型共享一张表**：每批 set 绑同一 `modelMaterialTable_` 句柄，descriptor table
  也是全局一张（句柄 = 表首 + primIdx*8 + texIdx）。

### 11.4 待验收闸（尚未执行，禁止提前宣称完成）
- [x] 布局头改动 → DX12/VK 全量清 obj 重编（DX12 799 + VK 801 obj 全清；第一刀 ABI 混链教训：ninja depfile 追踪不到间接 include）
- [x] 双端 build rc=0 + selftest 29/29（`_rf5_viewer_fullbuild_j2.bat` 低并行；DX12 VIEWER_BUILD_OK / VK VIEWER_BUILD_OK，2026-12-04）
- [ ] `pbr-direct` bytes 保形（pbr/naive/textured/selftest）+ hud 卡 kStage 文本过期非回归
- [ ] `s8.3`/`ref-m0` 回归零漂（本刀影响 model 链全场景）
- [ ] 四项自查 + 三要素表 → 收口

### 11.5 构建链实测补录（2026-12-04 首轮 DX12 全量）
- **dxc 挂 `ResourceDescriptorHeap`（已修）**：slangc `-target dxil` 无 profile 时把
  `ResourceDescriptorHeap` 原文透传 dxc 1.7，dxc 默认 HLSL<2021 → `use of undeclared
  identifier`（SPIR-V 全程无此问题）。动态资源本身是 SM6.6 引入的 DXIL 特性，
  **model.ps 必须进 `_SM66_ARTIFACTS` 白名单**（CMakeLists.txt 已加一行，热更表
  NL_SLANG_TABLE 自动继承）。psMain 独占新代码 → 白名单只需 `model.ps` 一条。
- **并行编译 OOM（实证）**：全量重编时 5 个重型 TU（scene/scene_meshlet/backend_dx12/
  viewer main/viewer_options）同时 FAILED 且**零错误输出**——cl.exe 被 OOM 杀掉不是
  编译错误。应对 = `scripts/_rf5_viewer_fullbuild_j2.bat`（`--parallel 2`，纯 ASCII+CRLF）。
  mesh_io.cpp.obj 首轮也是同因瞬态失败，j2 重跑即过。
- **可执行探针复核**：`model.ps` DXIL 手动 `slangc -profile sm_6_6 -target dxil` 出
  27400B cso；SPIR-V 产物 set0/binding16 SSBO（ArrayStride 192）+ set1/binding2 heap
  与探针一致。

### 11.6 时序闸首败与修复（2026-12-04 回归二轮排障）
- **症状**：首轮回归 DX12 全线 exit 1 秒挂（`createBindingSet failed for prim 0`，
  NVRHI 报 "Null resource bindings are not allowed for buffers"）；VK 静默跑通但
  pbr/naive maxDelta 255、textured/s8.3 maxDelta 73。
- **根因（单因双症）**：`initModelMaterials` 里 per-prim binding set 引用 t16 SSBO
  的创建发生在 `buildModelMaterialTable` 之前——建 set 时 `modelMaterialTable_`
  还是空句柄。DX12 校验拒 null buffer 即死；VK 静默放行 → shader 读零因子 → 漂移。
  又一次实证「DX12 即死、VK 带病绿≠真对」。
- **修复**：新增 `beginModelMaterialTable(n)`（贴图循环前建空 SSBO 占槽 + 重入
  尺寸校验）；`buildModelMaterialTable` 改条件建（已有表只填内容+写 descriptor）。
  skin 单条目路径时序本来就对，不受影响。
- **教训**：bindless/SSBO 这类「set 引用 + 后填内容」结构，**set 创建时资源句柄
  必须已非空**——DX12 是硬闸、VK 是静默毒药，双后端开发必须 DX12 先跑通再对 VK。
- **第二层：descriptor table 容量**：`createDescriptorTable` 新建表容量为 0，
  `writeDescriptorTable` 写 slot 0 即拒（"writeDescriptorTable failed for model
  prim 0"）。必须紧跟 `resizeDescriptorTable(table, kModelBindlessSlots)`
  （nvrhi.h:3924，void 返回）。已补进 `ensureModelBindless`。
- **流程坑复验**：bash 里直调 cmake 缺 MSVC INCLUDE → C1083 找不到 cstdint；
  过期门禁会正确拒跑旧 exe（rc=0 但零用例执行——看用时/报告行数识别，别当全绿）。

### 11.7 三层修复：heap 直索引旗标 + VK mutable feature（2026-12-04 回归四轮排障）
- **症状**：时序/容量修复+重编后，DX12 pbr 卡 deviceErrors=24（`Root Signature
  doesn't match Pixel Shader: Shader uses resource descriptor heap indexing, but
  root signature is missing D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED`，
  model pipeline 创建失败→模型残帧）；VK deviceErrors=0 但模型全黑剪影、背景变浅
  （maxDelta 252，bindless 采样空 descriptor 的典型死相）。
- **修复①（DX12）**：SM6.6 `ResourceDescriptorHeap` 要求 root signature 带
  `CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED`，NVRHI 由 `DeviceDesc.enableHeapDirectlyIndexed`
  开关控制（d3d12-device.cpp:545 检测 SM66+Tier3 后自动加旗标，d3d12-resource-bindings.cpp:743）。
  默认 false——`backend_dx12.cpp` 补 `desc.enableHeapDirectlyIndexed = true`。
- **修复②（VK）**：`VK_EXT_mutable_descriptor_type` 此前只 push 了扩展名，
  **`VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT`（mutableDescriptorType=VK_TRUE）
  没挂进 VkDeviceCreateInfo pNext 链**——VK 规范要求扩展与 feature 同时声明，
  否则 descriptor set layout 类型无效 → bindless heap 采样空 descriptor（静默全黑，
  无任何 validation 报错）。已在 backend_vulkan.cpp 补挂链（与 atom64/dci/bda 同款条件挂法）。
- **教训**：bindless 全链四大件缺一即挂/黑——①shader SM66 profile 产物 ②DX12 root
  旗标（enableHeapDirectlyIndexed）③VK mutable feature struct（只加扩展名≠启用）
  ④set 创建时序+table 容量。**VK 的「跑通且无报错」完全不可信，必须像素对拍**。
- **第五层（VK heap binding 错位）**：slang 产物 `__slang_resource_heap` 固定落
  **set1/binding2**（slang 无 `-fvk-bind-resource-heap` 等价参数、不参与 -fvk-t-shift，
  是 Emit 硬编码 ABI）；NVRHI VK mutable bindless layout 上游硬编码 `bindingPoint = 0`
  （假定 dxc 编译口径），layout 声明与 writeDescriptorTable 的 DstBinding 共用该变量
  → shader binding2 vs layout binding0 错位 → 采样空 descriptor 全黑。已 vendor patch：
  `vulkan-resource-bindings.cpp` 按 layoutType 对齐（SrvUavCbv→2 / Sampler→3）。
- **第六层（基线预存漂移，HEAD 实验判定）**：r6 回归 DX12 整帧 maxDelta 70-240 疑似
  代码造成 → stash 第三刀 + 全量重编 HEAD(rf5-m0) 对拍 → **HEAD 输出 == 第三刀输出
  （textured/pbr 哈希逐字节一致）≠ 仓库基线**。时间线：11-30 基线重拍至 M-IBL0 ACES
  口径（f35025b8）→ 12-02 M-CS3 改 model 直写链出口编码（f6307c37，声称「基线重拍
  闭环收敛」但漏拍 pbr-direct 8 张）→ 基线停在旧口径。**gamma 断 = M-CS3 遗留欠账，
  第三刀对全部 mode 路径保形成立**。基线重拍属 M-CS3 欠账补齐，波及面（pbr-direct/
  s8.3/ref-m0 字节型基线）报用户拍板。

### 11.x 第七层：meshlet cluster 链 NULL bindless layout crash（全量回归暴露）

- **症状**：重拍基线后的全量回归（NL_REG_FULL=1）暴露 20 张 crash（AV 0xC0000005），
  全部集中在 s2.0/s3.2/s5.0 三个 meshlet 链版本、双后端同挂。ctest 不覆盖这些
  `--mode lod/dag` GPU 路径，只有回归暴露。
- **现场**：`DEVICE/NVRHI: Binding layout in slot 1 is NULL`——第三刀给 model 管线
  `addBindingLayout(modelBindlessLayout_)`，但 lod/dag 路径未走 ensureModelBindless，
  layout 为 NULL 仍挂进管线 → NVRHI 建 pipeline 直接 crash。
- **修复**：model 管线创建段（scene_meshlet.cpp）幂等 ensure——
  `if (!modelBindlessLayout_) ensureModelBindless()` 前置在 layout 挂载前；
  cluster 链（lod/dag）binding set 无 t16/b1 项，本就不进 shadePbr 的 pbr 分支，
  无需占默认条目，layout 建好后管线即可合法引用（SSBO 槽 shader 侧按
  g_iblChainP.w=0 → 读第 0 条默认 PrimitiveMesh 因子，行为与第三刀前一致）。
- **复验**：双端 build rc=0 + selftest 29/29；`--mode lod --lod 0` 复现卡
  双端 rc=0 出图（此前双端 AV crash）。
- **教训**：给共享管线加 binding layout 时，必须 `grep` 所有挂该 layout 的创建点，
  确认每条路径都已先建基建；「skin/init 建了」≠「cluster 链也建了」。
  时序闸（NULL 基建 → 建管线）在 DX12 是硬 crash、不是静默，算幸存者——
  若是 VK 静默放行类问题只能靠像素对拍。
- **附带确认**：19:40 时间戳的 example/weather|water PNG「改动」为 LFS 假阳性
  （status M 但内容无变化，.gitattributes 已知噪音），未混入提交；
  m-sc1/m-sc2 selftest FAIL 为 nl-script.exe 未随本轮重编，补编后复验。

### 11.x 收口轮补遗：重拍顺序依赖与抖动定性（2026-12-04 深夜）

- **s10-refgi/compare 顺序依赖**：批量重拍清单按字典序 sorted，`compare` 排在
  `refgi` 之前；本卡输出依赖同版本 refgi 卡先跑的产物状态 → 基线用旧状态渲染，
  回归按 cases.json 定义顺序跑即 FAIL（223491px Δ70 双端稳定复现，非抖动——
  reg2 与复验两轮逐像素同值实锤确定性）。修法 = 重拍按 refgi→compare 顺序，
  复验双端逐字节 PASS。**教训：批量重拍的卡序必须与回归执行顺序一致，
  依赖同版本前序卡产物的卡不能按字典序拍**。
- **抖动卡复验定性**：nav-n5/n6 selftest 在 reg2 闪挂（exit 1）复跑双端 PASS——
  STALL 类闪挂；nl1-godrays gr-off VK 17px Δ1 复跑逐字节过——AA 抖动级。
  均非真回归。
- **M-CS3 欠账全量清偿**：169 对卡 × 双后端重拍（338/338 OK）+ 复跑全量回归
  1311 bytes PASS，M-CS3 遗留的 337 张 gamma 欠账基线全部补齐（COLORSPACE-PLAN
  立项时预告的代价兑现完毕）。
