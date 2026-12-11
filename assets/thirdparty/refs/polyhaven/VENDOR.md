# Poly Haven HDRI（M-IBL0 IBL 环境光资源）

## 资产
- **wide_street_01**（Wide Street 01）：阳光宽阔城市街景 equirect HDRI，
  4K HDR（4096×2048 RGBE RLE，23.7MB）。
  作者 Sergej Majboroda，来源 Poly Haven（https://polyhaven.com/a/wide_street_01），
  直链 `dl.polyhaven.org/file/ph-assets/HDRIs/hdr/4k/wide_street_01_4k.hdr`。

## 许可
- **CC0 1.0**（Poly Haven 全站标准，无需署名；本文件署名仅作溯源惯例）。

## 用途（M-IBL0，docs/IBL-PLAN.md）
- Khronos glTF Sample Viewer 官方参考截图（ClearCoatCarPaint 等）的渲染环境
  即 "Wide Street"——接卡后与官方基线同环境定性并排对照。
- 消费链：`--env assets/env/wide_street_01_4k.hdr` → `nl::core::decodeHdrRGBE`
  → RGBA16F equirect → prefilter mip 链 + BRDF LUT（GPU 生成）→ shadePbr
  IBL 项 + env 背景通道。

## 入库口径
- HDR 本体入 `assets/env/`（测试资产惯例，同 Khronos glb 入 assets/models）；
  本目录只留溯源 VENDOR.md。

## 已知口径差异（定性对照时记 gap）
- 官方 sample viewer 用 ACES tone map + 自家曝光；我们 model 链 pow 1/2.2
  显示变换——IBL 项输出经同一管线，亮度分布定性一致、高光滚降不同。
- equirect 极区拉伸伪影（拍板选项 A 代价，see IBL-PLAN）。
- 我们无 clearcoat/extension 材质扩展（M-EXT 轨挂账，见 REF-ASSETS-PLAN）。
