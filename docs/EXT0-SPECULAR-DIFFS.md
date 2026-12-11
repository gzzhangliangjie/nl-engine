# M-EXT0 KHR_materials_specular 差异清单（段一产物）

> 重建于 2026-12-04（原版随开工闸失职回退删除）。权威口径：`build/ref_matinfo_official.glsl`
> 的 `getSpecularInfo` + 本仓 `renderer/shaders/pbr_shade.slangh`。本轮按用户拍板：
> **独立 `g_specularP` + 两张贴图全做**；落点 = RF0 欠账补齐后的新 TU
> `renderer/src/scene_material.cpp`（模型材质域），不往 scene.cpp 堆代码。

## 验收标准（用户明示，逐项打勾才可报完成）

- [x] 25 材质逐项对拍 → **2026-12-04 用户拍板改为「回归 ToyCar 即可」**：
      `ref-m0/toycar` dx12/vulkan 双端 qual PASS（`.env` 参数集代表资产，改写只作用于 glTF 官方参数集，零回退）。
      原逐项口径不再作为本轮完成门槛。
- [x] 双后端（DX12/VULKAN）编译 + selftest 全过（29/29，108 artifacts）
- [x] ref-m0/speculartest 对拍官方 screenshot：**env/镜头按官方源码对齐后真出图**，
      按 README 五条判据逐项核过（最左全黑 / 第二行无紫 / 灰阶只暗中心 / 黄色行边缘保留 /
      末行镜面球），双端形态一致；无新机制、不加 CLI 分叉旗标。
      **2026-12-04 纠错**：原「qual PASS=对拍通过」是假的（qual 只判 PNG 非空，实际 35 球全黑，
      env/镜头零旗标）。修正卡参数 = Artist Workshop HDR + `--shading pbr --tonemap none
      --env-rot 90 --sun 0 --cam-official`，来源见 `cases.json` note 与 `assets/env/VENDOR.md`。
- [x] 既有回归 bytes 零漂（pbr-direct 3D 区/ref-m0/s8.3；hud 两卡仅 stage 文本行基线过期，
      按既定口径不计入）

## 官方权威口径（逐行抄自 ref_matinfo_official.glsl:254-268）

```glsl
vec4 specularTexture = vec4(1.0);
#ifdef HAS_SPECULAR_MAP
    specularTexture.a = texture(u_SpecularSampler, getSpecularUV()).a;
#endif
#ifdef HAS_SPECULAR_COLOR_MAP
    specularTexture.rgb = texture(u_SpecularColorSampler, getSpecularColorUV()).rgb;
#endif
vec3 dielectricSpecularF0 = min(info.f0 * u_...specularColorFactor * specularTexture.rgb, vec3(1.0));
info.f0 = mix(dielectricSpecularF0, info.baseColor.rgb, info.metallic);
info.specularWeight = u_...specularFactor * specularTexture.a;
info.c_diff = mix(info.baseColor.rgb, vec3(0), info.metallic);
```

两个作用点：① dielectric F0 被 `min(colorFactor × colorTex, 1)` 改写后再 mix 回 metallic；
② `specularWeight` 全局乘子（乘在 BRDF specular 两个乘点）。缺省 factor 全 1、贴图全 1 = 恒等。

## 差异清单（每行：差异项 / 官方原文口径 / 本仓现状 → 改法）

| # | 差异项 | 官方原文口径 | 本仓现状 → 段二改法 |
|---|---|---|---|
| 1 | 材质结构字段 | specularFactor 标量 + specularColorFactor rgb + 2 张贴图 | `mesh_io.hpp` 材质结构零字段 → 加 4 字段 + 2 组贴图数据 |
| 2 | glTF 扩展提取 | 读 `KHR_materials_specular` 两个 factor + specularTexture/specularColorTexture | `mesh_io.cpp` 零提取 → 加 `extractSpecular()` + 装载链登记 |
| 3 | CB 槽位 | — | `scene.hpp` LightConstants b1 尾部 `g_specularP`(208→224B, rgb=colorFactor w=factor, 默认全 1) + static_assert 同步 |
| 4 | 批次结构 | — | `scene.hpp` ModelPrimBatch 加 specular 4 因子 + 2 贴图启用标志 + 2 SRV 句柄 |
| 5 | 绑定布局 | specularTexture / specularColorTexture 各一 t-slot | `scene_material.cpp` binding layout 加 t14/t15（t0~t13 全满） |
| 6 | 纹理创建/上传 | 无贴图退 1×1 白 (1,1,1,1) | `scene_material.cpp` 的 `initModelMaterials` 内建两张真纹理（有贴图用贴图数据、无贴图白兜底），与 ccHandle 同款 |
| 7 | 绑定集重建 | — | `scene_material.cpp` 的 `rebuildModelBindingSets` 加 t14/t15 绑定 |
| 8 | F0 注入 | `min(f0×colorFactor×colorTex,1)` 再 mix metallic | `pbr_shade.slangh:510` base f0 常量处注入 dielectric 改写；`f0Base` 保留未改写原 F0 供 `.env` 参数集的 `R0eff`（:544），改写后 `f0` / `specularWeight` **仅 glTF 官方参数集消费**。2026-12-04 修正：原记「`.env` 参数集不受影响」不实，曾在分支前污染 R0eff，现已按参数集隔离 |
| 9 | specularWeight 乘点 | BRDF specular 两处乘 | `pbr_shade.slangh` 官方 IBL 链 specular 计算处乘 `g_specularP.w × specTex.a` |
| 10 | shader 声明 | — | `model.slang` cbuffer b1 加 `g_specularP` + t14/t15 采样器声明；kArtifacts 无需新入口（改既有 model 入口） |
| 11 | CPU CB 写入 | factor 全 1 恒等 | `scene_material.cpp` 的 `writeModelLightConstants` 写 `g_specularP`（逐批） |
| 12 | 回归基线 | — | 加 speculartest 专项卡（若现有 ref-m0/speculartest 覆盖则复用），双后端对拍 |

## 覆盖度自检（段一完成判据）

- `getSpecularInfo` 的 2 个 `#ifdef`（HAS_SPECULAR_MAP / HAS_SPECULAR_COLOR_MAP）→ 清单 #5/#6 覆盖。
- 2 个作用点（F0 改写 / specularWeight）→ 清单 #8/#9 覆盖。
- 4 个 uniform 数据（factor 标+rgb、2 贴图）→ 清单 #1/#2/#3/#4/#6 覆盖。
- 默认值恒等（全 1）→ 清单 #3/#11 覆盖。

## 口径备注（2026-12-11）

上面「对拍官方 screenshot」是当时的做法：验收对的是静态 screenshot 与 README 判据，按现有记录官方 viewer
未为该资产在本地跑起来。按 `AGENTS.md` 对齐纪律第 10 条这属旧口径，结论留档不改；后续资产一律先立靶
（官方代码跑起来）再做代码对齐。
