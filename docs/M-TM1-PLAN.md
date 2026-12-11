# M-TM1 — 透射采样缓冲照官方结构（1024² RGBA8 + 4× MSAA + resolve + mip）

> **立项**：2026-12-11，用户拍板「照官方补 MSAA 透射缓冲（1024² RGBA8 + 4× + resolve + mip）——那就做呗 先立项」。
> **前置**：M-TM0（色调映射阶段归位，2026-12-11 已落码，见 `docs/EXT1-ANISOTROPY-DIFFS.md` §七）。
> **替代**：`EXT1-ANISOTROPY-DIFFS §7.4 D7`「透射缓冲有意偏离」这条挂账，由本里程碑收口后撤销。

## 1. 立项依据（官方源码，行号已逐条核对）

| 项 | 官方原文 | 出处（`gtsr-89790a0f25/source/Renderer/renderer.js`） |
|---|---|---|
| 缓冲尺寸 | `this.opaqueFramebufferWidth = 1024; this.opaqueFramebufferHeight = 1024;` | `:123-124` |
| MSAA 采样数 | `maxSamples = getParameter(MAX_SAMPLES)`；`samples = min(state.internalMSAA, maxSamples)`，`internalMSAA = 4` | `:223-224`（`gltf_state.js:166`） |
| 颜色缓冲 | `renderbufferStorageMultisample(RENDERBUFFER, samples, RGBA8, 1024, 1024)` | `:325` |
| 深度缓冲 | `DEPTH_COMPONENT24`，同样 multisample | `:248-257, 329-332` |
| resolve | `blitFramebuffer(..., COLOR_BUFFER_BIT, NEAREST)` → `opaqueRenderTexture`（RGBA8/UNSIGNED_BYTE，MIN `LINEAR_MIPMAP_LINEAR`、MAG `NEAREST`、CLAMP） | `:239, :1209-1220` |
| mip 链 | resolve 后 `generateMipmap`（box 降采样，非 roughness 预过滤） | `:1223-1225` |
| pass 内容 | 背景 → 全部 opaque → 全部 BLEND（按深度排序）；**不含** transmission 物体自身 | `:1127-1198` |
| 采样 | `lod = log2(u_TransmissionFramebufferSize.x) × applyIorToRoughness(roughness, ior)`；`applyIorToRoughness(r,ior)=r·clamp(ior·2−2,0,1)` | `ibl.glsl:70-76`、`functions.glsl:85-90` |
| 8-bit 语义 | 写入值是**线性**光照（该 pass 不做 tonemap），格式 RGBA8 隐含把 >1 钳到 1 | `:721-722` + `:239` |

## 2. 现状与差异（2026-12-11 实测）

我方（`renderer/src/scene.cpp:3447-3485`，REF-T10 两趟）：

- 第一趟把「背景 + 全部非透射 prim」画进 `hdrSceneColor_`（RGBA32F，全分辨率，**单采样**）；
- 随后 `copyTexture` 到 `transmissionBg_`（RGBA32F，同分辨率，单 mip）；
- 第二趟画透射 prim，shader 采样该副本。

已对齐的部分：采样 lod 公式（`pbr_shade.slangh` 内 `log2(width)·applyIorToRoughness`）、折射出射点偏移、Beer 衰减。
未对齐：**分辨率（全分辨率 vs 1024²）+ MSAA（无 vs 4×）+ mip 链（单级 vs box 全链）+ 格式（F32 vs RGBA8）**。

**可见后果（BarnLamp 实测，`out/diag-bulb.png`）**：灯丝这类细几何在单采样缓冲里覆盖率二值化，
透射后呈断续白色短条；官方 4× 覆盖平均 + 8-bit 定量后是连续细丝。

**临时占位（M-TM0 轮已落码，待本项收口后删除）**：`pbr_shade.slangh` 里对 glTF 参数集的采样值
`min(envRefr, 1)`，等价于官方 RGBA8 的钳制语义；它只解决「HDR 25 灯丝被当 25 采样」，**不解决覆盖率**。

## 3. 目标

透射采样源在**内容、分辨率、抗锯齿、量化、mip** 五个维度与官方一致，使细几何（灯丝/线缆/栅格）
透过玻璃时不出现断续；同时不改变非透射链路的像素。

## 4. 方案（两条路线，开工前必须拍板）

**路线 A（推荐）— 独立 MSAA 透射 pass**
- 新建 `transmissionTarget_`：1024×1024、`RGBA8_UNORM`、`sampleCount = 4`、`mipLevels = 11`（1024→1），
  配 1024² D24S8（4×）；再建单采样 resolve 目标（同格式、含 mip 链）。
- 第一趟结束后：以同一 `viewProjection`、视口 1024² 重画「背景 + 非透射 prim」进 MSAA 目标
  （等价官方 `:1127-1198`）；resolve 到单采样目标；逐级 box 下采样填 mip。
- 透射 shader 改采样 resolve 目标（`t10` 换绑），lod 公式不变。
- 代价：一次额外场景绘制（多一次 draw 批），但内容与官方同构；`RGBA8` 天然提供钳制（可删 §2 的临时 min）。
- 待确认：NVRHI 侧 `TextureDesc::setSampleCount(4)` + `resolveTexture` 在两后端的行为（API 已支持，
  `nvrhi.h:496/537/1426`），以及 4× MSAA 下 `RGBA8` 的 resolve 精度是否两后端一致。

**路线 B — 主 pass 整体 MSAA 化**
- 主 HDR 场景也开 4×（`hdrSceneColor_` RGBA32F×4 + resolve），透射目标从主 pass 的 resolve 结果降采样到 1024²。
- 好处：主画面边缘质量也向官方靠（官方主 pass 实际无 MSAA，只有透射 pass 有——**注意这条会超出官方口径**）。
- 代价：全链路 RT/PSO/读回都要改；影响面远大于透射本身。**不建议本轮做。**

## 5. 开工前必须拍板（缺一不许落码）

1. **路线 A 还是 B**（建议 A：只动透射链，主画面零波及）。
2. **MSAA 采样数来源**：固定 4（官方 `internalMSAA`），还是按设备能力 `min(4, MAX_SAMPLES)`。
3. **路线 A 的透射 pass 内容边界**：我们目前没有独立的 BLEND 批次分类（`alphaBlend` 已解析但未单独成批）；
   本轮是否连带把 BLEND 物体纳入透射 pass（官方纳入），还是先只画「背景 + opaque」并在文档登记差异。
4. **临时 min 钳制**：路线 A 落地后删除（官方由 8-bit 格式提供），确认无其它卡依赖该钳制。

## 6. 验收判据

- **几何/结构**：BarnLamp 灯泡放大对切（官方活基准 vs 我方）灯丝连续，逐像素差在同量级；
  不出现断续短条（判据：灯泡区域内「高亮孤立像素簇」计数 ≈ 官方）。
- **双后端**：DX12 / Vulkan 都出图，按 `bytes` / `near` / `FAIL` 分档写明，`deviceErrors = 0`。
- **回归**：`--only ref-m0/anisotropybarnlamp`、`ref-m0/toycar-gltf` 必过；受影响的
  `--shading pbr` 卡（21 张）与 `--bloom` 卡（7 张）按需抽检 + 收口时全量一次。
- **对齐闸**：`check-alignment.py --strict` 通过；证据图用 `tools/make-ext1-evidence.py` 重出。
- **性能**：记录透射 pass 前后 GPU 时间（`--pass-timing`），一次额外场景绘制的代价写入台账。

## 7. 交付物

- 代码：`scene.cpp`（新 RT/pass/绑定）、`scene.hpp`（句柄 + shutdown 清单）、`pbr_shade.slangh`（删临时 min）、
  新 resolve/downsample 入口（若需新 shader，必须登记 `shaderArtifactsSelfTest` kArtifacts）。
- 文档：`MILESTONES.md` M-TM1 四栏；`EXT1-ANISOTROPY-DIFFS.md` D7 撤销/改写；本文件补「实际方案与偏差」。
- 证据：`docs/screenshots/` 一张对切图 + `example/ref-m0/` 基线重拍（受影响卡）。

## 8. 依赖与风险

- **Vulkan 退出 139 铁律**：新增 GPU 句柄必须进 `Scene::shutdown` 清单（`VK 退出 AV 真因`先例）。
- **改布局类头文件**：`scene.hpp` 若加成员，按既定规则全量重编（Ninja 树可增量，NMake 树要删 obj）。
- **MSAA + 读回**：若后续要在透射目标上做 readback/probe，需走 resolve 后的单采样纹理。
- **两后端一致性**：MSAA resolve 在 DX12/VK 上可能有位级差异，验收按 `near` 档接受并记录。

## 9. 开工必读（三处代码 + 历史）

1. Carrot `engine/render/`（无透射/RT 参照，确认无冲突即可）；
2. bevy `crates/bevy_pbr/src/`（无 MSAA 透射链；`bevy_render` 的 MSAA 用法只作 API 参考）；
3. UE5 `Renderer/Private/`（延迟管线 MSAA 不是主路线，只读对照即可，不照抄）；
4. 历史：`docs/EXT1-ANISOTROPY-DIFFS.md` §七（A2/D7）、`docs/MILESTONES.md` REF-T10 条、
   `docs/DEV-PITFALLS.md`（§ NVRHI bindless、VK shutdown）、`.workbuddy/memory/MEMORY.md`；
5. 官方源码（钉死）：`tools/align-ref/assets/khronos-viewer-src/gtsr-89790a0f25/source/Renderer/`
   `renderer.js`（:123/223/:325/:1209-1225）、`shaders/ibl.glsl:70-76`、`shaders/functions.glsl:85-90`。

## 10. 与其它项的关系

- **M-TM0**（已完成）：色调映射归位；本项在其之上，不重复触碰 tonemap 位置。
- **M-EXT1 D7**：本项收口即撤销该挂账。
- 与 VSM(S15)/TSR(S16) 无直接耦合；若将来主 pass 开 MSAA（路线 B），需与 S16 的 history/jitter 一并评估。
