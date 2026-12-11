# assets/env — IBL 环境贴图来源与入库边界

> 2026-11-30 建立（M-IBL 补收口轮）。本目录只放**对齐/验收必需**的环境贴图；
> 大体积参考资产本地保留、不入库（`.gitignore` 已锚定）。

## 入库文件

| 文件 | 大小 | 来源 | 许可 | 用途 |
|---|---|---|---|---|
| `babylon_studio.hdr` | 214 KB | Babylon.js 官方 playground 环境（`studio.env` 的 HDR 导出版） | Babylon.js 仓库 Apache-2.0；环境数据仅作对齐验证 | M-IBL2 ToyCar 对拍 |
| `babylon_studio.env` | 205 KB | Babylon.js 官方 `studio.env`（RGBD 预过滤 cube，9 mip） | 同上 | native `.env` 直传链（M-IBL2） |
| `babylon_default.hdr` | 62 KB | Babylon.js 官方默认环境的小尺寸导出版 | 同上 | 对齐 smoke / 兜底 |
| `studio_01_2k.hdr` | 2.1 MB | [Poly Haven](https://polyhaven.com/a/studio_01) `studio_01` 2K HDR | CC0 | 自烘链（glTF 官方参数集）验收 |
| `artist_workshop_2k.hdr` | 6.4 MB | [Poly Haven](https://polyhaven.com/a/artist_workshop) `artist_workshop` 2K HDR；`https://dl.polyhaven.org/file/ph-assets/HDRIs/hdr/2k/artist_workshop_2k.hdr`，md5 `a8ae489db50601b645bda82c0eb2510a`（与官方 API 一致） | CC0 | SpecularTest 官方截图指定 env（README 原文「Artist Workshop by HDRI Haven」）；M-EXT0 对拍必需 |
| `neutral_lowres.hdr` | 1.6 MB | Khronos 官方 glTF-Sample-Viewer 默认环境图：[glTF-Sample-Environments](https://github.com/KhronosGroup/glTF-Sample-Environments) 分支 `low_resolution_hdrs` @ `3a030b54c2e4f0f4d469eec2f98f47398c9a2a30` 的 `neutral.hdr`（官方 App 源码 `src/main.js` 的 `environmentsBasePath`）；git blob `3a649663aa0d`，sha256 `dad135da12b0bc55c488574bd56bf011407c9ed3040493f240528cdfb51782e8` | CC-BY-4.0（`SPDX-FileCopyrightText: 2020 Amazon, LLC. Distributed by Khronos Group`；原文见 `neutral_lowres.hdr.license`） | Khronos 资产对拍的官方 env（与官方 App 实际加载的文件逐字节相同）；`neutral.hdr`（8K，来源不明）不得再用于 Khronos 对拍 |

## 本地保留（不入库，`.gitignore` 锚定）

| 文件 | 大小 | 来源 | 许可 | 不入库原因 |
|---|---|---|---|---|
| `wide_street_01_4k.hdr` | 23.8 MB | Poly Haven `wide_street_01` 4K | CC0 | 体积过大；M-IBL0 定性验收用，注册用例不依赖 |
| `studio_softbox.hdr` | 5.9 MB | Poly Haven（studio softbox） | CC0 | 体积；临时对拍用 |
| `cannon_exterior.hdr` | 1.6 MB | Poly Haven（cannon exterior） | CC0 | 临时对拍用 |

## 规则

- 新增环境贴图先确认许可（CC0 / Apache-2.0 可入；其余单独评审），本表登记来源与用途。
- 注册用例（`cases.json`）只允许引用**入库文件**；本地资产不得进基线。
- 同名 `.env` 与 `.hdr` 成对出现时，`initEnvironment` 走 native `.env` 直传（资产自带预过滤 mip 链的 IBL 参数集）；
  只有 `.hdr` 时走 CPU 自烘链（glTF 官方参数集）。
