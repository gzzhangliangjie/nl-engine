# assets/brdf — 多散射 BRDF LUT（数据源：Babylon.js 官方 PBR 材质库；对齐用）

> 2026-11-30 建立（M-IBL 补收口轮）。

## 文件

| 文件 | 格式 | 大小 | 说明 |
|---|---|---|---|
| `babylon_ms_brdf.f32` | raw float32，**256×256 × RGBA = 262144 float = 1 MiB** | 1.0 MB | Babylon.js 多散射 BRDF 查询表（MSBRDF） |

## 语义（2026-11-30 实测核对）

- 布局：`x` 轴 = NdotV，`y` 轴 = perceptual roughness（v=0 行 = 光滑）。
- 通道：`.r` / `.g` = height-correlated GGX BRDF 两项（FssEss 的 x/y），
  `.b` = sheen Charlie BRDF（Babylon `brdf.b`），`.a` = sheen albedo scaling LUT。
- 采样必须**纹素中心 + clamp**（`g_sampler` 是 Wrap；v=1.0 会混到 v=0 行，
  2026-11-30 已由 shader 侧纹素中心 clamp 修复，见 `docs/流程禁手台账.md`）。
- 与 Babylon 官方 harness 的 `u_BRDFLookup` 逐 texel 一致（`tools/align-ref/dump_lut.py`
  可导出官方值做 diff）。

## 溯源

- 数据来自 Babylon.js 官方 PBR 材质库的多散射 BRDF LUT（Babylon.js 仓库 Apache-2.0）。
- 下载/解码流程见 `.workbuddy/memory/2026-11-29.md`；仅作效果对齐验证，不参与发行资产。

## 注意

- **不是 512×512**：262144 float ÷ 4 通道 = 65536 texel = 256²。按 512 开方会得到
  「v=0 行坏掉」的假结论（2026-11-30 已作废）。
- shader 侧消费点：`model.slang` 的 `g_babylonLut`（`.env` 预过滤参数集的 IBL）。
