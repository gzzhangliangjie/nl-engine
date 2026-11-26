# Vendored third-party: nativefiledialog-extended (NFDe) v1.4.1

## Identity

| item | value |
|---|---|
| upstream | btzy/nativefiledialog-extended（https://github.com/btzy/nativefiledialog-extended），nativefiledialog 的增强分支 |
| version | **v1.4.1**（tag 指向 `65b2f070a0fcfee0d453a64e770a217ab0b6ff4f`，2026-10-01 release） |
| license | Zlib（`LICENSE` 原文随库）— 与本仓 MIT 兼容、可商用、可闭源分发 |
| vendored on | 2026-11-26，M-ABS0（feat/absorb） |
| obtained | gh-proxy 镜像浅克隆 `git clone --depth 1 --branch v1.4.1 https://gh-proxy.com/https://github.com/btzy/nativefiledialog-extended.git`（本机 GitHub 直连被墙） |

## What is vendored

- `src/nfd_win.cpp`（1318 行）— Windows 实现：`IFileOpenDialog` / `IFileSaveDialog` COM 对话框
  （非老式 `GetOpenFileName`），含 UTF-8↔UTF-16 转换与 `CoInitializeEx` 容错。
- `src/include/nfd.h`（604 行）— 公共 C API，含 v1.4 的 `*_With` 参数结构
  （`nfdopendialogu8args_t` / `nfdsavedialogu8args_t` / `nfdpickfolderu8args_t`：title / parentWindow / acceptLabel）。
- `src/include/nfd.hpp`（421 行）— C++ 封装（本仓暂不使用，随头保留以免上游 include 关系断裂）。
- `src/include/nfd_glfw3.h`（162 行）— GLFW 句柄适配（本仓自有 `nl::core::Window::nativeHandle()`
  直接给 HWND，不启用该头，保留备查）。
- `LICENSE` — 上游原文，零改动。
- `VENDOR.md` — 本文件（nl-engine 溯源记录）。

Intentionally **not** vendored：`src/nfd_gtk.cpp` / `src/nfd_portal.cpp` / `src/nfd_cocoa.m`（Linux/macOS 实现，
本项目 Windows-only）、`3ps/`（wayland-protocols）、`test/`、`screens/`、上游 `CMakeLists.txt`（本仓自建 `nl_nfd` target）。

## Build integration（master `CMakeLists.txt`）

- 目标 `nl_nfd`（STATIC，仅 `nfd_win.cpp` 一个编译单元），仅 Windows 分支。
- 链接 `ole32 uuid shell32`（COM + CLSID + 已知文件夹解析），全部 Windows SDK 系统库；
  零厂商 SDK、零联网、零运行时 DLL。
- 编译选项 `/utf-8` + `NOMINMAX`（`nfd_win.cpp` 引 `windows.h`）。
- `nl_core` PRIVATE 链接 `nl_nfd`；`nl::core::fileDialog`（`core/include/nl/core/file_dialog.hpp`）
  是唯一对外面，**不在公开头暴露任何 `nfd*` 类型**（PIMPL 纪律同 spdlog/enet 条目）。

## 为什么不用其他方案

| 候选 | 结论 |
|---|---|
| `GetOpenFileName`（Win32 老式） | 早于 Vista 的对话框，不支持 `IFileDialog` 的现代布局/搜索/收藏夹，已弃用风格 |
| 自写 `IFileDialog` | 约 400~600 行 COM + shell 代码，且要自己处理 UTF-16 转换与 COINIT 容错——NFDe 已经写好并被人用了十年 |
| `portable-file-dialogs.h`（单头） | Windows 侧仍走老式 `GetOpenFileName`，且无文件夹选择的原生实现质量保证 |
| SDL3 的 `SDL_ShowOpenFileDialog` | 需要为一项功能引入整个 SDL3 平台层（见 `docs/ABSORB-PLAN.md` B 方案评估：5~9 人天 + 全量回归重拍） |

## 升级方式

上游 tag 升级时替换 `src/` 三个文件 + `LICENSE`，改本文件版本行；`nfd.h` 的 C API 自 v1.0 起
稳定（`NFD_OpenDialogU8` 等保留），`*_With` 变体随 `NFD_INTERFACE_VERSION` 演进。
