# M-EXT1 #9 — KHR_materials_iridescence 差异清单（段一，2026-12-05）

> 目标：IridescenceSuzanne（Khronos glTF Sample Assets）官方截图**整图对拍**。
>
> **口径备注（2026-12-11）**：上面「整图对拍」指官方代码跑起来之后的辅助验收。#9 的段三只对过静态
> `screenshot.png`，官方 viewer 未在本地跑起来；立靶补做随 M-EXT1 补收口进行
> （见 `EXT1-ANISOTROPY-DIFFS.md` 口径修订与 `AGENTS.md` 对齐纪律第 10 条）。
> 推进序 M-EXT1 = #8+#9；#8 anisotropy 已收口（`b474e755`），本清单补 #9。
>
> **权威源码（段一全量读，对齐纪律 #1）**：
> - KHR_materials_iridescence 规范原文（Status Complete/Ratified）：
>   `https://github.com/KhronosGroup/glTF/blob/main/extensions/2.0/Khronos/KHR_materials_iridescence/README.md`
> - glTF-Sample-Renderer（官方截图的实际渲染器）**已验证 shader 原文**：
>   `source/Renderer/shaders/iridescence.glsl`（evalIridescence 全文）+
>   `material_info.glsl`（getIridescenceInfo）+ `pbr.frag`（合成点六处）——
>   逐行摘录见下，非截图推测。
> - bevy `0.20.0-dev` 本地检出版：bevy_gltf 支持表 `KHR_materials_iridescence ❌`、
>   bevy_pbr 全目录 grep 零命中（旧版曾有，该版已移除）——**本轮不能引用 bevy 口径**。
> - UE `ThinFilmBSDF.ush` 只读对照（同 Belcour/Barla 族：F_ThinFilmRef 参考版用
>   Gulbrandsen F0→n,k 复折射率 + 介电/导体双 Fresnel 公式 + 极化拆分，m=1..3；
>   F_ThinFilm 简化版 Schlick 无极化，m=1..3）——**工业终态只读，不照抄**。
> - Carrot：grep 零命中，无实现。
>
> 历史约定：RF5 方案 A 参数落点（ModelMaterial struct 加字段 + mesh_io extract +
> 句柄堆加槽）；M-EXT0 `f0Base/f0` 参数集隔离先例；AGENTS.md 对齐纪律第 2 条。

## 一、官方口径（已验证源码原文，非推测）

### 1. 数据与默认值（规范原文）
| 项 | 官方原文 | 默认 |
|---|---|---|
| `iridescenceFactor` | 强度因子，× iridescenceTexture.**r** | `0.0`（关） |
| `iridescenceIor` | 介电薄膜层折射率，范围 [1,+inf) | `1.3` |
| `iridescenceThicknessMinimum` | 薄膜最小厚度 nm | `100.0` |
| `iridescenceThicknessMaximum` | 薄膜最大厚度 nm | `400.0` |
| `iridescenceTexture` | R 通道 = factor [0,1]，linear | 无贴图 factor=uniform 值 |
| `iridescenceThicknessTexture` | **G 通道** [0,1]，`thickness = mix(min, max, g)` | 无贴图 thickness=Maximum |

sample renderer `getIridescenceInfo` 原文：`info.iridescenceThickness = u_IridescenceThicknessMaximum`
（无厚度贴图时=Maximum）；`factor *= texture(...).r`；`thickness = mix(min, max, tex.g)`。

### 2. evalIridescence（iridescence.glsl 全文要点，Belcour/Barla 2017 近似）
- 入参 `evalIridescence(outsideIOR=1.0, eta2=iridescenceIor, cosTheta1=**NdotV**, thickness, baseF0)`
  ——**逐像素一次、用 NdotV（非 VdotH）**，官方 pbr.frag 实证。
- IOR 平滑：`iridescenceIor = mix(outsideIOR, eta2, smoothstep(0.0, 0.03, thickness))`。
- Snell + TIR：`sinTheta2Sq = (1/η)²(1−cos²θ1)`；`cosTheta2Sq < 0 → return vec3(1.0)`。
- 第一界面（空气→膜，标量）：`R0 = IorToFresnel0(η, 1.0)`（=((η−1)/(η+1))²），
  `R12 = F_Schlick(R0, cosTheta1)`，`T121 = 1−R12`；`phi12 = π if η<1 else 0`；`phi21 = π−phi12`。
- 第二界面（膜→基材，逐通道）：`baseIOR = Fresnel0ToIor(clamp(baseF0, 0.0, 0.9999))`
  （=((1+√F0)/(1−√F0))），`R23 = F_Schlick(IorToFresnel0(baseIOR, η), cosTheta2)`；
  `phi23[c] = π if baseIOR[c] < η else 0`。
- `OPD = 2·iridescenceIor·thickness·cosTheta2`（thickness 单位 nm）。
- 多重反射级数：`R123 = clamp(R12·R23, 1e-5, 0.9999)`，`Rs = T121²·R23/(1−R123)`；
  DC 项 `C0 = R12 + Rs`；`Cm = Rs − T121`，**m=1..2** 循环 `Cm *= √R123`，
  `I += Cm · 2·evalSensitivity(m·OPD, m·phi)`。
- `evalSensitivity`：XYZ 敏感度高斯拟合（val/pos/var 三组常数 + X 通道第四高斯），
  `phase = 2π·OPD·1e-9`，出 RGB 用 **XYZ_TO_REC709** 矩阵（3.2404542,…）。
- 出口 `max(I, vec3(0.0))`（谱计算可出负值）。
- 与 UE 差异（只读对照）：UE 用 CIE 1931 RGB 矩阵 + m=1..3 + 微米单位；官方用
  REC709 矩阵 + m=1..2 + 纳米单位——**对齐以官方 sample renderer 为准**。

### 3. 合成方式（pbr.frag 六处原文，直射臂 + IBL 臂同式）
逐像素 BRDF 计算前：
```
iridescenceFresnel_dielectric = evalIridescence(1.0, η, NdotV, thickness, f0_dielectric);
iridescenceFresnel_metallic   = evalIridescence(1.0, η, NdotV, thickness, baseColor.rgb);
if (thickness == 0.0) iridescenceFactor = 0.0;
```
合成（直射 l_* 与 IBL f_* 同式，retro 路径同）：
```
金属：     brdf = mix(brdf, specular_brdf × iridescenceFresnel_metallic, factor);
介电：     brdf = mix(brdf, rgb_mix(diffuse_brdf, specular_brdf, iridescenceFresnel_dielectric), factor);
rgb_mix(base, spec, α) = (1 − max(α.r,α.g,α.b))·base + α·spec   // max 分量防反色
```
- 规范侧 pseudocode 与此同构（`iridescent_conductor_layer` / `iridescent_dielectric_layer`）；
  含 specular 组合变体（`F90 缩放`变体）——Suzanne 资产未用 KHR_materials_specular，本轮不落。
- 透射单次散射 `iridescenceMask = 1 − factor` 只在 **MATERIAL_SCATTER** 块——Suzanne
  未用 scatter 扩展，本轮不落（差异项 #16 挂账为零影响）。

### 4. 互斥约束
不得与 pbrSpecularGlossiness / unlit 同用（我方不涉及）。

## 二、资产实测（GLB 本地解析，非推测）
- `assets/thirdparty/thirdparty/baseline_refs/refs/gltf-sample-assets/IridescenceSuzanne/`，3 材质：
  | mat | name | metallic | rough | ior ext | transmission | volume | iridescence |
  |---|---|---|---|---|---|---|---|
  | 0 | Material | 0.0 | 0.1 | **ior=2.0** | 0.0 | thickness=2.0 | factor=1.0, η=1.33, max=400（无厚度贴图） |
  | 1 | Material | 1.0 | 0.1 | （缺省 1.5） | 0.0 | thickness=2.0 | factor=1.0, η=1.33, max=400 |
  | 2 | Material | 0.0 | 0.1 | ior=1.5 | **1.0** | thickness=2.0 | factor=1.0, **η=1.8**, min=200, max=600, **thicknessTexture** |
- `extensionsUsed`：KHR_lights_punctual + ior + transmission + volume + iridescence。
- 场景灯：1 个 directional 白光 intensity=2.0。
- **mat0/1 = transmission 0 + thickness 2**：官方口径体积参数只在透射分支生效，
  仍渲染不透明——我方 EXT1 链已按 `mrFactor.w > 0.001` 门控、Beer 吸收在透射分支内，
  实证无坑。
- mat0 **ior=2.0 非默认** → 官方 `f0_dielectric = ((2−1)/(2+1))² = 0.111` ≠ 0.04，
  直接进 evalIridescence 的 baseF0 与介质 BRDF Fresnel——见 #7 差异项。
- 官方基准图 `screenshot/screenshot.png`（无 screenshot_large.jpg）；README 未注明
  viewer env/tonemap 设置（BarnLamp 那种 Studio Neutral 声明**没有**），段三口径
  需实测确认（先按 BarnLamp 同口径 neutral.hdr + ACES 试拍对齐）。

## 三、我方现状与差异清单

| # | 差异项 | 官方原文口径 | 我方现状 | 落点 |
|---|---|---|---|---|
| 1 | factor/Ior/thickness 参数 | §1 表 5 参数 + 贴图 R/G 通道 | 全无 | `mesh_io` 新增 `extractIridescence`（extractVolume:500 同 TU 先例）+ ModelMaterial struct 尾扩 |
| 2 | evalIridescence 函数 | §2 全算法（REC709 矩阵 / m=1..2 / nm 单位 / NdotV） | 无 | `pbr_shade.slangh` 新函数（官方链分支内调用） |
| 3 | 直射臂合成 | `mix(brdf, spec×iridF, factor)` / `rgb_mix(diff, spec, iridF)` | 无 | 官方链直射出口 |
| 4 | IBL 臂合成 | 直射同式（l_*→f_*） | 无 | 官方链 IBL 分支出口 |
| 5 | thickness==0 → factor=0 短路 | pbr.frag 原文 | 无 | 随 #3 |
| 6 | rgb_mix 用 max 分量 | 防逐通道反色 | 无 | 随 #3 |
| 7 | **KHR_materials_ior** | `f0_dielectric=((ior−1)/(ior+1))²`（getIorInfo 原文）；mat0=2.0→0.111 | **未提取**，介质 F0 恒 0.04 | **范围拍板项**（见 §五） |
| 8 | 句柄堆 +2 槽 | texIridescence + texIridescenceThickness | 现 10 槽 224B | RF5 口径：struct uint 再扩 2 + 句柄表 stride 公式 + kModelBindlessSlots 对账 assert（EXT1 先例：9→10 槽已改过一轮） |
| 9 | 参数集隔离 | iridescence 属 glTF 官方扩展 | `.env` 参数集（g_iblChainP.x>0.5）在场 | factor 缺省 0 恒等 + 分支只在 glTF 官方参数集内；ToyCar 无该扩展 → 双端回归零漂验收 |
| 10 | 对拍口径 | 官方图 env/tonemap 未注明 | — | 段三实测确认（先 neutral.hdr+ACES 试拍） |
| 11 | scatter 块 iridescenceMask | `1−factor` × 单次散射透射项 | — | 零影响（Suzanne 未用 scatter），不落 |

## 四、验收标准清单（段三逐项打勾，按官方截图判据固化）
- [ ] mat0（介电、η=1.33、400nm）虹彩色随视角偏移，形态与官方图对应
- [ ] mat1（金属、baseColor 作 baseF0）虹彩与金属反射叠加，官方图对应
- [ ] mat2（厚度贴图 200–600nm、η=1.8）厚度渐变→虹彩渐变，官方图对应
- [ ] mat0/1 仍不透明（transmission=0 门控不被 thickness=2 破坏）
- [ ] 整图与官方 screenshot.png 定性对拍（env/镜头/tonemap 口径一致）
- [ ] `.env` 参数集资产（ToyCar）双端回归零漂（参数集隔离不破）
- [ ] 双后端编译 + selftest 全过；既有回归 3D 区 bytes 零漂（factor=0 恒等）

## 五、拍板状态（2026-12-05）
1. **范围**：iridescence 本体（#1~#6/#8~#11）按官方 sample renderer 已验证口径机械执行，
   段二准入已满足。
2. **#7 KHR_materials_ior = 用户拍板方案 A（2026-12-05，纳入本轮）**：mesh_io 加
   `extractIor` + struct 加 iorP 字段（缺省 1.5 → 介质 F0 0.04 精确恒等）+
   官方链介质 F0 注入点（直射 dielectricFresnel + IBL f0Base）接上。
   已知挂账：官方 getClearCoatInfo 的 clearcoatF0 同式用 materialIor——本轮不改
   （Suzanne 无 clearcoat、现有资产 ior 全缺省 1.5 = 恒等，零影响）。
3. **落码记录（段二，2026-12-05）**：7 文件——mesh_io.hpp/.cpp（extractIridescence +
   extractIor）、scene.hpp（ModelMaterial 224B→256B：iridP/iorP + texIrid/texIridThick，
   kTexPerPrim 10→12）、scene_material.cpp（建纹/上传/句柄表/持有）、scene_meshlet.cpp
   （initSkin 12 参适配）、model.slang（struct 同构）、pbr_shade.slangh（evalSensitivity +
   evalIridescence 官方逐行移植 + 直射/IBL 两臂合成 + iorF0 注入两处）。
   对齐纪律红线自查：口径全部来自 sample renderer 已验证源码（iridescence.glsl /
   material_info.glsl / pbr.frag 原文摘录），零截图推测、零新机制（RF5 参数扩展路线）。
