# zstd（只读解压单文件版）— VENDOR 溯源

## 结论：vendor decode-only 单文件合并版（zstddeclib），不 vendor 完整 zstd

M-TOOL2 消费 KTX2 `supercompressionScheme=2`（Zstd）需要只读解压。
完整 zstd（含压缩器、字典构建、CLI）对本仓零解码渲染路线是负收益；
basis_universal 生态内置的 **单文件解码器合并版** 是最小形态：
一个 C TU（`zstddeclib.c`）+ 一个公共头（`zstd.h`），零配置零子目录。

## 溯源

| item | value |
|---|---|
| 上游 | facebook/zstd `v1.4.9`（`ZSTD_VERSION_MAJOR 1 / MINOR 4 / RELEASE 9`，zstd.h 实测） |
| 载体 | KTX-Software `external/basis_universal/zstd/`（本机 `E:/UE_STUDY_2026/Carrot/thirdparty/KTX-Software/` 快照） |
| 取件 | `zstddeclib.c`（官方 build/single_file_libs 产物：`combine.sh -r ../../lib -o zstddeclib.c zstddeclib-in.c`）+ `zstd.h` + `LICENSE`，逐字节原样拷贝，零改动 |
| 排除 | `zstd.c`（compress+decompress 合并版，1.6 MB，压缩面不需要） |
| 许可证 | BSD + GPLv2 双许可（LICENSE 全文按 BSD 取用），上游 Copyright (c) 2016-2021 Yann Collet, Facebook, Inc. |
| sha256 | `zstddeclib.c` = `b34edef813a77eb2…9afdfbc2`（642,327 B）；`zstd.h` = `a36537f79fa242b3…bc0b5d5e`（140,868 B）；`LICENSE` = `2c1a7fa704df8f3a…a7331a0b` |

## 本仓用法

- CMake：`thirdparty/zstd/CMakeLists.txt` 产静态库 `nl_zstd`（单 TU，纯 C），
  core 链接；头文件检索路径加 `thirdparty/zstd/`。
- 消费面：只调 `ZSTD_getFrameContentSize` + `ZSTD_decompress`（公开面
  `core/include/nl/core/ktx2.hpp` 依旧零第三方类型，zstd 头只进 ktx2.cpp）。
- 生成口径：decode-only（`ZSTD_LEGACY_SUPPORT 0` + `ZSTD_STRIP_ERROR_STRINGS`
  已在合并产物内固化），压缩 API 符号不存在——误用即链接期报错，安全网自带。
