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
  Babylon 链读原值，零影响。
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
- 产物落点：`.workbuddy/tmp/bindless-probe/`（probe.slang/.hlsl/.spv/.spvasm，临时不入库）。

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
