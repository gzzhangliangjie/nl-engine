# M-EXT1 #8 — KHR_materials_anisotropy + 叠加扩展差异清单（段一，2026-12-04）

> 目标：AnisotropyBarnLamp（Khronos glTF Sample Assets）官方截图**整图对拍**。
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
> M-EXT0 家族隔离先例（`f0Base` 供 Babylon 链、改写 `f0` 仅官方链）；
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
| 12 | 家族隔离 | anisotropy 属 glTF 官方扩展 | Babylon 链存在（`g_iblChainP.x>0.5`） | 延续 `f0Base` 先例，Babylon 链零影响 |
| 13 | 参数落点 | — | （本行 2026-12-04 早版作废，写于 RF5 收敛拍板之前） | **RF5 方案 A 已收口（tag `rf5-m0`）：参数只扩 `ModelMaterial` SSBO struct（192B→208B），贴图走句柄堆加槽；`LightConstants` CB 一字不动、不加 CLI 旗标。此后加效果 = mesh_io 加字段 + struct 加字段，两处**（拍板：会话 d8883c0f L2016~L2047「先收敛 再落地新效果」） |
| 14 | 贴图采样 | 方向贴图 linear、ddx/ddy | 既有 `g_sampler` | 按 M-GAME-FACADE 先例 ddx/ddy |
| 15 | clearcoat 叠加 | mat0 有 clearcoat | 已实现（M-IBL1） | 复用，无新增 |
| 16 | transmission/volume | mat2 透射 + 体积；`thicknessFactor>0` 切 volume boundary；`T(x)=c^(x/d)`（c=attenuationColor, d=attenuationDistance, x=thickness） | 薄壁透射已实现（REF-T10，IOR 5 档），volume+attenuation 未做 | **本次纳入**：体积吸收在透射取样点按 Beer 定律衰减；thicknessTexture G 通道；IOR 缺省 1.5 |
| 17 | emissive_strength | mat1 `color += emissiveFactor × sRGB_to_Linear(emissiveTex) × strength`，默认 1 | `emissiveFactor` 有，独立 strength 因子未见 | **本次纳入**：CB 加 factor，shader emissive 乘点；>1 参与 bloom/tonemap |
| 18 | 官方机位/曝光 | fitView + Studio Neutral + ACES Hill | 现卡 `--yaw 20 --pitch 5 --dist 1.2` 无 env | 对拍卡按官方 fitView + Studio Neutral + ACES Hill 重配（**非 SpecularTest 的 Artist Workshop/LINEAR 口径**；Studio Neutral 本地无，需按用户授权拉） |
| 19 | TIR 与 specular 交互 | volume 的 TIR 分支 `F90` 不被 specular 参数缩放 | specular 已实现但无 volume 分支 | 随 #16 落码时保证 TIR 分支不二次缩放 |

## 四、验收标准清单（用户 2026-12-04 拍板整图对拍；按官方 README 判据固化；段三逐项打勾）
- [ ] 铜面拉丝高光呈各向异性拉伸，方向与 anisotropyTexture RG 一致
- [ ] 径向 / 横向 / 纵向拉伸三区形态与官方图对应
- [ ] B 通道黑区（浮雕字、滚花握把）关闭 anisotropy
- [ ] 灯丝发光 >1（emissive_strength），玻璃透射带体积吸收（thickness + attenuationColor/Distance）
- [ ] **整图**与官方 screenshot_Large.jpg 定性对拍（不是只看铜面；env/镜头/tonemap 口径一致）
- [ ] Babylon 链资产（ToyCar）双端回归零漂（家族隔离不破）
- [ ] 双后端编译 + selftest 全过；既有回归 3D 区 bytes 零漂（TANGENT 末尾追加不破 layout）

## 五、覆盖度自检（段一完成判据）
- 规范 Implementation 节 3 段（Individual lights / anisotropic GGX / IBL）→ #2/#3/#6/#7/#8/#10/#11 覆盖。
- bevy 5 个 define/分支 → #10/#11/#12 及 §1.4 覆盖。
- volume 节（thickness/attenuation/Beer/TIR/specular 交互）→ #16/#19 及 §1.5 覆盖。
- emissive_strength（strength 乘点/伪代码）→ #17 及 §1.6 覆盖。
- 资产 5 个扩展 → #15/#16/#17/#19 全覆盖（无范围外遗漏）。
- 家族隔离（M-EXT0 教训）→ #12 覆盖。

## 六、拍板状态（2026-12-04）
1. **范围 = 用户已拍板**：补齐到整图对拍——anisotropy + volume/attenuation +
   emissive_strength 一起做；clearcoat/transmission 复用已有实现
   （跨清单 #8 与 #10 边界，用户明示授权）。
2. **切线空间 = 2026-12-05 修正**：顶点结构禁动（用户 L2016 拍板），tangent 走 shader 内
   屏幕空间导数派生 TBN；「末尾追加 attribute」早版方案作废。段二准入条件已满足，进入全量落码。
