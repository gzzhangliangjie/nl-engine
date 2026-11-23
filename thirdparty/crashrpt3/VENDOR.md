# VENDOR.md — CrashRpt 3.1.0

## 版本与来源

- 版本：**v.3.1.0**（crashrpt3 fork，基于 CrashRpt v1.4.3 + 社区修复）
- 上游：https://github.com/crashrpt3/crashrpt3
- 许可证：**BSD-3-Clause**（License.txt 原文入库 ✓）
- 入库子集：`include/crashrpt/crashrpt.h` + `src/crashrpt/*.cpp/h` + `3rdparty/nlohmann-3.12.0/`
- 排除项：`sln/`（VS 项目，改用 CMake）、`demo/`、`src/crashrptdump/`、`src/crashrptui/`、`src/demo/`、`dllmain.cpp`（静态编译不需要 DLL 入口）

## 选型闸逐条

1. BSD-3-Clause ✓ / 2. MIT 兼容 ✓ / 3. 纯源码零联网 ✓ / 4. 本文件即溯源 ✓ / 5. 不到替代 nanite/lumen ✓
2. 风险核查：无已知专利/诉讼风险；上游活跃（2024）；BeamNG 等游戏验证

## 用途

Windows 崩溃时自动写 minidump + 错误报告（SEH 全覆盖：C0000005/栈溢出/C++ 异常/纯虚调用）。
消费者：`nl::core::crash::install()` 一行调用。

## 修改项

- 编译为静态库（上游为 DLL dllexport 模式）；`crashrpt.h` 增加 `CRASHRPT_STATIC`
  分支：裸声明、无 dllexport/dllimport、无 #pragma comment 自动链 DLL lib
- 排除 dllmain.cpp（静态不需要 DLL_PROCESS_ATTACH）；`g_module` 定义挪入
  自写 `crashrpt_static.cpp`（= GetModuleHandle(nullptr)，宿主 exe 模块句柄）
- nlohmann 头引擎已有 vendored 版本，不重复

## 升级

替换 src/crashrpt/*.cpp/h + include/crashrpt/crashrpt.h → 更新本文件版本行。
