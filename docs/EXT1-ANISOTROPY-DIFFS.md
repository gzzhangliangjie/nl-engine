# M-EXT1 #8 — KHR_materials_anisotropy + 叠加扩展差异清单（段一，2026-12-04）

> 目标：AnisotropyBarnLamp（Khronos glTF Sample Assets）官方截图**整图对拍**。
>
> **口径修订（2026-12-11，用户纠正）**：上面「整图对拍」指**官方代码跑起来之后的辅助验收**，不是拿静态
> `screenshot_Large.jpg` 当靶子对图。本清单段一的权威是 KHR 规范 + bevy + UE，**缺出图的那份官方渲染器
> （glTF-Sample-Renderer）的源码**，且官方 viewer 从未为该资产在本地跑起来——段二落码只做到了「按规范实现」，
> 没做到「与官方实现代码对齐」。补做顺序：段零立靶 → 段一补官方 `pbr.frag` / `material_info.glsl` /
> `brdf.glsl` 等源码对照 → 段二按差异落码 → 段三图作辅助。
> 硬规则见 `AGENTS.md` 对齐纪律第 3 条段零、第 10 条。
>
> **时效声明（2026-12-11 段一补做后）**：立靶已完成，官方出图源码已钉死并逐行读完（§七）。下方「权威源码」
> 里的 KHR 规范 + bevy 口径与官方活代码有三处不同——切线基、各向异性 IBL 的反射向量、漫反射采样方向——
> **一律以 §七 为准**。§一.3、§三 #5 / #10 / #11、§五 是 2026-12-04 的阶段快照，仅作历史保留。
>
> **范围（用户 2026-12-04 拍板）** = 补齐到整图对拍（anisotropy + volume/attenuation +
> emissive_strength 一起做，clearcoat/transmission 复用已有实现）——跨清单 #8 与 #10 边界，
> 用户明示授权。
>
> **切线空间（用户 2026-12-04 拍板「按建议来」）** = 补 TANGENT 顶点属性读取（资产自带），
> 按"末尾追加 attribute"方式控制波及面（不动现有三个 location 布局，其他 shader 不消费 →
> 像素 bytes 预期零漂，需实测）。
>
> 权威源码（段一全量读）：
> - KHR_materials_anisotropy 规范原文（Status: Complete/Ratified，2021-2023）——
>   `https://github.com/KhronosGroup/glTF/blob/main/extensions/2.0/Khronos/KHR_materials_anisotropy/README.md`
> - bevy `pbr_lighting.wesl`（D_GGX_anisotropic / V_GGX_anisotropic / specular_anisotropy）、
>   `pbr_functions.wesl`（bend_normal_for_anisotropy）、`pbr_fragment.wesl`（贴图 RG→方向 B→strength）、
>   `pbr_types.wesl` / `pbr_bindings.wesl` —— 逐行对应 KHR 规范，抄思路不抄代码。
> - UE `AnisotropyRendering.h/.cpp` 只读对照（独立 pass 工业终态，架构不照抄）。
> - Carrot 无 anisotropy 实现（grep 零命中）。
>
> 历史约定：`docs/REF-ASSETS-PLAN.md` 差距清单 #8 / 推进序 `M-EXT1（8+9）`；
> M-EXT0 参数集隔离先例（`f0Base` 供 `.env` 参数集、改写 `f0` 仅 glTF 官方参数集）；
> `AGENTS.md` 对齐纪律第 2 条（参数扩展、无 CLI 分叉）。

## 一、官方口径（原文，非推测）

### 1. 数据与默认值
| 项 | 官方原文 | 默认 |
|---|---|---|
| `anisotropyStrength` | 有贴图时乘贴图蓝通道 | `0.0`（关） |
| `anisotropyRotation` | 切线/副切线空间逆时针弧度；有贴图时对贴图向量追加旋转 | `0.0` → `(cos,sin)=(1,0)` |
| `anisotropyTexture` | RG = 方向 `[-1,1]`（解码 `2×−1`），B = strength `[0,1]`（不 remap），linear transfer | 无贴图默认 texel `(1,0.5,1)` → 方向 `(1,0)` + 全 strength |
| 切线空间 | primitive **MUST** 有 `NORMAL`+`TANGENT` 或 base material 有 normalTexture；缺失按 glTF 2.0 规范计算 | — |

### 2. Individual lights（规范参数化 + non-normative 实现，bevy 逐行同构）
- `at = mix(alphaRoughness, 1.0, strength²)`；`ab = alphaRoughness`（基础粗糙度，最小轴）
- `anisotropicT = normalize(TBN × vec3(direction,0))`；`anisotropicB = normalize(cross(normal_geometric, anisotropicT))`
- `D_aniso = a2·w2²/π`，`a2=at·ab`，`f=vec3(ab·TdotH, at·BdotH, a2·NdotH)`，`w2=a2/dot(f,f)`
- `V_aniso = clamp(0.5/(GGXV+GGXL),0,1)`，`GGXV=NdotL·length(vec3(at·TdotV,ab·BdotV,NdotV))`，`GGXL=NdotV·length(vec3(at·TdotL,ab·BdotL,NdotL))`
- 贴图方向旋转：`direction = mat2(cosR,sinR,−sinR,cosR) × normalize(tex.rg×2−1)`；`strength = tex.b × factor`

### 3. Image-based lighting（spec 标注 non-normative，bevy 逐行抄）
- `bentNormal = normalize(cross(cross(anisotropicB, V), anisotropicB))`
- `bendFactor = 1 − strength×(1−roughness)`；`bendFactorPow4 = bendFactor⁴`
- `bentNormal = normalize(mix(bentNormal, N, bendFactorPow4))`
- `R = normalize(mix(reflect(−V, bentNormal), bentNormal, roughness²))` → PMREM 用基础 roughness 采样

### 4. define / 分支覆盖（bevy）
`STANDARD_MATERIAL_ANISOTROPY`、`STANDARD_MATERIAL_ANISOTROPY_UV_B`、
`STANDARD_MATERIAL_FLAGS_ANISOTROPY_TEXTURE_BIT`、`PBR_ANISOTROPY_TEXTURE_SUPPORTED`、
`VERTEX_TANGENTS`；规范侧 `HAS_ANISOTROPY_MAP`。

### 5. KHR_materials_volume（规范原文，Status Complete/Ratified）
- `thicknessFactor`：表面下厚度，网格坐标空间；**0 = thin-walled**（沿用薄壁透射链），
  非 0 = volume boundary（需闭合网格）；默认 `0`，范围 `[0,+inf)`。
- `thicknessTexture`：厚度存 **G 通道**，`[0,1]`，乘 `thicknessFactor`。
- `attenuationDistance`：光在介质中平均交互距离（世界空间），默认 `+Inf`，范围 `(0,+inf)`。
- `attenuationColor`：白光走到 attenuationDistance 后因吸收变成的颜色，默认 `[1,1,1]`。
- 衰减系数 `σt = −log(c)/d`；Beer 定律 `T(x) = e^(−σt·x)`，化简 **`T(x) = c^(x/d)`**。
- 本扩展**不定义散射**（σs=0，σt=σa）；介质均匀不可贴图。
- IOR 缺省 1.5（无 `KHR_materials_ior` 时）；`H_T = −normalize(η_i·V + η_o·L)`，
  折射 microfacet BTDF + 三分支 Fresnel（进入高 IOR / 进入低 IOR 无 TIR / TIR→F=1）。
- 与 specular 交互：TIR 时 `F90` **不**被 `KHR_materials_specular` 的 specular 参数缩放。

### 6. KHR_materials_emissive_strength（规范原文，Implementation Note）
- `emissiveStrength`：乘到材质 emissive 上的无量纲标量，默认 `1.0`。
- 原文伪代码：`color += emissiveFactor.rgb * sRGB_to_Linear(emissiveTexture.rgb) * emissiveStrength;`
- `>1.0` 会影响反射、tonemap、bloom（灯丝 HDR 发光的来源）。

## 二、官方截图口径（README 原文）
- env = **Studio Neutral**，tone map = **ACES Filmic Tone Mapping (Hill)**
  —— 与 SpecularTest 卡（Artist Workshop / v1.0.10 LINEAR）**不是同一版 viewer 口径**，不能复用那套参数。
- 资产是多扩展叠加：`KHR_materials_anisotropy` + `clearcoat` + `emissive_strength`
  + `transmission` + `volume`（GLB `extensionsUsed` 实读）。
  - mat0 "Lamp Metal" = anisotropy + clearcoat（有 TANGENT + normalTexture）
  - mat1 "Lamp Filament" = emissive_strength（应出 bloom）
  - mat2 "Lamp Glass" = transmission + volume（透射折射）
- 视觉判据（README 原文）：①铜面拉丝各向异性拉伸高光；②anisotropyTexture RG 控制方向
  （径向渐变 / 竖 UV 条粉=横向拉伸 / 横 UV 条青=纵向拉伸）；③B 通道黑区（浮雕字、滚花握把）
  关闭 anisotropy；④灯丝发光 bloom；⑤玻璃透射折射。

## 三、我方现状与差异清单

| # | 差异项 | 官方原文口径 | 我方现状 | 落点 |
|---|---|---|---|---|
| 1 | strength/rotation factor | 独立参数，默认 0 | 无 | `mesh_io` 新增 `extractAnisotropy` |
| 2 | anisotropyTexture RG 方向 | `2×−1` 解码 + rotation 矩阵旋转 + normalize | 无 | shader 采样 t16 |
| 3 | anisotropyTexture B strength | `tex.b × factor` | 无 | 同上 |
| 4 | 无贴图默认 | `(1,0.5,1)` → 方向 (1,0)、全 strength | 无 | 白兜底填 `(1,0.5,1,1)`（**非全 1**，注意与 specular 白兜底不同） |
| 5 | 切线空间 | 资产有 TANGENT + normalTexture | `mesh_io` 只读 POS/NORMAL/UV0，TANGENT 未读；有 screen-space TBN 回退 `perturbNormal:223` | **（本行 2026-12-04 早版作废）RF5 收敛拍板后顶点结构禁动：tangent 走 shader 内屏幕空间导数派生 TBN（复用 perturbNormal 同基建），不走 TANGENT attribute 追加**（拍板原话：「为啥每个效果都得加一堆参数 改顶点结构」，会话 d8883c0f L2016） |
| 6 | `at/ab` 双粗糙度 | `at=mix(ab,1,strength²)`，`ab=roughness²` | 仅单一 alphaRoughness | `pbr_shade.slangh` 直射瓣 |
| 7 | `D_GGX_anisotropic` | Burley 双轴公式（上 §2） | 仅 `D_GGX` 单轴 | 新增函数 |
| 8 | `V_GGX_anisotropic` | 双轴 Smith（上 §2） | 仅 `V_Smith` 单轴 | 新增函数 |
| 9 | fresnel | `F_Schlick(f0,f90,VdotH)` | 已有 `schlickPow5` | 复用 |
| 10 | IBL bent normal | §3 四步 bent normal 链 | 无 | 官方链 `else` 分支内 |
| 11 | IBL PMREM 采样 | 用基础 roughness（ab 轴） | 用原 roughness | 同 #10 |
| 12 | 参数集隔离 | anisotropy 属 glTF 官方扩展 | `.env` 参数集在场（`g_iblChainP.x>0.5`） | 延续 `f0Base` 先例，`.env` 参数集零影响 |
| 13 | 参数落点 | — | （本行 2026-12-04 早版作废，写于 RF5 收敛拍板之前） | **RF5 方案 A 已收口（tag `rf5-m0`）：参数只扩 `ModelMaterial` SSBO struct（192B→208B），贴图走句柄堆加槽；`LightConstants` CB 一字不动、不加 CLI 旗标。此后加效果 = mesh_io 加字段 + struct 加字段，两处**（拍板：会话 d8883c0f L2016~L2047「先收敛 再落地新效果」） |
| 14 | 贴图采样 | 方向贴图 linear、ddx/ddy | 既有 `g_sampler` | 按 M-GAME-FACADE 先例 ddx/ddy |
| 15 | clearcoat 叠加 | mat0 有 clearcoat | 已实现（M-IBL1） | 复用，无新增 |
| 16 | transmission/volume | mat2 透射 + 体积；`thicknessFactor>0` 切 volume boundary；`T(x)=c^(x/d)`（c=attenuationColor, d=attenuationDistance, x=thickness） | 薄壁透射已实现（REF-T10，IOR 5 档），volume+attenuation 未做 | **本次纳入**：体积吸收在透射取样点按 Beer 定律衰减；thicknessTexture G 通道；IOR 缺省 1.5 |
| 17 | emissive_strength | mat1 `color += emissiveFactor × sRGB_to_Linear(emissiveTex) × strength`，默认 1 | `emissiveFactor` 有，独立 strength 因子未见 | **本次纳入**：CB 加 factor，shader emissive 乘点；>1 参与 bloom/tonemap |
| 18 | 官方机位/曝光 | fitView + Studio Neutral + ACES Hill | 现卡 `--yaw 20 --pitch 5 --dist 1.2` 无 env | 对拍卡按官方 fitView + Studio Neutral + ACES Hill 重配（**非 SpecularTest 的 Artist Workshop/LINEAR 口径**；Studio Neutral 本地无，需按用户授权拉） |
| 19 | TIR 与 specular 交互 | volume 的 TIR 分支 `F90` 不被 specular 参数缩放 | specular 已实现但无 volume 分支 | 随 #16 落码时保证 TIR 分支不二次缩放 |

## 四、验收标准清单（用户 2026-12-04 拍板整图对拍；按官方 README 判据固化；段三逐项打勾）

> **状态（2026-12-11）：未通过。** 卡口径已按官方源码改（Studio Neutral + ACES Hill + `--env-rot 90` +
> `--cam-official` + `--sun 0`，1055×1202，`expectLog shading: pbr`），双后端在环、deviceErrors=0，
> 各向异性拉丝可见。与官方图有两项差异：灯泡玻璃呈黑色不透明（官方为透明玻璃，可见背景与灯丝）、
> 背景为清晰环境图（官方为模糊灰渐变）。两项均**未做像素分析**——按段零 / 第 10 条，先立靶、回官方源码
> 确认口径，再落码；下方勾选留到代码对齐之后。
- [ ] 铜面拉丝高光呈各向异性拉伸，方向与 anisotropyTexture RG 一致
- [ ] 径向 / 横向 / 纵向拉伸三区形态与官方图对应
- [ ] B 通道黑区（浮雕字、滚花握把）关闭 anisotropy
- [ ] 灯丝发光 >1（emissive_strength），玻璃透射带体积吸收（thickness + attenuationColor/Distance）
- [ ] **整图**与官方 screenshot_Large.jpg 定性对拍（不是只看铜面；env/镜头/tonemap 口径一致）
- [ ] `.env` 参数集资产（ToyCar）双端回归零漂（参数集隔离不破）
- [ ] 双后端编译 + selftest 全过；既有回归 3D 区 bytes 零漂（TANGENT 末尾追加不破 layout）

## 五、覆盖度自检（段一完成判据）
- 规范 Implementation 节 3 段（Individual lights / anisotropic GGX / IBL）→ #2/#3/#6/#7/#8/#10/#11 覆盖。
- bevy 5 个 define/分支 → #10/#11/#12 及 §1.4 覆盖。
- volume 节（thickness/attenuation/Beer/TIR/specular 交互）→ #16/#19 及 §1.5 覆盖。
- emissive_strength（strength 乘点/伪代码）→ #17 及 §1.6 覆盖。
- 资产 5 个扩展 → #15/#16/#17/#19 全覆盖（无范围外遗漏）。
- 参数集隔离（M-EXT0 教训）→ #12 覆盖。

## 六、拍板状态（2026-12-04）
1. **范围 = 用户已拍板**：补齐到整图对拍——anisotropy + volume/attenuation +
   emissive_strength 一起做；clearcoat/transmission 复用已有实现
   （跨清单 #8 与 #10 边界，用户明示授权）。
2. **切线空间 = 2026-12-05 修正**：顶点结构禁动（用户 L2016 拍板），tangent 走 shader 内
   屏幕空间导数派生 TBN；「末尾追加 attribute」早版方案作废。段二准入条件已满足，进入全量落码。

---

## 七、官方活代码逐行对照差异清单（段一补做，2026-12-11）

> **靶**：Khronos glTF-Sample-Viewer，版本钉死——App `glTF-Sample-Viewer@ff8138a7fd`、渲染库
> `glTF-Sample-Renderer@89790a0f25`、发布根 `glTF-Sample-Viewer-Release@4d538748`。源码快照在
> `tools/align-ref/assets/khronos-viewer-src/`（逐文件核 git blob），只读对照不抄代码。
>
> **官方活状态**（`shot_khronos.py` 实读）：env = `neutral.hdr`（与 `assets/env/neutral_lowres.hdr` 同一份字节）；
> rotation `+Z`（90°）；`iblIntensity 0 → 10⁰ = 1`；`exposure 0 → 2⁻⁰ = 1`；`blurEnv true`；tone map =
> ACES Filmic (Hill)；资产 0 盏灯 → `LIGHT_COUNT 0`。
>
> **验收目标**（用户本会话明示）：我方渲染与跑起来的官方代码的渲染一致。env / 镜头三证已过（卡
> `anisotropybarnlamp` 的 `alignment` 记录过闸）；子项判据沿用 §四，但靶改为官方活基准
> `example/ref-m0/anisotropybarnlamp-official.png`，不再用 `screenshot_Large.jpg`。
>
> **三处来源的地位**：本轮对齐权威只有上面这份官方源码。bevy 的各向异性 IBL 与 KHR 规范伪代码同族
> （`bend_normal_for_anisotropy`），与官方活代码差在 A10 / A11 两行，以官方为准；UE `AnisotropyRendering`
> 只读对照、Carrot 无各向异性实现，二者都不是对齐目标，本清单不从它们取任何判定。
>
> 出处缩写：`shaders/…` = `gtsr-89790a0f25/source/Renderer/shaders/`；`renderer.js` / `webgl.js` /
> `environment_renderer.js` = 同级 `Renderer/`；`ibl_sampler.js` = `source/`；`material.js` = `source/gltf/`；
> `main.js` = `gtfsv-ff8138a7fd/src/`。我方出处省略目录：`pbr_shade.slangh` / `env.slang` 在
> `renderer/shaders/`，`scene.cpp` / `scene_material.cpp` 在 `renderer/src/`。

### 7.1 在环差异

> **落地状态（2026-12-11 段二，编译校验后未渲染）**：A1 / A3 / A4 / A7 / A9 / A10 / A11 / A12 / A13 /
> A14 / A15 / A6 已落码；**A5 只保留导数基**（glTF 参数集按官方「无 TANGENT 回退路径」原式，.env 参数集保形）——
> TANGENT 顶点属性路线维持 2026-12-05「顶点结构禁动」拍板，**未启用**；A8 / A2 / A16 按既定规范不追
> （参照实现的驱动/内部缓冲细节，见 §7.4 D6~D8）。A12 同时修掉玻璃发黑根因（旧代码 `fDiff *= (1−tf)`
> 后从未把透射项加回，官方是 `f_diffuse = mix(f_diffuse, f_specular_transmission, tf)`）。

| # | 差异项 | 官方原文口径 | 我方现状 | 处置 |
|---|---|---|---|---|
| A1 | 背景 | `shaders/cubemap.frag:17-25`：`textureLod(u_GGXEnvSampler, u_EnvRotation·dir, u_EnvBlurNormalized·(u_MipCount−1))`，背景模糊开关开 → `0.6`（`environment_renderer.js:69-73`）→ **lod 2.4**；× `u_EnvIntensity`；`toneMapFlag = 2`（过色调映射） | `env.slang:507-532`：原始 equirect **lod 0**，**不随环境旋转**，ACES 后线性直写 | 落码（glTF 参数集） |
| A2 | 透射采样缓冲 | 固定 **1024×1024 RGBA8 线性**（`renderer.js:123-124, 233-239`），大于 1 的值被钳到 1；box mip 链；内容 = 背景 + opaque + BLEND 物体 | `scene.cpp:3451-3461`：全分辨率 RGBA32F 场景色副本，无钳制、单 mip | **不追（D7）** |
| A3 | 透射采样位置 | `shaders/ibl.glsl:108-119`：出射点 = 位置 + `normalize(refract(−v, n, 1/ior)) · thickness · modelScale`，经 `proj·view` 投影到屏幕 | `pbr_shade.slangh:865-872`：像素自身 NDC，无偏移 | 落码 |
| A4 | 透射 lod | `shaders/ibl.glsl:72` + `functions.glsl:89`：`log2(size) · applyIorToRoughness(r, ior)` | 恒 0 | 本资产玻璃 r = 0，两边同为 0；随 A2 一并处置 |
| A5 | 切线基 | `shaders/primitive.vert:159-176` + `material_info.glsl:153-165`：读资产 `TANGENT` 建基；法线贴图用**未归一化的插值基** `tbn = v_TBN`，`n = normalize(tbn · normalize(ntex))` | 屏幕空间导数基（`pbr_shade.slangh:243-262, 426-431`）；glTF 参数集已换成官方「无 TANGENT 回退路径」原式 | **维持 2026-12-05 拍板**（D9） |
| A6 | clearcoat 法线贴图 | `material_info.glsl:214-225`：`normalize(tbn · normalize(ntex_cc))`；本资产 `clearcoatNormalTexture` 有值 | 已按 `ModelMaterial` 尾部扩槽 + 第 13 个 bindless 句柄落码（`iorP.y` = scale、`iorP.z` = 有贴图）；解码走同一导数基 | 已落码 |
| A7 | 粗糙度下限 | `shaders/pbr.frag:302`：`clamp(perceptualRoughness, 0.0, 1.0)`，**无下限** | `pbr_shade.slangh:464`：按参数集分（glTF 无下限、.env 保 0.045） | 已落码 |
| A8 | 贴图各向异性过滤 | `Renderer/webgl.js:301-311`：minFilter 为 mipmap-linear 时取**设备最大值** | `scene.cpp:1319`：固定 4（参照实现 CDP 实参） | **不追**：驱动/参照实现细节，规范不规定；登记 D6 |
| A9 | `anisotropicB` 的基准法线 | `material_info.glsl:457-458`：`anisotropicT = (t, b, n) · normalize(dir)`，`anisotropicB = cross(ng, anisotropicT)`（**几何法线**） | `pbr_shade.slangh:551-555, 785-789`：`B = cross(n, T)`，用的是扰动后的法线 | 落码 |
| A10 | 各向异性镜面反射向量 | `shaders/ibl.glsl:135-142`：`cross(B, v)` → `cross(·, B)` → `mix(·, n, bendFactor⁴)` → **`reflect(−v, bentNormal)`** | `pbr_shade.slangh:794-801`：之后**多一步** `lerp(reflect(−v, bentN), bentN, r²)` | 落码 |
| A11 | 漫反射采样方向 | `shaders/pbr.frag:367`：`getDiffuseLight(n)`，用**原始法线** | `pbr_shade.slangh:802-803`：沿 `bentN` 采 | 落码 |
| A12 | IBL 合成 | `shaders/ibl.glsl:37-54` + `pbr.frag:412-416, 456`：金属 / 介质**双路径**；`getIBLGGXFresnel` 返回 `FssEss + FmsEms`，整体作 `mix(f_diffuse, f_specular, ·)` 的权重；`color = mix(介质, 金属, metallic)` | `pbr_shade.slangh:805-821, 1020`：「统一 F0 合并式」；镜面不含 `FmsEms`，`FmsEms` 落在漫反射项上 | 落码 |
| A13 | clearcoat IBL | `pbr.frag:360, 448, 458`：`mix(color, getIBLRadianceGGX(ccNormal, v, ccR), clearcoatFactor · F_Schlick(0.04, 1, NdotV_cc))`，**不带 LUT 加权** | `pbr_shade.slangh:929-935, 1022-1023`：`fCc = preC · FssEssC`（LUT 权重） | 落码 |
| A14 | 自发光受 clearcoat 调制 | `pbr.frag:706`：`color = f_emissive · (1 − clearcoatFactor · clearcoatFresnel) + color` | `pbr_shade.slangh:1039`：直接相加 | 落码（本资产无「自发光 + clearcoat」同材质，像素不变） |
| A15 | 自发光贴图颜色空间 | 自发光贴图用 `SRGB8_ALPHA8`（`material.js:622`、`webgl.js:113-118`） | `pbr_shade.slangh:1034`：线性直读 | 落码（glTF 参数集；Filament 无自发光贴图，本资产像素不变） |
| A16 | 主帧缓冲精度 | RGBA16F（`renderer.js:1236`） | RGBA32F | 不追（D8） |
| A17 | 背景纹理源 | `u_GGXEnvSampler`（GGX 预滤波链，`cubemap.frag:19`） | 首版绑 panorama box 链（`envCubeAtlas_`）；已改绑 `envGgxAtlas_`（2026-12-11 段三后修正） | 已落码 |
| A18 | 无 emissive 贴图时的乘点 | `pbr.frag:694-700`：只有 `HAS_EMISSIVE_MAP` 才乘贴图；无贴图只乘 `emissiveFactor` | 黑色 1×1 兜底把 factor 乘成 0（Lamp Filament 灯丝发黑）；已改白色兜底（2026-12-11 段三后修正） | 已落码 |
| A19 | 体积衰减行程距离（2026-12-12 #10 接卡轮补抓：AttenuationTest Node Scale 行 2.0 列我方偏浅） | `punctual.glsl:140-153` + `ibl.glsl:122` / `pbr.frag:548`：`applyVolumeAttenuation(·, length(transmissionRay), ·)`，ray = `normalize(refract)·thickness·modelScale` —— **节点缩放计入吸收行程** | Beer-Lambert 用局部 `thickness`（无 modelScale） | 落码（`pbr_shade.slangh` xTravel=length(rayW)） |
| A20 | attenuationDistance 显式 0 | `material.js:979`：缺省即 0 且「0 = 无穷」（spec 范围 (0,+inf)） | 显式 0 原样存入 → shader 除 1e-8 → pow(·,巨大) 全黑 | 落码（`mesh_io.cpp` extractVolume：≤0 → FLT_MAX） |
| A21 | 节点缩放进透射（A19 的前置：首版 A19 落码后 PNG 逐字节不变才暴露） | `punctual.glsl:140-153`：modelScale 来自 **u_ModelMatrix（含节点缩放）**，ray = `normalize(refract)·thickness·modelScale` | 节点世界矩阵在 `mesh_io::visitNode` 烘顶点（M1.0 口径），g_model 对 glb 模型链恒等 → modelScale 恒 (1,1,1)，出射偏移与吸收行程都不吃节点缩放（AttenuationTest Node Scale 行全行偏浅） | 落码（`mesh_io.hpp` MaterialParams +volumeModelScale[3]、visitNode 留档列长；`ModelMaterial` 尾槽 +`volP` 272→288B；shader `mScale = g_model 列长 ⊙ volP.xyz`） |
| A22 | 背景系统性偏亮 ~9%（2026-12-12 #10 接卡轮：三卡一致，官方 183.4/184/167.9 vs 我方 200.8/201.6/187.1；BarnLamp 零漂移重渲实证既存非本轮引入；物体区不受影响，BarnLamp 轮掩膜口径未拦。**20:00 细化（分区亮度比，transmission 卡）**：env 背景区 1.000、墙面图案区 1.000~1.012、地面 1.061→1.091 向下渐增且 R=G=B 纯亮度中性；attenuation 卡同签名（底部 +7.4%、顶部行差 3~6）。**→「背景整体偏亮」证伪，实为「地面/底座面片专属偏亮」，env 与墙面漫反射完全对齐，env 换错被排除**） | 背景链已对齐（A1/A17）：GGX 内容 lod=0.6·(mipCount−1)=2.4=roughness 0.6，u_EnvIntensity=iblIntensity×scaleValue=1×1 | **lod 换算假设已证伪并回滚**：我方 GGX 预滤波只烘 mip0..5 且 roughness=l/4（`env.slang` csiblpreggx 注释，官方 mipCount=5 口径直搬），硬编码 2.4 本就正确；试改 0.6·(10−1)=5.4 → 采到 box-down 区，顶部差 57、背景过冲 −5.8，已回滚 2.4。**根因候选收窄（地面专属+向下渐增）**：① 粗糙地面反射走 GGX 低 mip，atlas 面边界渗色/预滤波归一化在低 mip 偏亮（墙面朝赤道方向采样不受影响、朝下半球的地面渐受影响——与渐变方向吻合）② 官方地面面片有我方未乘的暗化项（AO/occlusionTexture/specular occlusion；但 AO 应在墙脚最暗、与渐变方向相反，弱化）。**已收口（2026-12-13）**：真根因=手写 cube atlas 采样 `uv /= dir.<带符号主轴>` → 负轴面（1/3/5）整面 180° 旋转读取（上面候选①的 atlas 侧嫌疑命中变体）；四处除数改除 `|主轴|`（env.slang sampleCubeAtlas/dirToCubeAtlasUv ×2 + pbr_shade.slangh family-1/diag 同款）后 BarnLamp 背景 RMS 8.42→1.25，透射卡 DX12 RMS 3.34 / VK 2.96。取证与校验盲区复盘见 IBL-ALIGN-POSTMORTEM §2、坑 12~17 |
| A23 | 透射方块 R 通道系统性压暗至全黑（2026-12-12 #10 接卡轮 AttenuationTest 全行精测：G/B 与官方对齐 ±3 含背景差，R 全行负缺口且随吸收深度加剧——Sample Color 1.0 列（baseColor.R=0.1）我方 R=0 全黑 vs 官方 38.9；0.25 列 −14.6、0.5 列 −28.8；R2/R4/R5 行同模式。**实证既存非本轮回归**：A19/20/21 只动 volume 分支，R1 行无 volume ext 不经过该分支） | R1 行官方=baseColorFactor 直接乘透射背景（无 volume；material.js 无 KHR_materials_volume → 无 pow 项），1.0 列 baseColor=(0.1,0.5,0.9) 显示 R 38.9 | 已排查证伪：① 公式逐式一致（`pbr_shade.slangh:977-990` vs `pbr.frag:399,548`：transBase=refr×baseColor、pow 项仅 volume 分支、fDiff=lerp）② 透射缓冲正确排除透射 prim（`scene.cpp` transmissionFactor>0 continue）③ thickness 链 RGBA8_UNORM 线性无 sRGB 解码 ④ 单一指数假说证伪（B 通道 0.9^e 对 e 敏感但 B 对齐）。盲反推失效（ACES+specEnv+菲涅尔纠缠），显示域比值无解 | **已收口（2026-12-13 用户拍板「A23 也收口」）**：按既定效果通过，不再追查。原计划取证（透射缓冲逐像素 dump + 官方 `getTransmittedBackground` 精读）无需继续。注：A23 为通道级数值差（蓝色方块的 R 分量），非肉眼可见，历次对图未单列证据，收口依用户拍板 |

### 7.2 在环、已核对一致

| # | 项 | 官方 | 我方 |
|---|---|---|---|
| B1 | HDR 解码 | RGBE → float 线性，无 gamma（`libs/hdrpng.js:9-21`） | `core/src/env_hdr.cpp:32-49`，同 |
| B2 | 环境卷积 | 256²/面；GGX 6 级、每级粗糙度 l/4、每级 1024 采样；`u_MipCount = 5` → `lod = roughness · 4`；漫反射 cosine 采样 2048、预除 π（`ibl_sampler.js:11-17, 263, 378-387`） | `scene.cpp:716-735` + `env.slang:296-415`，逐项同 |
| B3 | BRDF LUT | 1024²、512 采样、运行时生成、只含单次散射（`ibl_sampler.js:435-450`） | `scene.cpp:48-52` + `env.slang:466-483`，同 |
| B4 | 环境强度 / 曝光 | `10^iblIntensity`、`2^−exposure`，缺省各为 1（`main.js:68-69`） | 固定 1.0 |
| B5 | 环境旋转 | 绕 +Y 作用于采样方向，`(x·c + z·s, y, −x·s + z·c)`（`renderer.js:3306-3314`） | `pbr_shade.slangh:399-403`，同式 |
| B6 | 色调映射与输出编码 | ACES Hill（无 exposure boost）→ clamp → `pow(1/2.2)`（`shaders/tonemapping.glsl:110-134`） | `pbr_shade.slangh:1057-1079` + `rt.slang:196`，同常数 |
| B7 | 几何抗锯齿 | 主 pass 无 MSAA、无 FXAA | 无 MSAA |
| B8 | 材质缺省与赋值 | `u_Anisotropy = (cos θ, sin θ, strength)`（`renderer.js:2374-2377`）；clearcoat 0.25 / 0.15；`attenuationDistance` 缺省 0 表示无穷（`material.js:977-980`）；ior 缺省 1.5 | 同值 |
| B9 | 材质贴图颜色空间与过滤 | baseColor 由硬件 sRGB 解码；法线 / ORM / 各向异性贴图线性；`LINEAR` / `REPEAT` / 自动 mip（`webgl.js:113-143`） | baseColor shader 内精确 sRGB 解码；其余线性；同过滤 |
| B10 | 材质公式 | `metallic · mr.b`、`roughness · mr.g`、`alphaRoughness = r²`；各向异性贴图 RG 方向、B 强度、`clamp(strength, 0, 1)`（`material_info.glsl:241-256, 443-461`） | 同式 |
| B11 | AO | 乘在整个 IBL 色上（`pbr.frag:460-464`） | 逐项乘后相加，线性等价 |
| B12 | 无直射光 | `LIGHT_COUNT 0` | `--sun 0` |
| B13 | 背面 | 单面材质 cull back | `--cull back` |

### 7.3 官方入口里在本卡未启用的分支（逐条过，不在环）

`pbr.frag`：`MATERIAL_UNLIT`（174-186）、全部 `DEBUG`（196-227）、`MATERIAL_SHEEN`（262-268、451-454、624-628）、
`MATERIAL_SPECULAR`（270-272）、`MATERIAL_IRIDESCENCE`（282-284、329-336、418-421、585-588）、
`MATERIAL_RETROREFLECTION`、`MATERIAL_DIFFUSE_TRANSMISSION`、`MATERIAL_SCATTER`、`MATERIAL_DISPERSION`、
`USE_PUNCTUAL` 灯循环（474-655）、`ALPHAMODE` MASK / BLEND、`NOT_TRIANGLE`、顶点色。
`ibl.glsl`：`getSheenSample`、`getIBLRadianceCharlie`、`u_UseUniformEnvironment`。`brdf.glsl`：sheen 两函数。
`punctual.glsl`：灯循环内全部函数。`textures.glsl`：全部 `HAS_*_UV_TRANSFORM`。`tonemapping.glsl`：
PBR Neutral / Narkowicz / exposure boost。`primitive.vert`：morph / skin / instancing / clipping / wireframe。
`material_info.glsl`：`DEBUG_TANGENT_W`。`iridescence.glsl`：整文件（资产无该扩展）。

### 7.4 本卡不在环、但与官方口径不符（挂账，本轮不改）

| # | 项 | 官方 | 我方 | 为何不在环 |
|---|---|---|---|---|
| D1 | 直射光 | `intensity · NdotL · BRDF`（`pbr.frag:509, 575-583`）；clearcoat 直射瓣同样乘光强与 NdotL（`:620`） | `pbr_shade.slangh:566-570, 614`：未乘 NdotL、未乘光强 | 本卡 `--sun 0`。**这是全局偏离，改它会动所有带灯的 pbr 基线，须单独拍板** |
| D1b | KHR_lights_punctual 资产内嵌灯强度 | 官方 App 无「引擎太阳」概念，glb 自带灯用自身 intensity（IridescenceSuzanne = 2.0 directional）；`--sun` 不作用它 | `scene_material.cpp:1168` 旧实现 `lightColor[3] = punctualIntensity * weatherSunIntensity` → AL1 效果卡带 `--sun 0` 时把资产灯一起灭掉，白鼻头高光丢失 | **2026-12-11 修复（用户拍板方案2）**：去掉 `* weatherSunIntensity`，资产灯用自身 intensity；`--sun 0` 仅关引擎全局太阳（上面的 2.5 倍项）。A/B 实证：带 `--sun 0` 旧版鼻子 RGB 142.2（暗斑）、去掉 sun 则 150.3≈官方 150.9；修后保留 `--sun 0` 仍得 150.3。影响面：全库 10 张 `--sun 0` 卡中仅 IridescenceSuzanne.glb 有内嵌灯，其余 9 张无灯资产零回归 |
| D2 | 直射 clearcoat 粗糙度下限 | 无 | `aCc = max(ccR², 9e-4)`（`:605`） | 同上 |
| D3 | specular 扩展进直射光 | `f0_dielectric · specularWeight`、`f90 = specularWeight` | 直射不消费 | 本卡无灯、资产无该扩展 |
| D4 | `transmissionTexture` / `clearcoatRoughnessTexture` / 贴图 `texCoord` 选择 | 支持 | 未解析 | 资产未使用 |
| D5 | glTF 参数集 sheen 的 BRDF LUT | `u_CharlieLUT.b`（1024²，`ibl.glsl:160`） | 旧代码取 `g_babylonLut.b`（256²） | 本卡无 sheen；已按官方改为 `g_iblLut.b`（2026-12-11） |
| D6 | 贴图各向异性过滤（A8） | 取设备最大值（`webgl.js:301-311`） | 固定 4（参照实现 CDP 实参） | **有意偏离**：AF 档位是驱动/参照实现内部细节，规范不规定；引入按参数集切换采样器属于新机制。触发条件：掠射角贴图糊化被确认 AF 为主因时再评估 |
| D7 | 透射采样缓冲（A2） | 独立 1024² RGBA8 + MSAA 4× + resolve + box mip（`renderer.js:123-124, 223-224, 325, 1209-1225`） | M-TM1 已落码同构链：`transmissionBg_` 1024² RGBA8 + 11 mip、`transmissionMsaa_` 4×、`resolveTexture`、`env.slang:csTxMip`；M-TM0 临时 `min(·,1)` 删除 | **2026-12-11 由 M-TM1 收口，本行撤销**（`docs/M-TM1-PLAN.md` §11）。残余偏差：固定 4 采样、BLEND 未单独分桶排序，登记在该节 |
| D8 | 主帧缓冲格式（A16） | RGBA16F（`renderer.js:1236`） | RGBA32F | **有意偏离**：规范不规定中间缓冲格式；我方精度更高。触发条件：需要与官方字节级一致或显存带宽成瓶颈 |
| D9 | TANGENT 顶点属性（A5） | 读资产 TANGENT / 缺省 mikktspace 生成 | 屏幕空间导数基（官方「无 TANGENT 回退路径」原式，2026-12-11） | **维持 2026-12-05 拍板「顶点结构禁动」**，不启用 TANGENT。触发条件：用户明确解除该拍板 |

### 7.5 覆盖度自检

`pbr.frag` 的 8 个 include 逐个落位：`tonemapping.glsl` → B6；`textures.glsl` → B9 / 7.3；`functions.glsl`
→ A4 / B10；`brdf.glsl` → A12 / A13（IBL 侧）、D1（直射侧）、7.3（sheen）；`punctual.glsl` → A3 / B8 / 7.3；
`ibl.glsl` → A3 / A4 / A10 / A11 / A12 / A13 / 7.3；`material_info.glsl` → A5 / A6 / A9 / B8 / B10 / 7.3；
`iridescence.glsl` → 7.3。每个 `#ifdef` 分支都在 7.1 或 7.3 出现过。

### 7.6 波及面

`cases.json` 里带 `--shading pbr` 的卡共 21 张，全部走 glTF 参数集这一支代码（`.env` 参数集的 pbr 卡为 0 张）。
其中 10 张带环境图，受 A1 / A12 / A13 等公式项影响；另 10 张无环境图，只受 A7 影响。这些卡的基线在
段三确认后需要重拍。

**SLOT-1 材质贴图槽去重（2026-12-11 已落码，独立条目见 `docs/MATERIAL-SLOT-DEDUP.md`）**：
每 prim 每字段不再各建纹理 / 各占槽——纹理按内容去重 + bindless 槽按纹理共享；
未用槽在全部 prim 间共用语义默认纹理。三家同构（Carrot 存 slot 索引 + 全局默认纹理、
bevy `fallback_buffers`/`FallbackImage`、UE `FNaniteMaterialSlot` + bindless `MaterialUB` +
`GSystemTextures` dummy），均不按 prim×槽建 dummy。实测 2 prim 资产 26 字段 → **11 槽**；
新增扩展的 per-prim 槽位边际成本 = 0（无贴图），上限与 prim 数解耦。
完整条目（问题/三处原文位置/实现位置/扩展性/边界/复验状态/待办）见上述独立文档。
- **双后端差异（2026-12-11 发现并登记）**：本卡 `--shading pbr` 的 DX12/Vulkan 差
  78,013 px（>2/255，maxΔ95）。判别实验（`--shading normal` 差 0；`textured` 850 px；
  关 env 后降到 1,989 px；无 aniso 的 MetalRoughSpheres 仍差 47,960 px）把范围切到
  **env-IBL → PBR 着色**，与 aniso / A6 无关，也**非本轮引入**（12-05 `iridescencesuzanne`
  已提交基线对已差 17,696 px）。全文、复现命令与下一步见
  **`docs/BACKEND-PARITY-LEDGER.md` BP-1**。

## 八、决策定案（2026-12-11，按既定规范收口）

1. **A5 切线基 = 维持 2026-12-05 拍板**：顶点结构禁动，glTF 参数集用官方「无 TANGENT 回退路径」原式
   （导数基正交化 + ntex 先归一化），.env 参数集保形。TANGENT / mikktspace 方案**不启用**，
   登记 D9；如后续要启用，须先明确解除该拍板。
2. **A6 clearcoat 法线贴图 = 保留并落码**：KHR 规范字段，走 RF5 既定扩展方式
   （`ModelMaterial` 尾部扩槽 256→272B + 每 prim 第 13 个 bindless 句柄，`iorP.y/z` 承载 scale 与开关）。
3. **A8 / A16 = 不追**（参照实现的驱动/内部缓冲细节，规范不规定；引入对应机制会破坏
   「参数扩展、一条管线」约定），登记 D6 / D8，附触发条件。A2 原按 D7 挂账，2026-12-11
   用户拍板单独立项 M-TM1 并照官方结构落码，D7 已撤销（`docs/M-TM1-PLAN.md` §11）。
4. **A1 背景 = 保留**：环境旋转参数在背景上的补齐 + 参照缺省的 blur lod；属既有参数扩展，
   且对齐纪律第 10 条要求跟活基准。
