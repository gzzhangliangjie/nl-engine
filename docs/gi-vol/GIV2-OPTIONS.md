# GIV2-OPTIONS — M-GIV2 Solari 世界缓存 + 降噪 判定面

> 开工闸文档（2026-11-27）。三源证据实读完成后摆判定面；拍板前不落码。
> 任务书（PLAN.md §M-GIV2）：解决探针 GI 漏光/闪烁；世界缓存扩到多弹射；降噪器自研
> spatiotemporal，定量验收 = path tracer 对拍（门限按 M12.0 先例实测标定）+
> edgeGradRatio 类硬断言防「糊平画面骗降噪」。tag `giv-m2`（或 `giv-m2a`/`giv-m2b`）。

## §1 三源证据（2026-11-27 实读）

### 1.1 本仓现状（S10~S12 链）
- **probe 链**：probe.slang（4 级 cascade 布点 + M14C1 自适应 Mark/Spawn）→
  probe_trace.slang（每探针 8×8 octa texel 1 射线；hit → `--probe-cache-bounce` 开时查
  S11 缓存 albedo×(C/π+ambient)，miss → 解析天穹含高度雾）→ probe_gather.slang
  （逐像素分段选级 + UE 双线性×平面深度权重插值 + compose RMW hdr）。
- **world_cache.slang（S11，352 行）**：flat hashmap 262144 槽、cellSize 0.5 固定、
  线性探测 3 步、life 衰减清零即重用；五入口 fill/decay/viz/update/blend。
  csCacheUpdate = **全表扫** + 软目标 p=0.25 随机选 cell + 每命中 cell
  [1 条 DI shadow ray + 1 条 cosine 邻居射线（hit → 查缓存 × albedo，miss → 雾化天穹）]；
  csCacheBlend = 线性 1/min(n+1,64) **无 luminance-delta 自适应**（M11.3 挂账未做）。
  **无查询点 jitter、无 cell 跨越终止门、无短射线分流、无 active-cell list**。
- **降噪现状（S12）**：filter_temporal.slang（M12.0 时域：history ping-pong RGBA32F，
  a=累积帧数，自适应历史长度 alpha=max(userAlpha,1/(len+1))；M12.2 历史拒绝=越界+
  重投影深度差+切平面代理+3×3 深度邻域 clamp）+ M12.1 空间联合双边（s12-spatial）。
  挂点：csGather 与 csGatherCompose **之间**，仅 --mode filter 插入。
- **验收尺**：direct.csrefpt（M-PTR0 --pathtrace，render-p1 @ 77eeb76c）+ direct.csrefgi
  （单跳参考）。⚠️ 名义债 Q11-2b：s10-refgi 冻结基线 GI 项实为纯天穹（历史形态债，
  重开须单独拍板+重拍 4 基线）。
- **M12.1 先例数值**：hf 0.677→0.475（ratio 0.702≤0.90）、`edgeGradRatio ≥ 0.30` 硬断言、
  MAER ≤ 1.15（实测标定）。⚠️ **自检场景单凸体+纯天空无真实几何边缘**
  （probeDepth_ deviceZ 仅 184~186 三档）——真实保边能力未验，S12-PLAN 明文挂账。

### 1.2 bevy_solari（E:/UE_STUDY_2026/bevy/crates/bevy_solari/src/realtime/）
- **world_cache_update.wesl**：sample_di（RIS 光采样）与 sample_gi（cosine 邻居射线，
  hit → `query_world_cache` 递归多弹射 / miss → env map）**两入口分离**；
  soft-target = `p = target/active_count`（对 active list 归一）。
- **world_cache_compact.wesl**：1024 宽 workgroup scan 构建 active_cell_indices
  → dispatch indirect；decay = life-1 到 0 清 checksums/radiance/luminance_deltas。
- **world_cache_query.wesl**：cell lifetime 10 帧、探测 3 步、**查询点 jitter**
  （模糊格子感）、cell 尺寸 LOD（fract³ 概率软化，bevy 实际用）/ Carrot 强制关
  （LOD 混合易闪烁——研究笔记 §结论：第一版固定尺寸）。
- **防漏光（GI-RESEARCH-NOTES §结论）**：bevy 终止门（lobe 立体角 ≥π 才信缓存 +
  射线穿出当前 cell 对角 t>√3·cellSize）；Carrot 短射线 hash 分流；**查询点 jitter
  两家都做**。max_gi_ray_distance 截断处 miss ≠ 真 miss（tMax 留余量——本仓已做）。

### 1.3 病灶定性（漏光/闪烁的根因候选）
| 病灶 | 根因候选（本仓缺口） |
|---|---|
| 漏光 | 缓存查询无 cell 跨越终止门（隔墙 cell 的 C 被隔墙采信）；探针 hit 查缓存无距离/粗糙度判据 |
| 闪烁 | blend 无 luminance-delta 自适应（线性 cap 突变直达）；无查询点 jitter（格子纹随相机移动游走）；软目标全表随机选（无 active list，cell 生命周期不均） |
| 噪声 | 多弹射强化后 DI/GI 样本噪声↑，S12 降噪栈未针对缓存链升级 |

## §2 判定面

### 判定 0 · 拆分口径（任务书「可拆 GIV2a/GIV2b」）
| 方案 | 内容 | 代价 |
|---|---|---|
| **A（推荐）** | **拆两 tag**：GIV2a = 世界缓存升级（多弹射强化 + 漏光/闪烁四件套）+ 现有降噪栈保形验收；GIV2b = spatiotemporal 降噪器升级 + path tracer 对拍定量。各自 close/收口，风险分段 | 两次收口流程成本 |
| B | 单 M-GIV2 一把梭（5~8d 一口吞） | 一次失败回滚面大，风险最高 |

### 判定 1 · 降噪器结构/历史帧管线（任务书指定判定面）
| 方案 | 内容 | 代价 |
|---|---|---|
| **A（推荐）** | **S12 栈原地演进**：时域 filter_temporal 不动形态；空间联合双边升级为「读时域输出 + 写回 history」（空间后历史帧管线并轨，置信度 a 字段传递）；补 luminance-delta 自适应历史。零新增全屏 RT（复用 gatherLinear_ + history0_/1_ ping-pong） | 保守，质量上限=双边滤波族 |
| B | SVGF-lite：矩/方差历史（+2 张全屏 RGBA32F）+ 两级 wavelet 双边 | 质量上限高，新增 RT 多、确定性 bytes 对拍复杂度大增 |
| C | 只强化时域（luminance-delta + 历史延长），空间沿用 M12.1 现状 | 最小，但空间噪声无解 |

### 判定 2 · 世界缓存升级面（漏光/闪烁四件套 + 多弹射结构）
| 方案 | 内容 |
|---|---|
| **A（推荐）** | **全做**：①查询点 jitter（bevy/Carrot 都做）②cell 跨越终止门（t>√3·cellSize 不信缓存）③luminance-delta 自适应 blend（M11.3 顺手清账）④active-cell list + dispatch indirect（bevy compact 结构，sample_di/gi 两入口分离） |
| B | 只做防漏光/闪烁核心（①②③），active-list/入口分离不做（全表软目标现状性能可接受，262144 槽扫一遍开销小） |
| C | 最小：只做终止门 |

### 判定 3 · 定量验收场景口径（M12.1 教训：单凸体场景验不了保边）
| 方案 | 内容 |
|---|---|
| **A（推荐）** | **新多物体 ECS 场景**（棋盘盘 + 多几何体 + 遮挡关系，让缓存漏光/边缘保边都有病灶可测）；path tracer 对拍 + edgeGradRatio 硬断言在该场景标定 |
| B | 沿用现有 refgi/s12 场景（快，但 M12.1 已实锤无真实几何边缘，验收尺弱） |

## §3 拍板记录

**2026-11-27 用户拍板（四项全按推荐）**：
- 判定 0 = **A**：拆 GIV2a/GIV2b。GIV2a = 世界缓存升级（多弹射强化 + 漏光/闪烁四件套）+ 现有降噪栈保形验收；GIV2b = spatiotemporal 降噪器升级（判定 1=A 口径）+ path tracer 对拍定量。
- 判定 1 = **A**：S12 栈原地演进（时域 filter_temporal 形态不动；空间双边读时域输出+写回 history 并轨；luminance-delta 自适应历史；零新增全屏 RT）。
- 判定 2 = **A**：四件套全做（查询点 jitter / cell 跨越终止门 t>√3·cellSize / luminance-delta 自适应 blend / active-cell list + DI/GI 入口分离）。
- 判定 3 = **A**：新多物体 ECS 场景作定量验收尺（M12.1 单凸体教训直接回应）。

## §4 GIV2a 收口固化（2026-11-28）

- **验收口径变更**：cache-viz 像素阶梯（帧数阶梯出像素差）退役——首帧 blend amt=1 即冻结 + 四件套是收敛动力学优化（定点不变），原理性不分辨。GIV2a 验收 = readback 证据链（pollCacheEvidence staging 回读 count+lumDeltaMax，count==0 或 lumDeltaMax==0 → deviceError；giv2a 必有 `chain evidence activeCount=N` 锚、legacy 必无 M-GIV2a 输出）。后续「优化不改末态像素」类里程碑沿用此口径。
- **互斥固化**：`--mode cache-viz` 与 `--scene` 互斥（M-E1b.0：给 --scene 强制 mode=Scene，probe_ 仅模型态为真）。cache-viz 验收场景一律 nmesh 模型态。
- **nmesh 验收场景双前置**：① 伴生 `assets/models/<同名>.glb` 必须存在；② TLAS 必须有 lod fallback（`nanite-tools lod` 产 lod0.nmesh），否则 tlasReady_ 恒假、懒建分支静默不跑。
- **glb 手写三坑**：accessor 必有 bufferView 键；bufferView.byteOffset 才是绝对偏移；--model 只收 assets/meshlets 裸 ASCII 名。
- **traceCB 36 float（144B）**：volatile CB 每帧全量铁律——所有覆写点必须写满 144B，旧覆写点 128B 会静默读 0。
- **基线树口径**：全量基线必须在本轨 exe 拍（w3/t3 8 张旧基线系 worldgen 树已丢失旧 exe 瞬时态，2026-11-28 重拍定基）。
