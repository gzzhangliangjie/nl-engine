# KTX2 容器格式契约（M-RG1，2026-11-26）

## 结论：只 vendor 格式规范，不 vendor KTX-Software 库

本仓 M-RG1 的口径是 **GPU 原生 BC7 上传、运行时零解码**：KTX2 文件里
`levelIndex` 指向的字节块原样交给 NVRHI `writeTexture`，由 GPU 硬件解 BC7。
这条路径不需要 KTX-Software 的任何解码/转码代码——完整库 225 MB（其中
`basis_universal` 136 MB、`astc-encoder` 45 MB）带来的只有编译耗时与维护面。

## 格式来源

| item | value |
|---|---|
| 规范 | Khronos KTX File Format Specification, KTX2 identifier / header / level index / DFD |
| 常量核对 | `Carrot/thirdparty/KTX-Software/lib/src/vkformat_enum.h`（Apache-2.0）：`VK_FORMAT_BC7_UNORM_BLOCK = 145`、`VK_FORMAT_BC7_SRGB_BLOCK = 146`、`VK_FORMAT_UNDEFINED = 0` |
| 参考实现 | `Carrot/engine/engine/render/resources/Image.cpp:267-364`（KTX2 分支：CreateFromMemory → 按 level 取 offset 上传；本仓只取「按 level offset 原样上传」这一语义，不抄其 Vulkan 对象创建代码） |
| 上游许可证 | Apache-2.0（`Carrot/thirdparty/KTX-Software/LICENSE.md`）；本仓未复制其源码，故不带 LICENSE 全文，只记录来源与常量 |

## 本仓实现边界（`core/src/ktx2.cpp`）

- 接受：`vkFormat ∈ {145, 146}`、`typeSize=1`、2D（`depth=0`）、单 face、≤1 layer、
  `supercompressionScheme=0`、1..32 级 mip、每级字节数严格等于 `ceil(w/4)*ceil(h/4)*16`。
- 拒绝并明确报错：zstd(2)/BasisU 超压缩、cubemap、3D volume、多 layer、非 BC7 格式、
  越界 level offset、mip 尺寸不符。**不静默降级、不猜格式**。
- 公开面 `core/include/nl/core/ktx2.hpp` 只有 POD + std 类型，零第三方类型、零图形 API。

## 后续若需超压缩

按 AGENTS.md 选型闸单独立项：vendored `zstd` 只读解压（BSD-3-Clause）+ BasisU
transcode 按需；当前 test card 已离线解压为无压缩 BC7，端到端不依赖它们。
