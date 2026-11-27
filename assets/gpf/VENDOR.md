# assets/gpf — GPF deferred 链的 shader 资源

## noise.png（SSAO 旋转噪声）

- **来源**：vi3itor/GameplayFootball 上游 `data/media/shaders/noise.png`
  （本地基准仓 `github-football/GameplayFootball`，2026-11-25 取）。
- **许可证**：Apache-2.0（上游仓根 `LICENSE` 全文；该仓 LICENSE 是未填署名的
  Apache-2.0 样板，无独立 Copyright 行——按文件原文如实记录，不臆造作者）。
  `renderer/shaders/gpf_ambient.slang` 文件头同样标注
  `// ported from vi3itor/GameplayFootball ... (Apache-2.0)`。
- **入库形态**：上游原文件 **4×4 / 8-bit / colortype 3（调色板）359 B**；
  本仓重编码为 **4×4 / 8-bit / RGB8 120 B**。
  重编码理由：引擎纹理上传走 `stbi_load_from_memory` 强制 4 通道 + `RGBA8_UNORM`
  （toonRamp 同款链路），调色板 PNG 多一条 `stbi` 调色板展开路径，无收益。
  **像素值逐字节不变**（只是去掉调色板与 tRNS 段）。2026-11-25 解码实测的 16 个像素：

  ```
  (237, 63,127) (  4,158,127) (111,254,127) (218,218,127)
  ( 44,224,127) (241,185,127) ( 56, 22,127) ( 53,231,127)
  ( 37,218,127) (145,  1,127) ( 95,251,127) ( 46,226,127)
  (170,248,127) (153,  3,127) (172,  8,127) (  0,132,127)
  ```

  **第三分量恒 127**（实测集合 `{127}`，≈0.498）——上游把噪声的 z 固定在 0.5 偏置/
  0.5 尺度上。经 shader 的 `-tex*2-1` 变换后 z 恒 ≈ **-1.996**，即噪声只提供 xy 两个
  自由度的随机旋转，z 不参与随机化。这是上游原本的资产特性，照原样保留不改。
- **运行时用法（2026-11-25 改定）**：**不建纹理**。`initScene` 用 `stbi` 解码本文件，
  把 16 个 RGB 填进 `gpfNoiseData_`，随 ambient 的 b0 常量数组 `g_noiseVecs[16]` 下发，
  shader 按 `(px%4, py%4)` 取向量。原因：原「`keepInitialState` + 独立命令列表
  `writeTexture`」上传的 4×4 纹理实测采样到未初始化显存（两次启动 SSAO 结果不一致，
  而同图 edge/depth 通道逐像素一致）。语义等价于上游
  `map_noise.Sample(texCoord*float2(w/4,h/4))`（GL_REPEAT + GL_NEAREST、无 mipmap，
  见 `opengl_renderer3d.cpp:512`）——Point+Wrap 下它恒等于「每 4 像素取同一 texel」。
- **消费点**：`renderer/src/scene.cpp` `initScene` 的 M2 段（解码 → `gpfNoiseData_`），
  路径 `nl::core::paths::assetDir() + "/../gpf/noise.png"`。

## 打包

`assets/` 整树进 SDK 包（`tools/package.py` 的 `copy_tree(REPO_ROOT/"assets")`），
本目录随之带上；`collect_thirdparty_notices` 双根汇总覆盖 `assets/thirdparty/`，
本目录因带 VENDOR.md 但无独立 LICENSE 文件，溯源由本文件承担（上游许可为整仓
Apache-2.0，不逐文件复制 LICENSE）。
