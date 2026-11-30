# GIV0 架构判定 · froxel 体积雾底座（M-GIV0 开工闸）

> 状态：**待拍板**（按 AGENTS.md 开工闸，判定未清不落码）。
> 三处实读已完成，证据如下；四个判定各摆 2~3 方案含代价矩阵，拍板结论写回本文件后才落码。

---

## 1 · 三处证据（2026-11-27 定向实读）

### UE（只读，禁抄码）— `VolumetricFog.cpp` / `VolumetricFogShared.h` / `VolumetricRenderTarget.cpp`

| 要点 | 证据 |
|---|---|
| froxel 网格 XY = 视口矩形每格 **16px**（cvar `r.VolumetricFog.GridPixelSize=16`），Z = **64** 层（cvar `GridSizeZ=64`） | `VolumetricFog.cpp:119~129, 242~244` |
| Z 指数分布：slice = trunc(log2(depth·X+Y)·Z)，DepthDistributionScale=32；起始距离 = max(near, fogStart)（近平面不浪费） | `VolumetricFogShared.h:58~63`、`VolumetricFog.cpp:1364~1369` |
| 3D 纹理 **PF_FloatRGBA（RGBA16F）**，`TexCreate_3DTiling` | `VolumetricFog.cpp:1400~1411` |
| 光注入：逐 froxel compute voxelization，逐灯采样 shadow map（`LocalShadowedLightScattering`），**逐灯 AABB 夹到 Z 层区间**省带宽（`CalculateVolumetricFogBoundsForLight`） | `VolumetricFog.cpp:788~795, 904~927` |
| 保守深度缓冲（froxel XY 分辨率 PF_R16F，逐列 min/max 深度）供注入限界 | `VolumetricFog.cpp:1641~1643` |
| 时域重投影：VBufferA/B 双缓冲 + 16 jitter + 历史有效性 + miss 超采样 | `VolumetricFogShared.h:25~50` |
| resolve：全屏按视深采样积分后 3D 纹理，散射沿 Z 可分离积分 | `VolumetricFog.cpp` Integrate 段 |
| 体渲染目标还有 PF_R16F / PF_G16R16F 变体（tracing/reconstruct 各格式按用途） | `VolumetricRenderTarget.cpp:369~511` |

### bevy — `crates/bevy_pbr/src/volumetric_fog/volumetric_fog.wesl`（525 行全文）

- **无 froxel 网格**：逐雾体积 AABB 光栅化 → 片元内 `step_count` 步 raymarch；每步采样方向光 shadow map（硬件 PCF）+ 聚类点光/聚光（含阴影）；Henyey-Greenstein 相位；Beer-Lambert 透射；可选 3D 密度纹理；ambient 闭式 `scattering/extinction·(1-T)`。
- 结论：bevy 路线 = **逐像素直接 raymarch**（每像素 O(steps×lights)），实现简单但无时域复用、无网格缓存。任务书已定 froxel 网格形态，bevy 只作简化参数面参照（HG/Beer/ambient 闭式可直接借用口径）。

### Carrot — 无体积雾参考（如实记录，不硬凑）

- `engine/render/lighting/Lights.{h,cpp}` 只有解析距离雾 uniform（`fogColor/fogDistance/fogDepth`，Lights.h:137~178），全仓 grep 无 volumetric/froxel 实现。

### 本仓历史（约束与先例）

| 先例 | 对本里程碑的意义 |
|---|---|
| WEA M-WEA2 解析高度雾（tag `weather-w2`） | 五点接线（probe_trace/world_cache/csReferenceGI miss、probe_gather 天空、csDirect 直光合成后）+ rasterFogCB_ b4 32B（raster matResolve 链）+ sky_bg g_fog；`fogDensity≤0 → bytes 保形`（Q-WE5 闸门）。**基线不动**，froxel 为增量层 |
| M-ASG2 GTAO compose | `hdrSceneColor_` RMW 乘法 compose 先例（SSR 同款）——froxel resolve 插入点 |
| S15 VSM | 阴影 SRV 现成（M-GIV1 光注入用，本里程碑不用） |
| M-RG0 RenderGraph A 薄图 | 新 pass 可注册进 recordFrame 图（DX12/VULKAN 各 14 pass 现状） |
| NVRHI `TextureDimension::Texture3D`（nvrhi.h:340）+ Slang `texture_3d` | 3D 纹理双后端 API 面现成；RGBA16F 3D UAV 双后端可实现（实现期以 dxc dumpbin + 实机验证） |
| 硬纪律 | 新 shader 入口登记 `kArtifacts`；CB 尺寸以 `dxc -dumpbin` 为准；`setEntryName "main"`；Scene 新增 GPU 对象进 shutdown 清单；旗标默认关零像素漂移 |

---

## 2 · 待拍板判定（4 项）

### 判定 1 · froxel 网格分辨率

| 方案 | 参数 | 720p 体量 | 代价/收益 |
|---|---|---|---|
| **A（推荐，UE 对齐）** | XY 每格 16px，Z=64，指数分布 scale=32，start=max(near,fogStart) | ~80×45×64 RGBA16F ≈ 1.8MB×2 张 | 近景体积层次最细、与 UE 观感对齐；voxelization dispatch ~23 万线程，带宽可忽略 |
| B（减配） | XY 每格 32px，Z=32 | ~0.23MB×2 | 开发/算力再省一半，近景可见块状，光柱边缘更糊（M-GIV1 受累） |
| C（固定世界网格） | 世界空间 128³ 均匀 | 8MB | 不随视锥，远处浪费近处不够——UE/bevy 均不此路，不建议 |

### 判定 2 · 3D 纹理格式与时域

| 方案 | 内容 | 代价/收益 |
|---|---|---|
| **A（推荐）** | 单张 RGBA16F 散射 3D（rgb=inscatter, a=extinction）+ 1 张 RGBA16F 积分输出；**无时域重投影** | froxel 积分是确定性采样（无蒙特卡洛噪声），UE 的 jitter+temporal 是为遮挡抗锯齿服务；底座先不做，实测有闪烁再单独立项 |
| B（UE 完整形态） | + 双缓冲历史 3D 纹理 + 16 jitter + 历史验证 | +2×1.8MB + 一条时域链的复杂度与验收面；底座阶段收益存疑 |

### 判定 3 · 绑定布局与 pass 编排

固定口径（三处一致，无分歧，不构成选项）：
- **voxelization compute**（新入口 `csFroxelInject` + `csFroxelIntegrate`，或双 dispatch 单入口）：`FroxelConstants` volatile CB（网格参数/相机/雾参数，尺寸以 dxc dumpbin 实测）+ 深度 SRV + `g_lights` StructuredBuffer 复用 + UAV scattering 3D → UAV integrated 3D。M-GIV0 注入 = 雾密度（复用 heightFog ρ(h) 模型）+ ambient + 键方向灯**无影**均匀注入（阴影注入 = M-GIV1 光柱，带 VSM SRV）。
- **resolve 全屏 PS**（新入口 `psFroxelFog`）：接 `hdrSceneColor_` compose（GTAO/SSR RMW 先例），读 integrated 3D + 场景深度 + CB。
- 旗标 `--froxel-fog`（默认关）：缺省零像素漂移；三张新 GPU 资源全进 shutdown 清单；kArtifacts 登记 +2~3 入口；不 bump kStage。

### 判定 4 · 与解析高度雾的融合公式（拍板 B「共存」的细化）

| 方案 | 内容 | 代价/收益 |
|---|---|---|
| **α（推荐，串联介质）** | 解析五点接线**一行不改**；froxel resolve 在其后串接 `col_out = col·T_froxel + S_froxel`。物理上=两条介质路径串联（解析全程平雾 ∘ froxel 近景体积），无接缝、无双重计费（各自有独立密度参数） | 既有高度雾基线（weather-w2/w3 等）零接触；融合语义清晰；froxel 密度可独立调（天气雾=平雾+近景体积各司其职） |
| β（近场接管） | 解析 maxDist 截断到 froxel 远平面，近场归 froxel | 要动 5 处接线的 maxDist 传参，触碰已验收基线（weather-w2/w3 卡会漂），风险与收益不成比例 |

---

## 3 · 拍板记录（2026-11-27 用户拍板）

| # | 问题 | 决定 |
|---|---|---|
| 1 | froxel 分辨率 | **A · UE 对齐**：XY 每格 16px + Z=64 指数分布（scale=32），start=max(near,fogStart) |
| 2 | 格式与时域 | **A · 无时域**：单张 RGBA16F 散射 3D（rgb=inscatter, a=extinction）+ 1 张 RGBA16F 积分输出（rgb=累计 inscatter, a=累计透射 T）；froxel 解析积分无噪点，M-GIV1 阴影注入后若实测闪烁再单独立项时域 |
| 3 | 绑定/pass 编排 | 固定口径（三处一致无分歧）：csFroxelInject + csFroxelIntegrate 双 compute 入口 + psFroxelFog 全屏 resolve；`--froxel-fog` 默认关；M-GIV0 注入 = 雾密度（复用 heightFog ρ(h) 模型）+ ambient + 键方向灯无影均匀注入 |
| 4 | 融合公式 | **α · 串联介质**：解析高度雾五点接线一行不改，froxel resolve 串接 `col_out = col_in·T_froxel + S_froxel`，两套密度参数独立调，weather 基线零接触 |
