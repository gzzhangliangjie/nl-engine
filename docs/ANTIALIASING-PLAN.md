# 抗锯齿（AA）开发计划 — 现状、路线与落地顺序

> **立项**：2026-12-11。来源 = 用户在 M-EXT1 对齐轮追问「灯丝断了」「不是本来就有 TSR 抗锯齿么」「如果要做抗锯齿推荐哪几种」后，
> 要求把结论写成开发计划。本文是 AA 的总纲，具体实现计划落在各里程碑（`docs/M-TM1-PLAN.md`、`docs/s16/S16-PLAN.md`）。
>
> **口径边界**：AA 不是「与官方对齐」的一部分——官方 glTF-Sample-Viewer 的主 pass 同样没有几何 AA
> （无 MSAA / 无 FXAA），它只在**内部透射缓冲**上用 4× MSAA（`renderer.js:223-224, 325`）。
> 所以本计划的目标是**我方画面质量**，不是对齐靶子；任何 AA 都会改动基线字节，属「有意偏离官方像素」。

## 1. 现状盘点（2026-12-11 实测）

**几何抗锯齿：零。** MSAA / FXAA / SMAA / TAA / TSR 全部未实现：
- `renderer/shaders/` 内 `fxaa|smaa|msaa` 零命中；`tsr` 只在 `rt.slang:161/178`、`scene.hpp:1954` 是**预留插入点注释**；
- 命令行无 `--aa` / `--msaa` / `--fxaa` / `--taa` 旗标；
- `git tag` 无 `s16` / `tsr`；`docs/s16/S16-PLAN.md` 自述「S16 未开工、tag 不存在」。

**已存在的是别种走样缓解（不是几何 AA）**：

| 手段 | 位置 | 管什么 | 不管什么 |
|---|---|---|---|
| mip 链 + 各向异性过滤 4× | `scene.cpp:1322`、`buildMipChainRGBA8` | 纹理采样走样（远景贴图闪烁/摩尔纹） | 几何边缘 |
| Specular AA（法线屏幕空间斜率抬粗糙度） | `pbr_shade.slangh:254` `aaRoughnessFactors` | 高光走样（法线贴图细节闪光） | 几何边缘 |
| 时域累积 `filter_temporal` | S12 GI 链（`scene_proj/…`） | GI 噪声 | 主画面边缘 |
| velocity 预通道 | 城市链 `csCityVelocity`；`velocity_/history0_/history1_` 纹理已建（`scene.cpp:1437-1523`） | 为 GI 提供运动矢量 | 主链未接 jitter / 未做重投影 |

**可见后果**：灯丝、线缆、栅格、远处塔身线脚等细几何在单采样下断续/闪烁；透射链把它放大成白色断条
（M-TM1 立项的直接起因，诊断见 `docs/M-TM1-PLAN.md` §2）。

## 2. 三条路线（按优先级）

### 2.1 第一优先 — 透射缓冲 4× MSAA（`M-TM1` 已落码）

- **为什么**：官方唯一使用的 AA 手段；只影响透射链路，主画面零波及；无时间抖动，确定性好。
- **改动面**：1024² RGBA8 4× 目标 + D32 4× + resolve + box mip；透射 pass 重画背景+非透射 prim（路线 A）。
- **验收**：BarnLamp 灯泡对切灯丝连续、双后端 `near` 档一致、`deviceErrors=0`。实测：双端 selftest 29/29、
  ctest 195/195、`ref-m0` 26/26 `ALL GREEN`，BarnLamp 直跑双端 `deviceErrors=0`；玻璃区域内部基线
  按预期重拍（ToyCar 两卡 + ft-m2 ibl-on），定量锚点 `(444,210)` 不漂。
- **详细计划**：`docs/M-TM1-PLAN.md`（§11 为实际方案与残余偏差）。

### 2.2 第二优先 — jitter + velocity + TAA，再升级 TSR（`S16`，两段走）

- **分段**：
  - **S16 前半（TAA 基建）**：确定性 Halton jitter（复用 S12 的 frame-seed 口径）+ 逐像素 velocity（含 jitter 剥离）
    + history ping-pong + 邻域 clip（`taa.wesl` 的 5-tap Catmull-Rom / YCoCg 方差 clip 为参考，抄思路不抄代码）。
  - **S16 后半（TSR 上采样）**：历史卷积上采样，见 `docs/s16/S16-PLAN.md`（预研已含 M16.0~M16.2）。
- **为什么排这里**：一次 TAA 等效 4~8× 超采样，成本远低于 MSAA；细几何时域稳定，正是大场景（城市/塔身）刚需；
  与 bloom / SSR 共用同一份离屏链。
- **前置**：`velocity_` / `history_` 纹理已在 T0 建好；主链缺 jitter 注入与重投影累积。
- **与字节基线的关系（关键）**：TAA 逐帧变化，**基线截图必须固定预热帧数 + 确定性 jitter 序列**，
  否则 `bytes` 门不可用、只能走 `near`/`qual`。这一条必须在落码前写入验收判据。
- **验收**：静态场景固定帧数后两后端一致性分档；运动场景目视撕裂/拖影检查；边缘锐度对比（与全分辨率 2× 参考）。

### 2.3 第三优先 — FXAA（可选兜底）

- **定位**：无 jitter 场景 / 静帧 / 快速出图的兜底，一个全屏 pass，确定性、无历史依赖。
- **代价**：糊细节与细线（模型上的线脚、栅格会损失），HUD 在 tonemap 之后画不受影响。
- **验收**：与 TAA/TSR 二选一启用；开启后 `bytes` 基线整体重拍，登记为「有意偏离」。

### 2.4 明确不建议

- **主 pass 开 MSAA**：我们是延迟 / vis-buffer 路线，MSAA 与 MRT/GBuffer 兼容性差、显存与带宽翻倍，
  且**官方主 pass 也不用**——做了反而是偏离靶子。透射缓冲之外不做 MSAA。

## 3. 落地顺序与依赖

```
M-TM1（透射 4× MSAA，已落码）
   └─ 无前置；只动透射链；收口后接 S16 前半（TAA 基建）

S16 前半（jitter + velocity + TAA）
   ├─ 前置：T0 离屏链（已有）、velocity_/history_ 纹理（已建）、确定性帧序（S12 先例）
   └─ 产出：主画面几何 AA 可用；为 S12/S16 共享 motion vector

S16 后半（TSR 上采样）
   └─ 前置：S16 前半

FXAA（可选，随时）
   └─ 与上面任一项互斥启用；仅作兜底
```

**不做**：主 pass MSAA（见 2.4）。

## 4. 对回归与基线的影响（必须先定，再落码）

1. **确定性**：TAA/TSR 必须固定「预热帧数 + jitter 序列」，否则同参数两次渲染不同字节 → 基线失效。
2. **判据分档**：AA 开启的卡从 `bytes` 降为 `near`（或新增 `qual` + 结构判据），并在 `cases.json` 显式标注。
3. **重拍面**：任一 AA 开启都会改动全部 3D 卡基线；建议按里程碑分批重拍，不做「一次性全量」。
4. **A/B 对照**：每个 AA 里程碑收口需给「开 / 关」并排证据图（`tools/make-*-evidence.py` 一族）。

## 5. 待拍板（开工前）

1. **S16 前半是否独立立项**（建议：`M-AA0`，只做 jitter+velocity+TAA，不碰分辨率分离），
   与 `S16` 原计划的 M16.0 拆分关系需确认。
2. **基线判据**：AA 开启后是否允许 `near`，还是要求「预热 N 帧后 bytes」。
3. **FXAA 是否保留**（若 TAA 覆盖绝大多数场景，FXAA 可只留代码不加卡）。
4. **「TSA」具体所指**：用户 2026-12-11 追加「其他几种抗锯齿尤其是 TSA」。仓库现有命名只有
   TAA（`bevy taa.wesl` 参照）与 TSR（`docs/s16/S16-PLAN.md`，含上采样）；没有 `TSA` 开关或词条。
   开工前需要确认是指全分辨率 TAA、TSR 的时域超分，还是另有所指；本计划暂按 S16 前半 TAA 起步。

## 6. 相关文档

- `docs/M-TM1-PLAN.md` — 透射缓冲 MSAA（第一优先，已立项）
- `docs/s16/S16-PLAN.md` — TSR 预研与分段计划
- `docs/t0/T0-PLAN.md` — 离屏 HDR RT + post-chain（TAA/TSR/bloom/SSR 共享前置）
- `docs/EXT1-ANISOTROPY-DIFFS.md` §7.4 D7 — 透射缓冲挂账（M-TM1 已收口，本行撤销）
- `docs/DEV-PITFALLS.md` — NVRHI / Vulkan shutdown / 布局类头文件规则
