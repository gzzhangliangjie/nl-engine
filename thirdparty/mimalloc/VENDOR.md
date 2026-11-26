# VENDOR.md — mimalloc

## 溯源

| 项 | 值 |
|---|---|
| 库 | mimalloc（microsoft/mimalloc，通用分配器） |
| 版本 | **v3.7.0**（release tag，2026-11-17，release commit `1ed67b5`） |
| 上游 | https://github.com/microsoft/mimalloc |
| 许可证 | **MIT**（LICENSE 原文随库入库） |
| 下载 | `https://github.com/microsoft/mimalloc/archive/refs/tags/v3.7.0.tar.gz`（经 gh-proxy 镜像拉取） |
| sha256 | `1b8653b9ff9b841a97f2c50fd996e89e1a0cb712c3c5b0980ef16a027eb7acf8`（python sha256 实算） |
| C 标准 | C11（mimalloc 本体为 C，兼容 C++17 消费方；零构建期新依赖，纯源码编译） |
| 接法参考 | Carrot `core/core/allocators/LowLevelMemoryAllocations.cpp`（只参考接法，代码为本仓自写） |

## 入库子集

保留：`include/`、`src/`、`cmake/`、`CMakeLists.txt`、`LICENSE`、`readme.md`、
`mimalloc.pc.in`（上游 CMakeLists 无条件 configure_file 引用它，排除会导致
configure 失败——M-EFF0 实测踩坑）。
排除（上游原样未入库）：`bin/`、`doc/`、`docs/`、`ide/`、`test/`、`contrib/`、
`azure-pipelines.yml`、`SECURITY.md`。

## 接线口径（M-EFF0）

- 静态链 `mimalloc-static`（`MI_BUILD_SHARED/OBJECT/TESTS OFF`、`MI_OVERRIDE OFF`）。
- 全局 `operator new/delete` 重载**只放一个 TU**：`core/src/allocator.cpp`（编译进
  nl_core，链接期符号覆盖 CRT 默认堆，作用于本仓全部 exe）。
- **MI_OVERRIDE=OFF**：不接管 CRT malloc 层，只通过 C++ operator new/delete 重载换堆
  ——第三方静态库（nvrhi/Slang/ImGui/RmlUi/Jolt 等）已编译 obj 仍走默认 CRT 堆，
  跨边界 new/delete 配对审计见 M-EFF0 验收纪要。
- ASAN 逃逸口：CMake 选项 `NL_USE_ASAN`（ON 时不编 allocator.cpp、不链 mimalloc，
  整体回退默认堆），对齐 Carrot `USE_DEFAULT_ALLOCATOR` 口径。默认 OFF。

## 风险核查（选型硬闸）

- 许可证 MIT，允许商用/修改/再分发；**MIT 无显式专利授权条款，如实注明**，无已知
  授权诉讼风险；上游微软维护、活跃（v1/v2/v3 三线并行维护，v3 为推荐线）。
- 零构建期新依赖：纯源码 + 自带 CMakeLists，不联网、不装 SDK、不新增运行时 DLL
  （静态链，`MI_OVERRIDE=OFF` 不做动态堆替换）。
- 边界不变：不替代 nanite/lumen 手写主线；业务代码不直接暴露 mimalloc 类型
  （allocator.cpp 单 TU PIMPL，公开头零 mimalloc 符号）。

## 升级

换 tag 重新下载源码包 → 校验 sha256 → 更新本文件版本/哈希 → 双后端全量重编
（allocator ABI 面 = operator new/delete 全变体，升级后必跑保形回归）。
