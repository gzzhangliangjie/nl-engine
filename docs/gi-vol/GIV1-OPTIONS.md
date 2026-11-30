# GIV1-OPTIONS · M-GIV1 体积光柱判定面（2026-11-27 开工闸）

> 任务书（PLAN.md §M-GIV1）：froxel 光注入带 shadow map（UE VolumetricFogLightFunction
> 思路）；逐灯 AABB 夹 Z 区间省带宽（UE 先例）；体积光柱 = froxel 免费副产品；
> NL1 godrays 保留共存不删旧链。tag `giv-m1`。

## §1 三源证据（开工闸实读记录）

1. **任务书**：`docs/gi-vol/PLAN.md` §M-GIV1（上文引）。
2. **M-GIV0 落码现状**：`renderer/shaders/froxel.slang`——csFroxeFill 注入 J = σ_e ×
   (灯色×HG相位 + 环境)，**均匀场无影**；文件头注释钉死「阴影注入带 shadow map 是
   M-GIV1 范围——复用本文件」。`Scene::drawFroxe`（scene.cpp:9545）CB 176B，
   **dc[43] 空槽可用**（塞开关旗标 CB 不涨价）；fill 布局现只占 b0+u0，**t3/b1/s1
   空闲**。
3. **阴影基础设施**（M-E1b.4 / M-SC-SH / M-ASG0 实读）：
   - `shadowMap_` = R32F **1024×1024×4 数组**恒建恒绑（scene.cpp:12280）；`b2
     ShadowConstantsCB`（320B，4×viewProj + 4×params[enabled/bias/mapSize/hwPcf]）
     在 `Scene::draw`（13012 起）内**无条件写**（enabled=0 也写零版）；shadow pass
     先于主 pass → drawFroxe（tonemap 出口）时点 **b2/t7 同帧有效**。
   - 影锥：正交、场景 AABB 中心、半径 1.1×+0.25；>500m 城市场景跟眼重算（每帧
     shadowViewProj_ 更新——fill 读 b2 同帧值，天然一致）。
   - bias 固定 0.0005（归一化深度，G6.6/G8 口径）。
   - 硬件比较采样器（shadowCmpSampler_）**仅 DX12 + --shadow-hw**；SPIR-V 无
     SampleCmp（Q2 拍板先例）→ M-GIV1 手工比较保双后端同构。
   - VSM（M15.1）是 `--vsm` 专用页池/页表链，模式耦合重——**不取**（M-GIV1 用
     恒建恒绑的经典 shadowMap 数组）。

## §2 物理口径（不进判定面，直接定）

- 阴影只乘**直射项**（sun 注入被 visibility 调制），**环境项不受阴影**（UE 同款：
  VolumetricFog 只算 per-light scattering，ambient 无 light function）。
- 影锥外/UV 出界 → visibility=1（照亮，不采边界外）。
- 确定性纪律不变：固定 bias、固定 tap 数、无 jitter——同输入同 bytes。

## §3 判定面（待拍板，未清不落码）

### 判定 1 · 注入光集合
| 方案 | 内容 | 代价 | 风险 |
|---|---|---|---|
| **A（推荐）** | 键方向灯单灯：g_light 方向匹配 shadow 槽（dot>0.99，兜底槽 0），采该槽 viewProj | fill 加 t3+b1+s1 绑定；CB 不涨（b2 直绑不复制矩阵） | 多灯场景只有键灯有光柱（M-GIV1 范围内可接受） |
| B | 全 4 槽阴影灯循环注入 | FroxeConstants 每灯 +dir/色/强度（+~200B），fill 循环 4 次 shadow tap | 单灯收益场景白付 4×成本；槽方向与灯色对应关系要另建 |

### 判定 2 · 阴影采样口径（手工比较，双后端同构）
| 方案 | 内容 | 代价 | 效果 |
|---|---|---|---|
| A | 单 tap：SampleLevel 线性采深度 + 一次比较 | 最省 | froxel 粗格下柱缘锯齿较明显（介质比表面更显 banding） |
| **B（推荐）** | 4 tap：2×2 手工 bilinear 各自比较取平均 | ×4 tap（froxel 格数少，绝对开销可忽略） | 柱缘平滑一格，与 16px 网格分辨率匹配 |
| C | 3×3 PCF | ×9 tap | 对 16px 网格过采样，收益递减 |

### 判定 3 · 逐灯 AABB 夹 Z 区间（UE 先例）
| 方案 | 内容 | 说明 |
|---|---|---|
| **A（推荐）** | M-GIV1 不做 | 判定 1=A 单灯口径下键灯覆盖全场景，夹取≈全网格零收益；挂 M-GIV2 多灯时再评估 |
| B | CPU 算灯 AABB→zmin/zmax 进 CB，fill dispatch 夹 Z | 多灯才有带宽收益，单灯纯加复杂度 |

### 判定 4 · 开关/编排口径
| 方案 | 内容 | 说明 |
|---|---|---|
| **A（推荐，M15.1 拆双入口先例）** | slang 增第 4 入口 `csFroxeFillShadow`（独立 PSO+布局，含 t3/b1/s1）；viewer 新旗标 `--froxel-shadow`（缺省 0）选 dispatch 目标 | 旗标关 = 走原 csFroxeFill = **M-GIV0 bytes/状态零扰动**；kArtifacts +1 登记 |
| B | 单入口动态分支（g_ambient.w 作旗标） | 代码少一份；但旗标关时 fill 仍静态引用 t3/b1 → 每帧多一次 shadowMap 状态迁移 + 绑定，非零扰动 |

## §4 验收计划（判定清后细化）

- viewer：`--froxel-shadow`（缺省 0 保形）；FrameParams 尾部 +1 字段。
- cases.json `giv-m1` 版本卡：froxe-sh-off / froxe-sh-on（density 0.5 同机位）×
  双后端 = 4 基线；断言 sh-on ≠ sh-off（Suzanne 影子落在介质里=暗柱）。
- 保形回归：giv-m0 六基线 bytes 逐字节 + weather-w2 零漂移。
- 里程碑收口：tag `giv-m1`。

## §5 拍板记录（2026-11-27 用户拍板）

- 判定 1 = **A**：键方向灯单灯（方向匹配 shadow 槽 dot>0.99，兜底槽 0）。
- 判定 2 = **B**：4 tap 手工 bilinear 各自比较取平均（无采样器依赖，Load 实现）。
- 判定 3 = **A**：不做 AABB 夹 Z（单灯口径零收益，挂 M-GIV2 多灯再评估）。
- 判定 4 = **A**：拆双 fill 入口（`csFroxeFillShadow` 独立 PSO+布局；
  `--froxel-shadow` 缺省 0 选 dispatch 目标，关 = M-GIV0 bytes/状态零扰动）。
